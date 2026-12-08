#include "Common.h"
#include "WebSocketServer.h"
#include "Configure.h"
#include "Default.h"
#include "Log.h"
#include "User.h"
#include "Utility.h"

namespace SudaGureum
{
    namespace
    {
        const std::string MixedHistoryView = "messages_and_notices";
        template<size_t N> const char *stateName(int value, const char *const (&names)[N])
        {
            return value >= 0 && static_cast<size_t>(value) < N ? names[value] : "unknown";
        }

        const char *submissionName(Submission::State state)
        {
            constexpr const char *names[] = {"pending", "sent", "failed", "unknown", "awaiting_feedback"};
            return stateName(state, names);
        }

        const std::string &processEpoch()
        {
            static const auto epoch = []
            {
                std::array<uint8_t, 16> bytes;
                if(!fillSecureRandomBytes(bytes)) throw std::runtime_error("Cannot create a conversation epoch");
                std::string token;
                for(auto byte : bytes) token += std::format("{:02x}", byte);
                return token;
            }();
            return epoch;
        }

        template<typename T> bool counter(const rapidjson::Value &value, T &number)
        {
            if(!value.IsString() || !value.GetStringLength()) return false;
            const auto begin = value.GetString(), end = begin + value.GetStringLength();
            if(*begin == '-') return false;
            const auto parsed = std::from_chars(begin, end, number);
            return parsed.ec == std::errc{} && parsed.ptr == end;
        }

        std::vector<uint8_t> encodeFrame(WebSocketFrameOpcode opcode, const std::vector<uint8_t> &payload)
        {
            std::vector<uint8_t> frame{uint8_t(128 | static_cast<uint8_t>(opcode))};
            if(payload.size() < 126) frame.push_back(static_cast<uint8_t>(payload.size()));
            else
            {
                const size_t count = payload.size() <= 65535 ? 2 : 8;
                frame.push_back(count == 2 ? 126 : 127);
                const uint64_t length = payload.size();
                for(size_t index = count; index; --index) frame.push_back(uint8_t(length >> ((index - 1) * 8)));
            }
            frame.insert(frame.end(), payload.begin(), payload.end());
            return frame;
        }
    }

    WebSocketConnection::WebSocketConnection(asio::strand<asio::io_context::executor_type> strand,
        std::shared_ptr<BufferedWriterSocketBase> socket, UserSession session)
        : strand_(std::move(strand)), socket_(std::move(socket)), session_(std::move(session)),
          membersCursorTimer_(strand_), whoisTimer_(strand_), closeTimer_(strand_) {}

    WebSocketConnection::~WebSocketConnection()
    {
        if(user_) user_->detachRoster(membersObserver_);
        if(user_) user_->archive().detach(accountObserver_);
        if(user_) user_->archive().detach(conversationObserver_);
        UserSessions::instance().detach(session_.sessionKey_, observer_);
    }

    void WebSocketConnection::start(std::vector<uint8_t> initial)
    {
        const std::weak_ptr<WebSocketConnection> weak = shared_from_this();
        observer_ = UserSessions::instance().observeRevocation(session_.sessionKey_, [weak]
        {
            if(auto connection = weak.lock()) connection->revoke();
        });
        if(!observer_ || !validSession()) { stop(); return; }
        if(!initial.empty() && !parser_.parse(initial,
            [this](const auto &request) { control(request); }, [this](const auto &request) { dispatch(request); }))
            close(parser_.errorCode());
        if(!stopped_ && !closeReceived_) read();
    }

    bool WebSocketConnection::validSession()
    {
        if(stopped_ || revoked_) return false;
        const auto current = UserSessions::instance().get(session_.sessionKey_);
        if(current && current->userId_ == session_.userId_) return true;
        revoke();
        return false;
    }

    void WebSocketConnection::revoke()
    {
        revoked_ = true;
        asio::dispatch(strand_, [self = shared_from_this()] { self->stop(); });
    }

    void WebSocketConnection::stop()
    {
        if(stopped_) return;
        stopped_ = true;
        clearConversation();
        clearAccount();
        output_.clear();
        pendingBytes_ = 0;
        closeTimer_.cancel();
        UserSessions::instance().detach(session_.sessionKey_, observer_);
        observer_ = 0;
        socket_->abort();
    }

    void WebSocketConnection::read()
    {
        socket_->asyncReadSome(asio::buffer(input_), [self = shared_from_this()](const auto &ec, size_t bytes)
        {
            self->receive(ec, bytes);
        });
    }

    void WebSocketConnection::receive(const std::error_code &ec, size_t bytes)
    {
        if(stopped_) return;
        if(ec) { stop(); return; }
        if(!parser_.parse(std::vector<uint8_t>(input_.begin(), input_.begin() + bytes),
            [this](const auto &request) { control(request); }, [this](const auto &request) { dispatch(request); }))
            close(parser_.errorCode());
        if(!stopped_ && !closeReceived_) read();
    }

    void WebSocketConnection::close(uint16_t code, const std::vector<uint8_t> &payload)
    {
        if(stopped_ || closing_) return;
        closing_ = true;
        *selectionCurrent_ = false;
        clearControl();
        std::vector<uint8_t> data = payload;
        if(data.empty()) data = {uint8_t(code >> 8), uint8_t(code)};
        queue(WebSocketFrameOpcode::Close, std::move(data));
        closeTimer_.expires_after(std::chrono::seconds(Configure::instance().getAs(
            "websocket_server_close_timeout_sec", DefaultConfigureValue::WebSocketServerCloseTimeoutSec)));
        closeTimer_.async_wait([self = shared_from_this()](const auto &ec) { if(!ec) self->stop(); });
    }

    void WebSocketConnection::queue(WebSocketFrameOpcode opcode, std::vector<uint8_t> payload, std::optional<MembersScope> members, std::shared_ptr<WhoisDelivery> whois, std::shared_ptr<ControlDelivery> interactive, std::shared_ptr<PeerEnsureDelivery> peer)
    {
        if(stopped_ || revoked_) return;
        auto frame = encodeFrame(opcode, payload);
        if(writing_ && (pendingBytes_ > MaxPendingBytes || frame.size() > MaxPendingBytes - pendingBytes_)) { stop(); return; }
        pendingBytes_ += frame.size();
        output_.push_back({std::move(frame), std::move(members), std::move(whois), std::move(interactive), std::move(peer)});
        writeNext();
    }

    void WebSocketConnection::writeNext()
    {
        if(stopped_ || writing_ || output_.empty()) return;
        if(!validSession()) { stop(); return; }
        // A queued roster response can outlive its selected conversation or IRC
        // membership while another write is held. Recheck immediately at dispatch.
        if(output_.front().interactive_)
        {
            const auto delivery = output_.front().interactive_;
            const auto scope = delivery->scope_;
            if(!scope->current_)
            {
                pendingBytes_ -= output_.front().frame_.size(); output_.pop_front();
                writeNext(); return;
            }
            if(!scope->valid_())
            {
                // IRC loss does not revoke this live socket or selection. Settle the
                // original request with fixed, unprivileged uncertainty feedback.
                const auto data = controlResult(*delivery, "unconfirmed");
                rapidjson::StringBuffer buffer; rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
                json.StartObject(); json.Key("type"); json.String("result");
                json.Key("id"); json.String(*delivery->request_.id_);
                json.Key("data"); json.RawValue(data.data(), data.size(), rapidjson::kObjectType); json.EndObject();
                pendingBytes_ -= output_.front().frame_.size();
                output_.front().frame_ = encodeFrame(WebSocketFrameOpcode::Text, {buffer.GetString(), buffer.GetString() + buffer.GetSize()});
                pendingBytes_ += output_.front().frame_.size();
            }
            if(interactiveControl_ == scope) interactiveControl_.reset();
        }
        if(output_.front().peer_ && !currentPeerEnsure(output_.front().peer_))
        {
            const auto delivery = output_.front().peer_;
            rapidjson::StringBuffer buffer;
            rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
            json.StartObject(); json.Key("type"); json.String("error"); json.Key("id"); json.String(*delivery->request_.id_);
            json.Key("error"); json.StartObject(); json.Key("code"); json.String("stale_scope"); json.EndObject(); json.EndObject();
            pendingBytes_ -= output_.front().frame_.size();
            output_.front().frame_ = encodeFrame(WebSocketFrameOpcode::Text, {buffer.GetString(), buffer.GetString() + buffer.GetSize()});
            output_.front().peer_.reset();
            pendingBytes_ += output_.front().frame_.size();
        }
        if(output_.front().whois_ && whoisFailure(output_.front().whois_))
        {
            const auto delivery = output_.front().whois_;
            const auto code = whoisFailure(delivery);
            rapidjson::StringBuffer buffer;
            rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
            json.StartObject(); json.Key("type"); json.String("error"); json.Key("id"); json.String(*delivery->request_.id_);
            json.Key("error"); json.StartObject(); json.Key("code"); json.String(code); json.EndObject(); json.EndObject();
            pendingBytes_ -= output_.front().frame_.size();
            output_.front().frame_ = encodeFrame(WebSocketFrameOpcode::Text, {buffer.GetString(), buffer.GetString() + buffer.GetSize()});
            output_.front().whois_.reset();
            pendingBytes_ += output_.front().frame_.size();
            clearWhois();
        }
        if(output_.front().members_)
        {
            const auto &scope = *output_.front().members_;
            const auto current = user_->roster(server_, channelId_);
            const bool sameScope = scope.subscription_ == subscription_ && scope.membership_ == current->membership_ &&
                scope.caseMapping_ == current->caseMapping_ && scope.mappingGeneration_ == current->mappingGeneration_ && scope.availabilityGeneration_ == current->availabilityGeneration_;
            if(!sameScope || (scope.state_ == "ready" && current->state_ != "ready"))
            {
                const bool ownsCursor = !scope.cursor_.empty() && scope.cursor_ == membersCursor_;
                rapidjson::StringBuffer buffer;
                rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
                json.StartObject(); json.Key("type"); json.String("error"); json.Key("id"); json.String(scope.requestId_);
                json.Key("error"); json.StartObject(); json.Key("code"); json.String(sameScope ? "stale_cursor" : "stale_scope");
                json.EndObject(); json.EndObject();
                pendingBytes_ -= output_.front().frame_.size();
                output_.front().frame_ = encodeFrame(WebSocketFrameOpcode::Text, {buffer.GetString(), buffer.GetString() + buffer.GetSize()});
                output_.front().members_.reset();
                pendingBytes_ += output_.front().frame_.size();
                if(ownsCursor) releaseMembersCursor();
            }
        }
        writing_ = true;
        const bool privateWrite = bool(output_.front().whois_);
        auto frame = std::move(output_.front().frame_);
        output_.pop_front();
        pendingBytes_ -= frame.size();
        if(privateWrite) clearWhois();
        socket_->asyncWrite(std::move(frame), [self = shared_from_this()](const auto &ec, size_t)
        {
            self->writing_ = false;
            if(self->stopped_) return;
            if(ec || (self->closing_ && self->closeReceived_ && self->output_.empty())) { self->stop(); return; }
            self->writeNext();
            self->pumpSubscriptions();
        });
    }

    void WebSocketConnection::control(const WebSocketRequest &request)
    {
        if(stopped_ || revoked_) return;
        if(request.command_ == WebSocketRequest::Command::Ping)
        {
            if(!closing_) queue(WebSocketFrameOpcode::Pong, request.rawData_);
            return;
        }
        closeReceived_ = true;
        if(closing_) { stop(); return; }
        close(1000, request.rawData_);
    }

    void WebSocketConnection::dispatch(const SudaGureumRequest &request)
    {
        if(closing_ || !validSession()) return;
        if(request.valid_ && request.operation_ == "peer.ensure")
        {
            try { peerEnsureRequest(request); }
            catch(const std::exception &) { error(request, "unavailable"); }
            return;
        }
        if(request.valid_ && request.operation_ == "irc.notice")
        {
            try { noticeRequest(request); }
            catch(const std::exception &) { error(request, "unavailable"); }
            return;
        }
        if(request.valid_ && (request.operation_ == "irc.nick" || request.operation_ == "irc.away" || request.operation_ == "channel.topic" ||
            request.operation_ == "channel.role" || request.operation_ == "channel.invite" || request.operation_ == "channel.kick"))
        {
            try { interactiveControl(request); }
            catch(const std::exception &) { error(request, "unavailable"); }
            return;
        }
        if(request.valid_ && request.operation_ == "members.whois")
        {
            try { whoisRequest(request); }
            catch(const std::exception &) { clearWhois(); error(request, "whois_refused"); }
            return;
        }
        if(request.valid_ && (request.operation_ == "members.open" || request.operation_ == "members.page"))
        {
            try { membersRequest(request); }
            catch(const std::exception &) { releaseMembersCursor(); error(request, "unavailable"); }
            return;
        }
        if(request.valid_ && request.operation_ == "mentions.since")
        {
            try { mentionRequest(request); }
            catch(const std::exception &) { error(request, "unavailable"); }
            return;
        }
        if(request.valid_ && request.operation_ == "conversation.read")
        {
            try { acknowledgeRead(request); }
            catch(const std::exception &) { error(request, "unavailable"); }
            return;
        }
        if(request.valid_ && (request.operation_ == "submission.send" || request.operation_ == "submission.action" || request.operation_ == "submission.get"))
        {
            try { submissionRequest(request); }
            catch(const std::exception &) { error(request, "unavailable"); }
            return;
        }
        if(request.valid_ && request.operation_ == "account.open")
        {
            try { openAccount(request); }
            catch(const std::exception &) { clearAccount(); error(request, "unavailable"); }
            return;
        }
        if(request.valid_ && request.operation_ == "conversation.open")
        {
            try { openConversation(request); }
            catch(const std::exception &) { clearConversation(); error(request, "unavailable"); }
            return;
        }
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
        json.StartObject();
        const char *error = !request.valid_ || (request.operation_ == "catalog.list" && !request.parameters_.empty()) ? "invalid_request" :
            request.operation_ != "catalog.list" ? "unknown_operation" : nullptr;
        json.Key("type"); json.String(error ? "error" : "result");
        json.Key("id"); if(request.id_) json.String(*request.id_); else json.Null();
        if(!error)
        {
            try
            {
                const auto user = Users::instance().user(session_.userId_);
                const auto servers = user->servers();
                const auto catalog = user->archive().unreadState(0);
                json.Key("data"); json.StartObject();
                json.Key("servers"); json.StartArray();
                for(const auto &server : servers)
                {
                    json.StartObject();
                    json.Key("key"); json.String(server.name_);
                    json.Key("name"); json.String(server.displayName_);
                    json.Key("conversations"); json.StartArray();
                    for(const auto &record : catalog.catalog_)
                    {
                        if(record.serverName_ != server.name_) continue;
                        json.StartObject();
                        json.Key("id"); json.String(std::to_string(record.id_));
                        json.Key("kind"); json.String(record.kind_ == ConversationKind::Channel ? "channel" : "peer");
                        json.Key("target"); json.String(record.target_);
                        json.EndObject();
                    }
                    json.EndArray(); json.EndObject();
                }
                json.EndArray(); json.EndObject();
            }
            catch(const std::exception &)
            {
                // Neither request contents nor exceptions that may contain private values enter logs.
                Log::instance().warn("WebSocket catalog unavailable");
                rapidjson::StringBuffer failure;
                rapidjson::Writer<rapidjson::StringBuffer> result(failure);
                result.StartObject(); result.Key("type"); result.String("error");
                result.Key("id"); result.String(*request.id_);
                result.Key("error"); result.StartObject(); result.Key("code"); result.String("unavailable");
                result.EndObject(); result.EndObject();
                if(validSession()) queue(WebSocketFrameOpcode::Text, std::vector<uint8_t>(failure.GetString(), failure.GetString() + failure.GetSize()));
                return;
            }
        }
        else
        {
            json.Key("error"); json.StartObject(); json.Key("code"); json.String(error); json.EndObject();
        }
        json.EndObject();
        if(validSession()) queue(WebSocketFrameOpcode::Text, std::vector<uint8_t>(buffer.GetString(), buffer.GetString() + buffer.GetSize()));
    }

    bool WebSocketConnection::currentWhois(const std::shared_ptr<WhoisDelivery> &delivery)
    {
        return delivery && whois_ == delivery && delivery->subscription_ == subscription_ &&
            delivery->server_ == server_ && delivery->channelId_ == channelId_ && delivery->generation_ == generation_ &&
            !revoked_ && !stopped_ && !closing_ && delivery->scope_->current_ &&
            user_ && user_->currentWhois(server_, channelId_, *delivery->scope_);
    }

    const char *WebSocketConnection::whoisFailure(const std::shared_ptr<WhoisDelivery> &delivery)
    {
        if(!delivery) return "whois_stale";
        return Whois::deliveryError(currentWhois(delivery), delivery->scope_->accepted_, Whois::Clock::now());
    }

    void WebSocketConnection::clearWhois()
    {
        const auto previous = std::move(whois_);
        whoisTimer_.cancel();
        if(!previous) return;
        previous->scope_->current_ = false;
        std::erase_if(output_, [&](const Output &item)
        {
            if(item.whois_ != previous) return false;
            pendingBytes_ -= item.frame_.size(); return true;
        });
        if(auto client = previous->client_.lock())
            client->dispatch([scope = previous->scope_](IrcClient &irc) { irc.cancelWhois(scope); });
    }

    void WebSocketConnection::checkWhois()
    {
        if(!whois_) return;
        const auto code = whoisFailure(whois_);
        if(!code) return;
        const auto request = whois_->request_;
        clearWhois();
        if(validSession()) error(request, code);
    }

    void WebSocketConnection::whoisRequest(const SudaGureumRequest &request)
    {
        rapidjson::Document envelope;
        if(request.parameters_.empty() || envelope.Parse<rapidjson::kParseIterativeFlag>(request.parameters_.c_str()).HasParseError())
        { error(request, "invalid_request"); return; }
        const auto &params = envelope["params"];
        std::set<std::string> fields;
        for(auto it = params.MemberBegin(); it != params.MemberEnd(); ++it)
            if(!fields.emplace(it->name.GetString(), it->name.GetStringLength()).second || !it->value.IsString() || !it->value.GetStringLength())
            { error(request, "invalid_request"); return; }
        if(fields != std::set<std::string>{"server", "channel", "generation", "membership", "member"})
        { error(request, "invalid_request"); return; }
        auto value = [&](const char *key) { return std::string(params[key].GetString(), params[key].GetStringLength()); };
        uint64_t membership = 0;
        if(!counter(params["membership"], membership)) { error(request, "invalid_request"); return; }
        if(!conversationObserver_ || !membersObserver_ || value("server") != server_ ||
            value("channel") != std::to_string(channelId_) || value("generation") != generation_)
        { error(request, "whois_stale"); return; }
        checkWhois();
        if(whois_) { error(request, "whois_busy"); return; }
        const auto accepted = Whois::Clock::now();
        const auto target = user_->whoisTarget(server_, channelId_, membership, value("member"), accepted);
        if(!target) { error(request, "whois_stale"); return; }
        if(lastWhois_ && accepted - *lastWhois_ < std::chrono::seconds(1)) { error(request, "whois_rate_limited"); return; }
        auto delivery = std::make_shared<WhoisDelivery>();
        delivery->request_ = request; delivery->request_.parameters_.clear();
        delivery->scope_ = target->scope_; delivery->client_ = target->client_;
        delivery->subscription_ = subscription_; delivery->server_ = server_; delivery->channelId_ = channelId_; delivery->generation_ = generation_;
        const auto weakUser = std::weak_ptr<User>(user_);
        const auto weakScope = std::weak_ptr<IrcClient::WhoisScope>(delivery->scope_);
        const auto session = session_;
        delivery->scope_->valid_ = [weakUser, weakScope, server = server_, channel = channelId_, session]
        {
            const auto user = weakUser.lock(); const auto scope = weakScope.lock();
            const auto authorized = UserSessions::instance().get(session.sessionKey_);
            return user && scope && scope->current_ && authorized && authorized->userId_ == session.userId_ &&
                user->currentWhois(server, channel, *scope);
        };
        whois_ = delivery; lastWhois_ = accepted;
        whoisTimer_.expires_at(accepted + std::chrono::seconds(8));
        whoisTimer_.async_wait([self = shared_from_this(), delivery](const auto &ec)
        {
            if(ec || self->whois_ != delivery) return;
            const auto request = delivery->request_;
            const auto code = self->whoisFailure(delivery);
            self->clearWhois();
            if(self->validSession()) self->error(request, code ? code : "whois_timeout");
        });
        const std::weak_ptr<WebSocketConnection> weak = shared_from_this();
        target->client_->dispatch([weak, delivery](IrcClient &irc)
        {
            irc.requestWhois(delivery->scope_, [weak, delivery](Whois::Result result)
            {
                if(auto self = weak.lock()) asio::post(self->strand_, [self, delivery, result = std::move(result)]() mutable
                { self->deliverWhois(delivery, std::move(result)); });
            });
        });
    }

    void WebSocketConnection::deliverWhois(const std::shared_ptr<WhoisDelivery> &delivery, Whois::Result value)
    {
        if(whois_ != delivery || !validSession()) return;
        if(const auto code = whoisFailure(delivery))
        {
            const auto request = delivery->request_; clearWhois(); error(request, code); return;
        }
        if(!value.error_.empty())
        {
            const auto request = delivery->request_; clearWhois(); error(request, value.error_.c_str()); return;
        }
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
        json.StartObject(); json.Key("server"); json.String(server_); json.Key("channel"); json.String(std::to_string(channelId_));
        json.Key("generation"); json.String(generation_); json.Key("membership"); json.String(std::to_string(delivery->scope_->rosterMembership_));
        json.Key("member"); json.String(delivery->scope_->memberToken_);
        const auto identity = value.json();
        json.Key("whois"); json.RawValue(identity.data(), identity.size(), rapidjson::kObjectType); json.EndObject();
        result(delivery->request_, {buffer.GetString(), buffer.GetSize()}, std::nullopt, delivery);
    }

    void WebSocketConnection::releaseMembersCursor()
    {
        membersSnapshot_.reset(); membersCursor_.clear(); membersOffset_ = 0;
        membersCursorTimer_.cancel();
    }

    void WebSocketConnection::clearMembers()
    {
        if(user_) user_->detachRoster(membersObserver_);
        membersObserver_ = 0; membersDirty_ = false; membersRevision_ = 0;
        releaseMembersCursor();
    }

    void WebSocketConnection::membersRequest(const SudaGureumRequest &request)
    {
        rapidjson::Document envelope;
        if(request.parameters_.empty() || envelope.Parse<rapidjson::kParseIterativeFlag>(request.parameters_.c_str()).HasParseError())
        { error(request, "invalid_request"); return; }
        const auto &params = envelope["params"];
        std::set<std::string> fields;
        for(auto it = params.MemberBegin(); it != params.MemberEnd(); ++it)
            if(!fields.emplace(it->name.GetString(), it->name.GetStringLength()).second || !it->value.IsString())
            { error(request, "invalid_request"); return; }
        const bool opening = request.operation_ == "members.open";
        auto expected = std::set<std::string>{"server", "channel", "generation"};
        if(!opening) expected.insert("cursor");
        if(fields != expected) { error(request, "invalid_request"); return; }
        auto value = [&](const char *key) { return std::string(params[key].GetString(), params[key].GetStringLength()); };
        if(!conversationObserver_ || value("server") != server_ || value("channel") != std::to_string(channelId_) || value("generation") != generation_)
        { error(request, "stale_scope"); return; }
        const auto current = user_->roster(server_, channelId_);
        if(opening)
        {
            clearMembers();
            const auto subscription = subscription_;
            const std::weak_ptr<WebSocketConnection> weak = shared_from_this();
            const auto pending = std::make_shared<std::atomic<bool>>(false);
            membersObserver_ = user_->observeRoster(server_, channelId_, [weak, subscription, pending]
            {
                if(!pending->exchange(true))
                    if(auto self = weak.lock()) asio::post(self->strand_, [self, subscription, pending]
                    {
                        *pending = false;
                        if(subscription != self->subscription_ || !self->membersObserver_ || self->stopped_) return;
                        self->membersDirty_ = true; self->checkWhois(); self->pumpSubscriptions();
                    });
            });
            // Register before taking the snapshot so no change can be missed.
            membersSnapshot_ = user_->roster(server_, channelId_);
            membersRevision_ = membersSnapshot_->revision_;
        }
        else
        {
            // A replayed old token owns no current cursor, just as an obsolete
            // queued response cannot retire a cursor issued by a newer open.
            if(!membersSnapshot_ || value("cursor").empty() || value("cursor") != membersCursor_)
            { error(request, "stale_cursor"); return; }
            if(current->membership_ != membersSnapshot_->membership_ || current->mappingGeneration_ != membersSnapshot_->mappingGeneration_ ||
                current->availabilityGeneration_ != membersSnapshot_->availabilityGeneration_ || current->caseMapping_ != membersSnapshot_->caseMapping_ ||
                current->state_ != "ready" || std::chrono::steady_clock::now() >= membersCursorExpires_)
            { releaseMembersCursor(); error(request, "stale_cursor"); return; }
        }
        const auto snapshot = membersSnapshot_;
        // Consume once, including when output or a later authorization check fails.
        membersCursor_.clear(); membersCursorTimer_.cancel();
        rapidjson::StringBuffer entries;
        rapidjson::Writer<rapidjson::StringBuffer> members(entries);
        members.StartArray();
        auto encodedSize = [](const std::string &value)
        {
            rapidjson::StringBuffer buffer;
            rapidjson::Writer<rapidjson::StringBuffer> writer(buffer); writer.String(value);
            return buffer.GetSize();
        };
        const auto metadataBytes = encodedSize(server_) + encodedSize(generation_) + encodedSize(*request.id_) +
            encodedSize(snapshot->caseMapping_) + 1024;
        if(metadataBytes >= 16 * 1024) { releaseMembersCursor(); error(request, "unavailable"); return; }
        const auto memberBudget = 16 * 1024 - metadataBytes;
        size_t count = 0;
        while(snapshot->state_ == "ready" && membersOffset_ < snapshot->members_.size() && count < 128)
        {
            const auto &member = snapshot->members_[membersOffset_];
            rapidjson::StringBuffer item;
            rapidjson::Writer<rapidjson::StringBuffer> writer(item);
            writer.StartObject(); writer.Key("nickname"); writer.String(member.nickname_);
            writer.Key("member"); writer.String(member.token_);
            if(member.prefix_) { writer.Key("prefix"); writer.String(&member.prefix_, 1); }
            writer.EndObject();
            // Leave space for the envelope, scope, counters and next cursor.
            if(entries.GetSize() + item.GetSize() + 1 > memberBudget) break;
            members.RawValue(item.GetString(), item.GetSize(), rapidjson::kObjectType);
            ++membersOffset_; ++count;
        }
        members.EndArray();
        if(!count && membersOffset_ < snapshot->members_.size()) { releaseMembersCursor(); error(request, "unavailable"); return; }
        const bool more = membersOffset_ < snapshot->members_.size();
        if(more)
        {
            std::array<uint8_t, 16> bytes;
            if(!fillSecureRandomBytes(bytes)) throw std::runtime_error("Cannot create a roster cursor");
            for(auto byte : bytes) membersCursor_ += std::format("{:02x}", byte);
            membersCursorExpires_ = std::chrono::steady_clock::now() + std::chrono::seconds(15);
            membersCursorTimer_.expires_at(membersCursorExpires_);
            membersCursorTimer_.async_wait([self = shared_from_this(), cursor = membersCursor_](const auto &ec)
            { if(!ec && self->membersCursor_ == cursor) self->releaseMembersCursor(); });
        }
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
        json.StartObject();
        json.Key("server"); json.String(server_); json.Key("channel"); json.String(std::to_string(channelId_));
        json.Key("generation"); json.String(generation_);
        json.Key("state"); json.String(snapshot->state_);
        json.Key("membership"); json.String(std::to_string(snapshot->membership_));
        json.Key("revision"); json.String(std::to_string(snapshot->revision_));
        json.Key("case_mapping"); json.String(snapshot->caseMapping_);
        json.Key("role_modes"); json.String(snapshot->roleModes_);
        json.Key("mapping_generation"); json.String(std::to_string(snapshot->mappingGeneration_));
        json.Key("availability_generation"); json.String(std::to_string(snapshot->availabilityGeneration_));
        json.Key("count"); if(snapshot->state_ == "ready") json.String(std::to_string(snapshot->members_.size())); else json.Null();
        json.Key("members"); json.RawValue(entries.GetString(), entries.GetSize(), rapidjson::kArrayType);
        json.Key("cursor"); if(more) json.String(membersCursor_); else json.Null();
        json.EndObject();
        result(request, {buffer.GetString(), buffer.GetSize()}, MembersScope{subscription_, snapshot->membership_, snapshot->mappingGeneration_, snapshot->availabilityGeneration_, snapshot->caseMapping_, *request.id_, snapshot->state_, membersCursor_});
        if(!more) releaseMembersCursor();
    }

    void WebSocketConnection::pumpMembers()
    {
        if(!membersDirty_ || !membersObserver_ || stopped_ || closing_ || writing_ || !output_.empty() || !validSession()) return;
        membersDirty_ = false;
        const auto current = user_->roster(server_, channelId_);
        if(membersSnapshot_ && (current->membership_ != membersSnapshot_->membership_ ||
            current->mappingGeneration_ != membersSnapshot_->mappingGeneration_ || current->availabilityGeneration_ != membersSnapshot_->availabilityGeneration_ || current->caseMapping_ != membersSnapshot_->caseMapping_ || current->state_ != "ready")) releaseMembersCursor();
        if(current->revision_ == membersRevision_) return;
        membersRevision_ = current->revision_;
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
        json.StartObject(); json.Key("type"); json.String("event"); json.Key("event"); json.String("members.changed");
        json.Key("data"); json.StartObject();
        json.Key("server"); json.String(server_); json.Key("channel"); json.String(std::to_string(channelId_));
        json.Key("generation"); json.String(generation_);
        json.Key("revision"); json.String(std::to_string(current->revision_));
        json.Key("membership"); json.String(std::to_string(current->membership_));
        json.Key("mapping_generation"); json.String(std::to_string(current->mappingGeneration_));
        json.Key("availability_generation"); json.String(std::to_string(current->availabilityGeneration_));
        json.EndObject(); json.EndObject();
        if(validSession()) queue(WebSocketFrameOpcode::Text, {buffer.GetString(), buffer.GetString() + buffer.GetSize()});
    }

    std::string WebSocketConnection::controlResult(const ControlDelivery &delivery, const std::string &state) const
    {
        rapidjson::StringBuffer buffer; rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
        json.StartObject(); json.Key("server"); json.String(delivery.server_); json.Key("generation"); json.String(delivery.generation_);
        if(delivery.channelId_)
        {
            json.Key("channel"); json.String(std::to_string(delivery.channelId_));
            json.Key("join"); json.String(delivery.scope_->joinToken_);
            if(!delivery.scope_->memberToken_.empty())
            {
                json.Key("membership"); json.String(std::to_string(delivery.scope_->rosterMembership_));
                json.Key("member"); json.String(delivery.scope_->memberToken_);
                json.Key("nickname"); json.String(delivery.scope_->nickname_);
            }
        }
        if(!delivery.scope_->detail_.empty()) { json.Key("detail"); json.String(delivery.scope_->detail_); }
        json.Key("state"); json.String(state); json.EndObject();
        return {buffer.GetString(), buffer.GetSize()};
    }

    void WebSocketConnection::clearControl()
    {
        if(interactiveControl_) interactiveControl_->current_ = false;
        interactiveControl_.reset();
    }

    void WebSocketConnection::interactiveControl(const SudaGureumRequest &request)
    {
        rapidjson::Document envelope;
        if(request.parameters_.empty() || envelope.Parse<rapidjson::kParseIterativeFlag>(request.parameters_.c_str()).HasParseError())
        { error(request, "invalid_request"); return; }
        const auto &params = envelope["params"];
        std::set<std::string> fields;
        for(auto it = params.MemberBegin(); it != params.MemberEnd(); ++it)
            if(!fields.emplace(it->name.GetString(), it->name.GetStringLength()).second || !it->value.IsString())
            { error(request, "invalid_request"); return; }
        const bool away = request.operation_ == "irc.away", topic = request.operation_ == "channel.topic",
            role = request.operation_ == "channel.role", invite = request.operation_ == "channel.invite", kick = request.operation_ == "channel.kick";
        const bool channelOperation = topic || role || invite || kick, memberOperation = role || kick;
        const auto argument = topic ? "text" : role ? "mode" : away || kick ? "reason" : "nickname";
        const std::string command = topic ? "TOPIC" : role ? "MODE" : invite ? "INVITE" : kick ? "KICK" : away ? "AWAY" : "NICK";
        auto expected = std::set<std::string>{"server", "generation"};
        if(!kick || params.HasMember("reason")) expected.insert(argument);
        if(channelOperation) { expected.insert("channel"); expected.insert("join"); }
        if(memberOperation) { expected.insert("membership"); expected.insert("member"); }
        if(fields != expected)
        { error(request, "invalid_request"); return; }
        auto value = [&](const char *key) { return std::string(params[key].GetString(), params[key].GetStringLength()); };
        if(!conversationObserver_ || value("server") != server_ || value("generation") != generation_ ||
            (channelOperation && value("channel") != std::to_string(channelId_)))
        { error(request, "stale_scope"); return; }
        const auto controlArgument = kick && !params.HasMember("reason") ? std::string{} : value(argument);
        if(!IrcClient::validControl(command, controlArgument)) { error(request, "invalid_content"); return; }
        if(interactiveControl_) { error(request, "control_busy"); return; }
        const auto servers = user_->servers();
        const auto found = servers.find(server_);
        const auto accepted = Whois::Clock::now();
        const auto target = channelOperation ? user_->channelControlTarget(server_, channelId_, value("join"), accepted) : std::nullopt;
        if(channelOperation && !target) { error(request, "stale_scope"); return; }
        const auto client = target ? target->client_ : found == servers.end() ? nullptr : found->ircClient_.lock();
        const auto connection = client ? client->connectionInfo() : IrcClient::ConnectionInfo{};
        if(!client || connection.state_ != IrcClient::ConnectionInfo::Connected)
        { error(request, "unavailable"); return; }
        auto scope = target ? target->scope_ : std::make_shared<IrcClient::ControlScope>();
        scope->attempt_ = connection.attempt_; scope->command_ = command; scope->argument_ = controlArgument;
        scope->accepted_ = accepted;
        if(memberOperation)
        {
            uint64_t membership = 0;
            if(!counter(params["membership"], membership)) { error(request, "invalid_request"); return; }
            const auto member = user_->whoisTarget(server_, channelId_, membership, value("member"), accepted);
            if(!member || member->client_ != client || member->scope_->attempt_ != scope->attempt_ ||
                member->scope_->membership_ != scope->membership_) { error(request, "stale_scope"); return; }
            scope->nickname_ = member->scope_->nickname_; scope->memberToken_ = member->scope_->memberToken_;
            scope->rosterMembership_ = member->scope_->rosterMembership_;
            scope->mappingGeneration_ = member->scope_->mappingGeneration_; scope->availabilityGeneration_ = member->scope_->availabilityGeneration_;
        }
        const auto weakScope = std::weak_ptr<IrcClient::ControlScope>(scope);
        const auto weakUser = std::weak_ptr<User>(user_);
        const auto weakClient = std::weak_ptr<IrcClient>(client);
        const auto session = session_;
        scope->authorized_ = [weakScope, weakUser, weakClient, session, server = server_]
        {
            const auto scope = weakScope.lock(); const auto user = weakUser.lock(); const auto client = weakClient.lock();
            const auto authorized = UserSessions::instance().get(session.sessionKey_);
            if(!scope || !scope->current_ || !user || !client || !authorized || authorized->userId_ != session.userId_) return false;
            const auto current = user->serverInfo(client.get());
            return current && current->name_ == server && current->desiredConnection_ &&
                client->connectionInfo().attempt_ == scope->attempt_;
        };
        scope->valid_ = [authorized = scope->authorized_, weakScope, weakUser, session, server = server_, channel = channelOperation ? channelId_ : 0]
        {
            const auto scope = weakScope.lock(); const auto user = weakUser.lock();
            const auto sessionNow = UserSessions::instance().get(session.sessionKey_);
            if(!scope || !scope->current_ || !user || !sessionNow || sessionNow->userId_ != session.userId_) return false;
            // Deliver observed terminal results after the dispatch target disappears.
            if(channel && scope->terminal_) return true;
            return authorized() && (!channel || user->currentChannelControl(server, channel, *scope));
        };
        interactiveControl_ = scope;
        const auto subscription = subscription_;
        const auto generation = generation_, server = server_;
        const auto controlChannel = channelOperation ? channelId_ : 0;
        const std::weak_ptr<WebSocketConnection> weak = shared_from_this();
        auto reply = request; reply.parameters_.clear();
        client->dispatch([weak, scope, reply, subscription, generation, server, controlChannel](IrcClient &irc)
        {
            irc.requestControl(scope, [weak, scope, reply, subscription, generation, server, controlChannel](std::string state)
            {
                if(auto self = weak.lock()) asio::post(self->strand_, [self, scope, reply, subscription, generation, server, state, controlChannel]
                {
                    if(!self->validSession() || self->subscription_ != subscription || self->interactiveControl_ != scope) return;
                    auto delivery = std::make_shared<ControlDelivery>(ControlDelivery{scope, reply, server, generation, controlChannel});
                    self->result(reply, self->controlResult(*delivery, state), std::nullopt, {}, delivery);
                });
            });
        });
    }

    bool WebSocketConnection::currentPeerEnsure(const std::shared_ptr<PeerEnsureDelivery> &delivery)
    {
        if(!delivery || !delivery->current_ || !*delivery->current_ || delivery->current_ != selectionCurrent_ ||
            stopped_ || closing_ || delivery->subscription_ != subscription_ || delivery->server_ != server_ ||
            delivery->generation_ != generation_ || !conversationObserver_) return false;
        const auto client = delivery->client_.lock();
        const auto owner = client && user_ ? user_->serverInfo(client.get()) : std::nullopt;
        return owner && owner->name_ == server_ && owner->desiredConnection_ &&
            client->peerAvailability() == delivery->availability_ &&
            (!delivery->member_ || user_->currentWhois(server_, delivery->channelId_, *delivery->member_));
    }

    void WebSocketConnection::peerEnsureRequest(const SudaGureumRequest &request)
    {
        rapidjson::Document envelope;
        if(request.parameters_.empty() || envelope.Parse<rapidjson::kParseIterativeFlag>(request.parameters_.c_str()).HasParseError())
        { error(request, "invalid_request"); return; }
        const auto &params = envelope["params"];
        std::set<std::string> fields;
        for(auto member = params.MemberBegin(); member != params.MemberEnd(); ++member)
            if(!fields.emplace(member->name.GetString(), member->name.GetStringLength()).second || !member->value.IsString())
            { error(request, "invalid_request"); return; }
        const bool fromMember = fields == std::set<std::string>{"server", "generation", "channel", "membership", "member"};
        if(!fromMember && fields != std::set<std::string>{"server", "generation", "nickname"})
        { error(request, "invalid_request"); return; }
        auto value = [&](const char *key) { return std::string(params[key].GetString(), params[key].GetStringLength()); };
        if(!conversationObserver_ || value("server") != server_ || value("generation") != generation_)
        { error(request, "stale_scope"); return; }
        std::shared_ptr<IrcClient::WhoisScope> member;
        std::string nickname;
        if(fromMember)
        {
            int64_t selectedChannel = 0;
            uint64_t membership = 0;
            if(conversationKind_ != ConversationKind::Channel || !counter(params["channel"], selectedChannel) ||
                selectedChannel != channelId_ || !counter(params["membership"], membership) || !membership)
            { error(request, "stale_scope"); return; }
            const auto target = user_->whoisTarget(server_, channelId_, membership, value("member"), Whois::Clock::now());
            if(!target) { error(request, "stale_scope"); return; }
            member = target->scope_;
            nickname = member->nickname_;
        }
        else nickname = value("nickname");
        if(!Whois::validNickname(nickname)) { error(request, "invalid_content"); return; }
        const auto servers = user_->servers();
        const auto server = servers.find(server_);
        const auto client = server == servers.end() ? nullptr : server->ircClient_.lock();
        const auto availability = client ? client->peerAvailability() : IrcClient::PeerAvailability{};
        if(!client || !server->desiredConnection_ || !availability.ready_) { error(request, "unavailable"); return; }
        auto delivery = std::make_shared<PeerEnsureDelivery>();
        delivery->request_ = request; delivery->request_.parameters_.clear();
        delivery->client_ = client; delivery->availability_ = availability; delivery->current_ = selectionCurrent_;
        delivery->member_ = member; delivery->channelId_ = fromMember ? channelId_ : 0;
        delivery->subscription_ = subscription_; delivery->server_ = server_; delivery->generation_ = generation_;
        const auto session = session_;
        const auto current = selectionCurrent_;
        const std::weak_ptr<WebSocketConnection> weak = shared_from_this();
        const auto weakUser = std::weak_ptr<User>(user_);
        const auto weakMember = std::weak_ptr<IrcClient::WhoisScope>(member);
        auto authorized = [session, current, weakUser, weakMember, fromMember, server = server_, channel = channelId_]
        {
            const auto owner = UserSessions::instance().get(session.sessionKey_);
            if(!*current || !owner || owner->userId_ != session.userId_) return false;
            if(!fromMember) return true;
            const auto user = weakUser.lock();
            const auto member = weakMember.lock();
            return user && member && user->currentWhois(server, channel, *member);
        };
        if(member) member->valid_ = authorized;
        user_->ensurePeer(server_, nickname, availability, std::move(authorized),
            [weak, delivery](std::optional<ConversationRecord> record, const char *failure)
        {
            if(auto self = weak.lock()) asio::post(self->strand_, [self, delivery, record = std::move(record), failure]
            {
                if(!self->validSession() || self->closing_) return;
                if(!self->currentPeerEnsure(delivery)) { self->error(delivery->request_, "stale_scope"); return; }
                if(failure || !record) { self->error(delivery->request_, failure ? failure : "unavailable"); return; }
                rapidjson::StringBuffer buffer;
                rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
                json.StartObject(); json.Key("server"); json.String(record->serverName_);
                json.Key("conversation"); json.String(std::to_string(record->id_));
                json.Key("kind"); json.String("peer"); json.Key("target"); json.String(record->target_); json.EndObject();
                self->result(delivery->request_, {buffer.GetString(), buffer.GetSize()}, std::nullopt, {}, {}, delivery);
            });
        }, member);
    }

    void WebSocketConnection::noticeRequest(const SudaGureumRequest &request)
    {
        const auto deadline = Whois::Clock::now() + std::chrono::seconds(8);
        rapidjson::Document envelope;
        if(request.parameters_.empty() || envelope.Parse<rapidjson::kParseIterativeFlag |
            rapidjson::kParseValidateEncodingFlag>(request.parameters_.c_str()).HasParseError())
        { error(request, "invalid_request"); return; }
        const auto &params = envelope["params"];
        std::set<std::string> fields;
        for(auto member = params.MemberBegin(); member != params.MemberEnd(); ++member)
            if(!fields.emplace(member->name.GetString(), member->name.GetStringLength()).second || !member->value.IsString())
            { error(request, "invalid_request"); return; }
        if(fields != std::set<std::string>{"server", "conversation", "generation", "target", "text"})
        { error(request, "invalid_request"); return; }
        int64_t source = 0;
        if(!counter(params["conversation"], source) || source <= 0) { error(request, "invalid_request"); return; }
        auto value = [&](const char *key) { return std::string(params[key].GetString(), params[key].GetStringLength()); };
        if(!conversationObserver_ || source != conversationId_ || value("server") != server_ || value("generation") != generation_)
        { error(request, "stale_scope"); return; }
        const auto session = session_;
        const auto selected = selectionCurrent_;
        const std::weak_ptr<WebSocketConnection> weak = shared_from_this();
        auto response = request;
        response.parameters_.clear();
        user_->sendNotice(server_, source, value("target"), value("text"), deadline, [session, selected]
        {
            const auto owner = UserSessions::instance().get(session.sessionKey_);
            return *selected && owner && owner->userId_ == session.userId_;
        }, [weak, response = std::move(response)](IrcClient::NoticeOutcome outcome, const char *failure,
            std::optional<int64_t> destination, std::optional<int64_t> message)
        {
            if(auto self = weak.lock()) asio::post(self->strand_, [self, response, outcome, failure, destination, message]
            {
                if(!self->validSession() || self->closing_) return;
                if(outcome == IrcClient::NoticeOutcome::Rejected)
                {
                    self->error(response, failure);
                    return;
                }
                rapidjson::StringBuffer buffer;
                rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
                json.StartObject();
                json.Key("state"); json.String(outcome == IrcClient::NoticeOutcome::Written ? "written" : "unconfirmed");
                json.Key("history_saved"); json.Bool(message.has_value());
                json.Key("destination"); if(destination) json.String(std::to_string(*destination)); else json.Null();
                json.Key("message"); if(message) json.String(std::to_string(*message)); else json.Null();
                json.EndObject();
                self->result(response, {buffer.GetString(), buffer.GetSize()});
            });
        });
    }

    void WebSocketConnection::submissionRequest(const SudaGureumRequest &request)
    {
        rapidjson::Document envelope;
        if(request.parameters_.empty() || envelope.Parse<rapidjson::kParseIterativeFlag>(request.parameters_.c_str()).HasParseError())
        { error(request, "invalid_request"); return; }
        const auto &params = envelope["params"];
        const bool action = request.operation_ == "submission.action";
        const bool sending = request.operation_ != "submission.get";
        std::set<std::string> fields;
        for(auto member = params.MemberBegin(); member != params.MemberEnd(); ++member)
            if(!fields.emplace(member->name.GetString(), member->name.GetStringLength()).second || !member->value.IsString())
            { error(request, "invalid_request"); return; }
        auto expected = std::set<std::string>{"server", "conversation", "id"};
        if(sending) expected.insert("text");
        if(fields != expected) { error(request, "invalid_request"); return; }
        auto value = [&](const char *key) { return std::string(params[key].GetString(), params[key].GetStringLength()); };
        int64_t channelId = 0;
        const auto id = value("id"), serverName = value("server");
        if(serverName.empty() || !counter(params["conversation"], channelId) || channelId <= 0 || !Submission::validId(id))
        { error(request, "invalid_request"); return; }
        auto user = Users::instance().user(session_.userId_);
        const auto servers = user->servers();
        const auto server = servers.find(serverName);
        if(server == servers.end() || server->name_ != serverName) { error(request, "conversation_not_found"); return; }
        const auto channel = user->conversation(serverName, channelId);
        if(!channel) { error(request, "conversation_not_found"); return; }
        std::optional<Submission> submission;
        if(sending)
        {
            auto text = value("text");
            if(!(action ? Submission::validAction(channel->target_, text) : Submission::validText(channel->target_, text)))
            { error(request, "invalid_content"); return; }
            // The transport validates UTF-8. Resolve ownership and recheck revocation before reserving any send.
            if(!validSession()) return;
            if(action) text = "\x01" "ACTION " + text + "\x01";
            const auto session = session_;
            const auto reserved = user->submit(*server, *channel, id, text, [session]
            {
                const auto current = UserSessions::instance().get(session.sessionKey_);
                return current && current->userId_ == session.userId_;
            });
            if(reserved.conflict_) { error(request, "submission_conflict"); return; }
            submission = reserved.submission_;
        }
        else submission = user->submission(serverName, channelId, id);
        if(!submission) { error(request, "submission_not_found"); return; }
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
        json.StartObject();
        json.Key("server"); json.String(serverName);
        json.Key("conversation"); json.String(std::to_string(channelId));
        submission->writeResult(json);
        json.EndObject(); result(request, {buffer.GetString(), buffer.GetSize()});
    }

    void WebSocketConnection::acknowledgeRead(const SudaGureumRequest &request)
    {
        rapidjson::Document envelope;
        if(request.parameters_.empty() || envelope.Parse<rapidjson::kParseIterativeFlag>(request.parameters_.c_str()).HasParseError())
        { error(request, "invalid_request"); return; }
        const auto &params = envelope["params"];
        std::set<std::string> fields;
        for(auto member = params.MemberBegin(); member != params.MemberEnd(); ++member)
            if(!fields.emplace(member->name.GetString(), member->name.GetStringLength()).second || !member->value.IsString())
            { error(request, "invalid_request"); return; }
        int64_t channelId = 0, displayed = 0;
        if(fields != std::set<std::string>{"server", "conversation", "displayed"} || !params["server"].GetStringLength() ||
            !counter(params["conversation"], channelId) || channelId <= 0 || !counter(params["displayed"], displayed) || displayed <= 0)
        { error(request, "invalid_request"); return; }
        const std::string serverName(params["server"].GetString(), params["server"].GetStringLength());
        auto user = Users::instance().user(session_.userId_);
        const auto servers = user->servers();
        const auto server = servers.find(serverName);
        if(server == servers.end() || server->name_ != serverName ||
            !user->conversation(serverName, channelId))
        { error(request, "conversation_not_found"); return; }
        if(!validSession()) return;
        const auto saved = user->archive().acknowledgeRead(serverName, channelId, displayed);
        if(!saved) { error(request, "invalid_read_position"); return; }
        const auto &channel = saved->conversations_.front();
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
        json.StartObject();
        json.Key("server"); json.String(serverName);
        json.Key("conversation"); json.String(std::to_string(channel.conversationId_));
        json.Key("epoch"); json.String(processEpoch());
        json.Key("read_position"); json.String(std::to_string(channel.readPosition_));
        json.Key("unread"); json.String(std::to_string(channel.count_));
        json.Key("unread_revision"); json.String(std::to_string(saved->revision_));
        json.EndObject(); result(request, {buffer.GetString(), buffer.GetSize()});
    }

    void WebSocketConnection::error(const SudaGureumRequest &request, const char *code)
    {
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
        json.StartObject(); json.Key("type"); json.String("error");
        json.Key("id"); if(request.id_) json.String(*request.id_); else json.Null();
        json.Key("error"); json.StartObject(); json.Key("code"); json.String(code); json.EndObject(); json.EndObject();
        if(validSession()) queue(WebSocketFrameOpcode::Text, {buffer.GetString(), buffer.GetString() + buffer.GetSize()});
    }

    void WebSocketConnection::clearConversation()
    {
        *selectionCurrent_ = false;
        ++subscription_;
        clearControl();
        clearWhois();
        clearMembers();
        if(user_) user_->archive().detach(conversationObserver_);
        conversationObserver_ = 0;
        dirty_ = false;
    }

    void WebSocketConnection::result(const SudaGureumRequest &request, const std::string &data, std::optional<MembersScope> members, std::shared_ptr<WhoisDelivery> whois, std::shared_ptr<ControlDelivery> interactive, std::shared_ptr<PeerEnsureDelivery> peer)
    {
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
        json.StartObject(); json.Key("type"); json.String("result"); json.Key("id"); json.String(*request.id_);
        json.Key("data"); json.RawValue(data.data(), data.size(), rapidjson::kObjectType); json.EndObject();
        if(whois && buffer.GetSize() > Whois::MaxBytes) { clearWhois(); error(request, "whois_overflow"); return; }
        if(members && buffer.GetSize() > 16 * 1024) { releaseMembersCursor(); error(request, "unavailable"); return; }
        if(validSession()) queue(WebSocketFrameOpcode::Text, {buffer.GetString(), buffer.GetString() + buffer.GetSize()}, std::move(members), std::move(whois), std::move(interactive), std::move(peer));
    }

    void WebSocketConnection::openConversation(const SudaGureumRequest &request)
    {
        rapidjson::Document envelope;
        if(request.parameters_.empty() || envelope.Parse<rapidjson::kParseIterativeFlag>(request.parameters_.c_str()).HasParseError())
        { error(request, "invalid_request"); return; }
        const auto &params = envelope["params"];
        if(params.MemberCount() < 3 || params.MemberCount() > 5) { error(request, "invalid_request"); return; }
        std::set<std::string> keys;
        for(auto iterator = params.MemberBegin(); iterator != params.MemberEnd(); ++iterator)
        {
            const auto &member = *iterator;
            const std::string key(member.name.GetString(), member.name.GetStringLength());
            if(!keys.insert(key).second ||
                (key != "server" && key != "conversation" && key != "generation" && key != "position" && key != "history_view") ||
                (key == "position" ? !member.value.IsObject() :
                (!member.value.IsString() || !member.value.GetStringLength())))
            { error(request, "invalid_request"); return; }
        }
        if(!keys.contains("server") || !keys.contains("conversation") || !keys.contains("generation"))
        { error(request, "invalid_request"); return; }
        if(params["generation"].GetStringLength() > 256) { error(request, "invalid_request"); return; }
        auto value = [&](const char *key) { return std::string(params[key].GetString(), params[key].GetStringLength()); };
        const auto historyView = keys.contains("history_view") ? HistoryView::MessagesAndNotices : HistoryView::Messages;
        if(keys.contains("history_view") && value("history_view") != MixedHistoryView)
        { error(request, "invalid_request"); return; }
        const auto requestedServer = value("server"), requestedChannel = value("conversation");
        int64_t id = 0;
        const auto parsed = std::from_chars(requestedChannel.data(), requestedChannel.data() + requestedChannel.size(), id);
        if(parsed.ec != std::errc{} || parsed.ptr != requestedChannel.data() + requestedChannel.size() || id <= 0)
        { error(request, "invalid_request"); return; }
        auto user = Users::instance().user(session_.userId_);
        const auto servers = user->servers();
        const auto server = servers.find(requestedServer);
        if(server == servers.end() || server->name_ != requestedServer)
        { error(request, "conversation_not_found"); return; }
        const auto channel = user->conversation(requestedServer, id);
        if(!channel) { error(request, "conversation_not_found"); return; }
        int64_t after = 0, submission = 0, gap = 0;
        uint64_t send = 0;
        bool continuing = false;
        std::string mode = "snapshot", reset;
        if(keys.contains("position"))
        {
            const auto &position = params["position"];
            std::set<std::string> fields;
            for(auto member = position.MemberBegin(); member != position.MemberEnd(); ++member)
                if(!fields.emplace(member->name.GetString(), member->name.GetStringLength()).second || !member->value.IsString())
                { error(request, "invalid_request"); return; }
            const bool mixedPosition = fields.erase("history_view") != 0;
            if(fields != std::set<std::string>{"server", "conversation", "message", "submission", "gap", "send", "epoch"} ||
                !counter(position["message"], after) || !counter(position["submission"], submission) ||
                !counter(position["gap"], gap) || !counter(position["send"], send))
            { error(request, "invalid_request"); return; }
            auto same = [&](const char *key, const std::string &expected)
            { return std::string_view(position[key].GetString(), position[key].GetStringLength()) == expected; };
            if(!same("server", requestedServer) || !same("conversation", std::to_string(id))) reset = "conversation_mismatch";
            else if(mixedPosition != (historyView == HistoryView::MessagesAndNotices) ||
                (mixedPosition && !same("history_view", MixedHistoryView))) reset = "history_view_mismatch";
            else if(after && !user->archive().readMessageContext(requestedServer, id, after, 0, 0, historyView))
                reset = "message_boundary_unavailable";
            else
            {
                continuing = true;
                const auto high = user->archive().submissionChanges(requestedServer, id, 0, 0).revision_;
                const auto collection = channel->kind_ == ConversationKind::Channel ?
                    user->collectionInfo(requestedServer, id, gap) : CollectionInfo{};
                if(submission > high || (gap && (collection.gaps_.empty() || collection.gaps_.front().id_ != gap)))
                { submission = high; gap = 0; reset = "durable_position_unavailable"; }
                if(reset.empty() && !same("epoch", processEpoch())) reset = "process_restarted";
                else if(send > user->conversationState(requestedServer, id).sendRevision_)
                    if(reset.empty()) reset = "transient_position_unavailable";
            }
            mode = reset.empty() ? "resumed" : "fresh_state";
        }
        clearConversation();
        selectionCurrent_ = std::make_shared<std::atomic<bool>>(true);
        user_ = std::move(user); server_ = requestedServer; channel_ = channel->target_;
        conversationId_ = id; conversationKind_ = channel->kind_; historyView_ = historyView;
        channelId_ = conversationKind_ == ConversationKind::Channel ? id : 0; generation_ = value("generation"); messageId_ = 0;
        submissionRevision_ = continuing ? submission : user_->archive().submissionChanges(server_, conversationId_, 0, 0).revision_;
        gapId_ = continuing ? gap : 0; sendRevision_ = 0; lastState_.clear(); initialSubmissions_.clear();
        recentCollection_ = !continuing || reset == "durable_position_unavailable"; batchMore_ = false;
        mode_ = std::move(mode); history_ = continuing ? "continued" : "recent"; reset_ = std::move(reset);
        const auto subscription = subscription_;
        const std::weak_ptr<WebSocketConnection> weak = shared_from_this();
        const auto pending = std::make_shared<std::atomic<bool>>(false);
        conversationObserver_ = user_->archive().observe(server_, conversationId_, [weak, subscription, pending]
        {
            if(!pending->exchange(true))
                if(auto self = weak.lock()) asio::post(self->strand_, [self, subscription, pending]
                { *pending = false; self->changed(subscription); });
        });
        if(!continuing || reset_ == "process_restarted" || reset_ == "durable_position_unavailable")
            for(auto &submission : user_->recentSubmissions(server_, conversationId_))
            {
                if(initialSubmissions_.size() == BatchSize) break;
                initialSubmissions_.push_back(std::move(submission));
            }
        auto entries = continuing ? user_->archive().readLaterMessages(server_, conversationId_, after, BatchSize + 1, historyView_) :
            user_->archive().readRecentMessages(server_, conversationId_, BatchSize, historyView_);
        const bool more = entries.size() > BatchSize;
        if(more) entries.resize(BatchSize);
        messageId_ = entries.empty() ? (continuing ? after : 0) : entries.back().id_;
        const auto state = conversationState();
        batchMore_ = more || stateMore_;
        const auto data = conversationData(entries, state);
        mode_ = "live"; history_ = "continued"; reset_.clear();
        dirty_ = true; // Drain commits made after the snapshot even if their wake-up is still queued.
        result(request, data);
    }

    void WebSocketConnection::clearAccount()
    {
        ++accountSubscription_;
        if(user_) user_->archive().detach(accountObserver_);
        accountObserver_ = 0;
        accountDirty_ = false;
    }

    void WebSocketConnection::mentionRequest(const SudaGureumRequest &request)
    {
        rapidjson::Document envelope;
        if(request.parameters_.empty() || envelope.Parse<rapidjson::kParseIterativeFlag>(request.parameters_.c_str()).HasParseError())
        { error(request, "invalid_request"); return; }
        const auto &params = envelope["params"];
        std::optional<int64_t> after;
        if(params.MemberCount())
        {
            int64_t id;
            if(params.MemberCount() != 1 || !params.HasMember("after") || !counter(params["after"], id))
            { error(request, "invalid_request"); return; }
            after = id;
        }
        const auto changes = Users::instance().user(session_.userId_)->archive().mentionChanges(BatchSize, after);
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
        json.StartObject(); json.Key("through"); json.String(std::to_string(changes.through_));
        json.Key("more"); json.Bool(changes.more_); json.Key("entries"); json.StartArray();
        for(const auto &mention : changes.mentions_)
        {
            json.StartObject(); json.Key("message"); json.String(std::to_string(mention.id_));
            json.Key("server"); json.String(mention.serverName_); json.Key("conversation"); json.String(std::to_string(mention.conversationId_));
            json.Key("sender"); json.String(mention.nickname_); json.Key("text"); json.String(mention.message_);
            json.Key("target"); json.String(std::format("/history?conversation={}&message={}#message-{}", mention.conversationId_, mention.id_, mention.id_));
            json.EndObject();
        }
        json.EndArray(); json.EndObject(); result(request, {buffer.GetString(), buffer.GetSize()});
    }

    void WebSocketConnection::openAccount(const SudaGureumRequest &request)
    {
        rapidjson::Document envelope;
        if(request.parameters_.empty() || envelope.Parse<rapidjson::kParseIterativeFlag>(request.parameters_.c_str()).HasParseError())
        { error(request, "invalid_request"); return; }
        const auto &params = envelope["params"];
        if((params.MemberCount() != 1 && params.MemberCount() != 2) || !params.HasMember("generation") || !params["generation"].IsString() ||
            !params["generation"].GetStringLength() || params["generation"].GetStringLength() > 256)
        { error(request, "invalid_request"); return; }
        std::set<std::string> keys;
        for(auto member = params.MemberBegin(); member != params.MemberEnd(); ++member)
        {
            const std::string key(member->name.GetString(), member->name.GetStringLength());
            if(!keys.insert(key).second || (key != "generation" && key != "mentions_before"))
            { error(request, "invalid_request"); return; }
        }
        std::optional<int64_t> before;
        if(params.HasMember("mentions_before"))
        {
            int64_t id;
            if(!counter(params["mentions_before"], id) || id <= 0) { error(request, "invalid_request"); return; }
            before = id;
        }
        clearAccount();
        user_ = Users::instance().user(session_.userId_);
        accountGeneration_.assign(params["generation"].GetString(), params["generation"].GetStringLength());
        accountRevision_ = 0;
        mentionsBefore_ = before;
        const auto subscription = accountSubscription_;
        const std::weak_ptr<WebSocketConnection> weak = shared_from_this();
        const auto pending = std::make_shared<std::atomic<bool>>(false);
        accountObserver_ = user_->archive().observe({}, {}, [weak, subscription, pending]
        {
            if(!pending->exchange(true))
                if(auto self = weak.lock()) asio::post(self->strand_, [self, subscription, pending]
                {
                    *pending = false;
                    if(subscription != self->accountSubscription_ || self->stopped_) return;
                    self->accountDirty_ = true;
                    self->pumpSubscriptions();
                });
        });
        lastAccountState_ = accountState();
        const auto data = accountData(lastAccountState_);
        accountDirty_ = true;
        result(request, data);
    }

    std::string WebSocketConnection::accountState()
    {
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
        const auto unread = user_->archive().unreadState(BatchSize, mentionsBefore_);
        json.StartObject(); json.Key("servers"); json.StartArray();
        for(const auto &server : user_->servers())
        {
            json.StartObject(); json.Key("key"); json.String(server.name_);
            json.Key("name"); json.String(server.displayName_); json.Key("label"); json.String(server.label_);
            json.Key("edit_revision"); json.String(server.editRevision_);
            json.Key("desired_connection"); json.Bool(server.desiredConnection_);
            constexpr const char *connections[] = {"stopped", "connecting", "connected", "waiting_to_retry", "needs_attention"};
            json.Key("connection"); json.StartObject();
            json.Key("state"); json.String(stateName(server.connectionInfo_.state_, connections));
            json.Key("diagnostic"); json.String(server.connectionInfo_.diagnostic_);
            json.Key("retry_eligible"); json.Bool(server.desiredConnection_ && !server.connectionInfo_.retryToken_.empty());
            json.Key("retry_token"); json.String(server.connectionInfo_.retryToken_);
            json.Key("channel_types");
            if(server.connectionInfo_.channelTypes_) json.String(*server.connectionInfo_.channelTypes_); else json.Null();
            json.EndObject();
            json.Key("conversations"); json.StartArray();
            for(const auto &record : unread.catalog_)
            {
                if(record.serverName_ != server.name_) continue;
                json.StartObject(); json.Key("id"); json.String(std::to_string(record.id_));
                json.Key("kind"); json.String(record.kind_ == ConversationKind::Channel ? "channel" : "peer");
                json.Key("target"); json.String(record.target_);
                if(record.kind_ == ConversationKind::Channel)
                {
                    const auto membership = user_->membershipInfo(server.name_, record.target_);
                    json.Key("desired_membership"); json.Bool(*record.desiredMembership_);
                    constexpr const char *memberships[] = {"joining", "joined", "refused", "leaving", "archived", "stopped"};
                    json.Key("membership"); json.StartObject(); json.Key("state"); json.String(stateName(membership.state_, memberships));
                    json.Key("reason"); json.String(membership.reason_); json.EndObject();
                }
                json.EndObject();
            }
            json.EndArray(); json.EndObject();
        }
        json.EndArray();
        json.Key("mention_through"); json.String(std::to_string(unread.mentionThrough_));
        json.Key("unread"); json.StartObject();
        json.Key("revision"); json.String(std::to_string(unread.unread_.revision_));
        json.Key("conversations"); json.StartArray();
        for(const auto &channel : unread.unread_.conversations_)
        {
            json.StartObject(); json.Key("conversation"); json.String(std::to_string(channel.conversationId_));
            json.Key("read_position"); json.String(std::to_string(channel.readPosition_));
            json.Key("count"); json.String(std::to_string(channel.count_)); json.EndObject();
        }
        json.EndArray(); json.EndObject();
        json.Key("mentions"); json.StartObject();
        json.Key("revision"); json.String(std::to_string(unread.mentions_.revision_));
        json.Key("before"); if(mentionsBefore_) json.String(std::to_string(*mentionsBefore_)); else json.Null();
        json.Key("more"); json.Bool(unread.mentions_.more_); json.Key("entries"); json.StartArray();
        for(const auto &mention : unread.mentions_.mentions_)
        {
            json.StartObject(); json.Key("message"); json.String(std::to_string(mention.id_));
            json.Key("server"); json.String(mention.serverName_); json.Key("conversation"); json.String(std::to_string(mention.conversationId_));
            json.Key("sender"); json.String(mention.nickname_); json.Key("text"); json.String(mention.message_);
            json.Key("target"); json.String(std::format("/history?conversation={}&message={}#message-{}", mention.conversationId_, mention.id_, mention.id_));
            json.EndObject();
        }
        json.EndArray(); json.EndObject(); json.EndObject();
        return {buffer.GetString(), buffer.GetSize()};
    }

    std::string WebSocketConnection::accountData(const std::string &state)
    {
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
        json.StartObject(); json.Key("generation"); json.String(accountGeneration_);
        json.Key("scope"); json.String(session_.unreadScope_);
        const auto notificationIdentity = std::string("SudaGureum notifications:") + session_.userId_;
        json.Key("notification_scope"); json.String(hashSha1ToHexString({notificationIdentity.begin(), notificationIdentity.end()}));
        json.Key("epoch"); json.String(processEpoch()); json.Key("revision"); json.String(std::to_string(++accountRevision_));
        json.Key("state"); json.RawValue(state.data(), state.size(), rapidjson::kObjectType); json.EndObject();
        return {buffer.GetString(), buffer.GetSize()};
    }

    void WebSocketConnection::pumpAccount()
    {
        if(!accountDirty_ || !accountObserver_ || writing_ || !output_.empty() || closing_ || !validSession()) return;
        accountDirty_ = false;
        try
        {
            auto state = accountState();
            if(state == lastAccountState_) return;
            lastAccountState_ = std::move(state);
            const auto data = accountData(lastAccountState_);
            const auto event = std::string("{\"type\":\"event\",\"event\":\"account.batch\",\"data\":") + data + "}";
            if(validSession()) queue(WebSocketFrameOpcode::Text, {event.begin(), event.end()});
        }
        catch(const std::exception &) { stop(); }
    }

    void WebSocketConnection::pumpSubscriptions()
    {
        if(writing_ || !output_.empty()) return;
        // Each completed frame gives both subscriptions a turn, including multi-page recovery.
        // Advance after the first producer that actually starts a write. A busy
        // roster must not outrun history or account recovery on a shared socket.
        for(size_t tried = 0; tried < 3; ++tried)
        {
            const auto turn = subscriptionTurn_;
            subscriptionTurn_ = (subscriptionTurn_ + 1) % 3;
            if(turn == 0) pumpAccount();
            else if(turn == 1) pumpConversation();
            else pumpMembers();
            if(writing_ || !output_.empty()) return;
        }
    }

    void WebSocketConnection::changed(uint64_t subscription)
    {
        if(subscription != subscription_ || stopped_) return;
        dirty_ = true;
        pumpSubscriptions();
    }

    std::string WebSocketConnection::conversationState()
    {
        const auto state = user_->conversationState(server_, conversationId_);
        SubmissionChanges submissions;
        if(initialSubmissions_.empty()) submissions = user_->submissionChanges(server_, conversationId_, submissionRevision_, BatchSize);
        else
        {
            submissions.revision_ = submissionRevision_;
            while(!initialSubmissions_.empty() && submissions.submissions_.size() < BatchSize)
            {
                submissions.submissions_.push_back(std::move(initialSubmissions_.front()));
                initialSubmissions_.pop_front();
            }
            submissions.more_ = history_ == "continued" || !initialSubmissions_.empty();
        }
        const auto collection = conversationKind_ == ConversationKind::Channel ?
            user_->collectionInfo(server_, conversationId_, recentCollection_ ? std::nullopt : std::optional(gapId_), recentCollection_) : CollectionInfo{};
        recentCollection_ = false;
        submissionRevision_ = submissions.revision_;
        sendRevision_ = state.sendRevision_;
        if(!collection.gaps_.empty()) gapId_ = collection.gaps_.back().id_;
        stateMore_ = submissions.more_ || collection.more_;
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
        auto timestamp = [&](const auto &time)
        { json.String(std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(time.time_since_epoch()).count())); };
        json.StartObject();
        if(conversationKind_ == ConversationKind::Channel)
        {
            json.Key("topic"); json.StartObject();
            json.Key("text"); if(state.topic_.text_) json.String(*state.topic_.text_); else json.Null();
            json.Key("state"); json.String(state.topic_.current_ ? "current" : state.topic_.text_ ? "last_known" : "waiting");
            json.Key("revision"); json.String(std::to_string(state.topic_.revision_)); json.EndObject();
            json.Key("controls"); json.StartObject(); json.Key("available"); json.Bool(!state.joinToken_.empty());
            json.Key("join"); if(state.joinToken_.empty()) json.Null(); else json.String(state.joinToken_);
            json.EndObject();
            constexpr const char *membership[] = {"joining", "joined", "refused", "leaving", "archived", "stopped"};
            json.Key("membership"); json.StartObject(); json.Key("state"); json.String(stateName(state.membership_.state_, membership));
            json.Key("reason"); json.String(state.membership_.reason_);
            json.Key("membership_revision"); json.String(state.membershipRevision_); json.EndObject();
        }
        json.Key("send"); json.StartObject(); json.Key("available"); json.Bool(state.sendAvailable_);
        json.Key("feedback"); json.String(state.feedback_); json.EndObject();
        stateFingerprint_.assign(buffer.GetString(), buffer.GetSize());
        if(conversationKind_ == ConversationKind::Channel)
        {
            constexpr const char *collectionStates[] = {"waiting", "collecting", "interrupted", "unknown", "absent"};
            json.Key("collection"); json.StartObject(); json.Key("state"); json.String(stateName(collection.state_, collectionStates));
            stateFingerprint_.assign(buffer.GetString(), buffer.GetSize());
            json.Key("more"); json.Bool(collection.more_); json.Key("gaps"); json.StartArray();
            for(const auto &gap : collection.gaps_)
            {
                json.StartObject();
                const auto gapStart = buffer.GetSize() - 1;
                json.Key("id"); json.String(std::to_string(gap.id_));
                json.Key("after_message"); json.String(std::to_string(gap.afterMessageId_));
                json.Key("stopped_at"); timestamp(gap.stoppedAt_);
                json.Key("resumed_at"); if(gap.resumedAt_) timestamp(*gap.resumedAt_); else json.Null();
                json.Key("uncertain_start"); json.Bool(gap.uncertainStart_);
                json.Key("reason"); json.String(gap.reason_ == CollectionGap::Outage ? "outage" : "planned_absence");
                json.Key("left_at"); if(gap.leftAt_) timestamp(*gap.leftAt_); else json.Null(); json.EndObject();
                if(&gap == &collection.gaps_.back()) stateFingerprint_.append(buffer.GetString() + gapStart, buffer.GetSize() - gapStart);
            }
            json.EndArray(); json.EndObject();
        }
        json.Key("submissions"); json.StartObject(); json.Key("more"); json.Bool(submissions.more_);
        json.Key("changes"); json.StartArray();
        for(const auto &submission : submissions.submissions_)
        {
            json.StartObject(); json.Key("id"); json.String(submission.id_); json.Key("text"); json.String(submission.text_);
            json.Key("state"); json.String(submissionName(submission.state_)); json.Key("sender"); json.String(submission.nickname_);
            json.Key("message"); if(submission.archiveId_) json.String(std::to_string(*submission.archiveId_)); else json.Null();
            json.Key("error"); json.String(submission.error_); json.EndObject();
        }
        json.EndArray(); json.EndObject(); json.EndObject();
        stateChanged_ = stateFingerprint_ != lastState_ || !submissions.submissions_.empty();
        return {buffer.GetString(), buffer.GetSize()};
    }

    std::string WebSocketConnection::conversationData(const std::vector<LogLine> &entries, const std::string &state)
    {
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
        json.StartObject(); json.Key("server"); json.String(server_);
        json.Key("conversation"); json.String(std::to_string(conversationId_)); json.Key("kind"); json.String(conversationKind_ == ConversationKind::Channel ? "channel" : "peer");
        json.Key("generation"); json.String(generation_);
        json.Key("mode"); json.String(mode_); json.Key("history"); json.String(history_);
        json.Key("reset"); if(reset_.empty()) json.Null(); else json.String(reset_);
        json.Key("more"); json.Bool(batchMore_);
        json.Key("entries"); json.StartArray();
        for(const auto &entry : entries)
        {
            json.StartObject(); json.Key("id"); json.String(std::to_string(entry.id_));
            json.Key("timestamp"); json.String(std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(entry.time_.time_since_epoch()).count()));
            json.Key("sender"); json.String(entry.nickname_);
            json.Key("kind"); json.String(entry.logType_ == LogLine::NOTICE ? "notice" : "message");
            json.Key("direction"); json.String(entry.incoming_ ? "incoming" : "outgoing");
            json.Key("text"); json.String(entry.message_);
            if(entry.sendState_)
            {
                json.Key("submission"); json.String(entry.submissionId_);
                json.Key("outcome"); json.String(submissionName(*entry.sendState_));
                json.Key("error"); json.String(entry.sendError_);
            }
            json.EndObject();
        }
        json.EndArray(); json.Key("state"); json.RawValue(state.data(), state.size(), rapidjson::kObjectType);
        json.Key("position"); json.StartObject();
        json.Key("server"); json.String(server_); json.Key("conversation"); json.String(std::to_string(conversationId_));
        json.Key("epoch"); json.String(processEpoch());
        if(historyView_ == HistoryView::MessagesAndNotices) { json.Key("history_view"); json.String(MixedHistoryView); }
        json.Key("message"); json.String(std::to_string(messageId_));
        json.Key("submission"); json.String(std::to_string(submissionRevision_));
        json.Key("gap"); json.String(std::to_string(gapId_));
        json.Key("send"); json.String(std::to_string(sendRevision_)); json.EndObject(); json.EndObject();
        lastState_ = stateFingerprint_;
        return {buffer.GetString(), buffer.GetSize()};
    }

    void WebSocketConnection::pumpConversation()
    {
        if(!dirty_ || !conversationObserver_ || writing_ || !output_.empty() || closing_ || !validSession()) return;
        dirty_ = false;
        try
        {
            auto entries = user_->archive().readLaterMessages(server_, conversationId_, messageId_, BatchSize + 1, historyView_);
            const bool more = entries.size() > BatchSize;
            if(more) entries.resize(BatchSize);
            const auto state = conversationState();
            const bool completed = batchMore_ && !more && !stateMore_;
            if(entries.empty() && !stateChanged_ && !completed) return;
            if(!entries.empty()) messageId_ = entries.back().id_;
            batchMore_ = more || stateMore_;
            const auto data = conversationData(entries, state);
            const auto envelope = std::string("{\"type\":\"event\",\"event\":\"conversation.batch\",\"data\":") + data + "}";
            dirty_ = batchMore_;
            if(validSession()) queue(WebSocketFrameOpcode::Text, {envelope.begin(), envelope.end()});
        }
        catch(const std::exception &) { stop(); }
    }
}
