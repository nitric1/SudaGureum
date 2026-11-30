#include "Common.h"
#include "WebSocketServer.h"
#include "Configure.h"
#include "Default.h"
#include "Log.h"
#include "User.h"

namespace SudaGureum
{
    namespace
    {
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
        : strand_(std::move(strand)), socket_(std::move(socket)), session_(std::move(session)), closeTimer_(strand_) {}

    WebSocketConnection::~WebSocketConnection()
    {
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
        std::vector<uint8_t> data = payload;
        if(data.empty()) data = {uint8_t(code >> 8), uint8_t(code)};
        queue(WebSocketFrameOpcode::Close, std::move(data));
        closeTimer_.expires_after(std::chrono::seconds(Configure::instance().getAs(
            "websocket_server_close_timeout_sec", DefaultConfigureValue::WebSocketServerCloseTimeoutSec)));
        closeTimer_.async_wait([self = shared_from_this()](const auto &ec) { if(!ec) self->stop(); });
    }

    void WebSocketConnection::queue(WebSocketFrameOpcode opcode, std::vector<uint8_t> payload)
    {
        if(stopped_ || revoked_) return;
        auto frame = encodeFrame(opcode, payload);
        if(writing_ && (pendingBytes_ > MaxPendingBytes || frame.size() > MaxPendingBytes - pendingBytes_)) { stop(); return; }
        pendingBytes_ += frame.size();
        output_.push_back(std::move(frame));
        writeNext();
    }

    void WebSocketConnection::writeNext()
    {
        if(stopped_ || writing_ || output_.empty()) return;
        if(!validSession()) { stop(); return; }
        writing_ = true;
        auto frame = std::move(output_.front());
        output_.pop_front();
        pendingBytes_ -= frame.size();
        socket_->asyncWrite(std::move(frame), [self = shared_from_this()](const auto &ec, size_t)
        {
            self->writing_ = false;
            if(self->stopped_) return;
            if(ec || (self->closing_ && self->closeReceived_ && self->output_.empty())) { self->stop(); return; }
            self->writeNext();
            self->pumpConversation();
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
                json.Key("data"); json.StartObject();
                json.Key("servers"); json.StartArray();
                for(const auto &server : servers)
                {
                    json.StartObject();
                    json.Key("key"); json.String(server.name_);
                    json.Key("name"); json.String(server.displayName_);
                    json.Key("channels"); json.StartArray();
                    for(const auto &channel : server.catalog_.channels_)
                    {
                        json.StartObject();
                        json.Key("id"); json.String(std::to_string(channel.id_));
                        json.Key("name"); json.String(channel.channel_);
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
        ++subscription_;
        if(user_) user_->archive().detach(conversationObserver_);
        conversationObserver_ = 0;
        dirty_ = false;
    }

    void WebSocketConnection::openConversation(const SudaGureumRequest &request)
    {
        rapidjson::Document envelope;
        if(request.parameters_.empty() || envelope.Parse<rapidjson::kParseIterativeFlag>(request.parameters_.c_str()).HasParseError())
        { error(request, "invalid_request"); return; }
        const auto &params = envelope["params"];
        if(params.MemberCount() != 3) { error(request, "invalid_request"); return; }
        std::set<std::string> keys;
        for(auto iterator = params.MemberBegin(); iterator != params.MemberEnd(); ++iterator)
        {
            const auto &member = *iterator;
            if(!keys.emplace(member.name.GetString(), member.name.GetStringLength()).second || !member.value.IsString() ||
                !member.value.GetStringLength())
            { error(request, "invalid_request"); return; }
        }
        if(!keys.contains("server") || !keys.contains("channel") || !keys.contains("generation"))
        { error(request, "invalid_request"); return; }
        if(params["generation"].GetStringLength() > 256) { error(request, "invalid_request"); return; }
        auto value = [&](const char *key) { return std::string(params[key].GetString(), params[key].GetStringLength()); };
        const auto requestedServer = value("server"), requestedChannel = value("channel");
        int64_t id = 0;
        const auto parsed = std::from_chars(requestedChannel.data(), requestedChannel.data() + requestedChannel.size(), id);
        if(parsed.ec != std::errc{} || parsed.ptr != requestedChannel.data() + requestedChannel.size() || id <= 0)
        { error(request, "invalid_request"); return; }
        auto user = Users::instance().user(session_.userId_);
        const auto servers = user->servers();
        const auto server = servers.find(requestedServer);
        if(server == servers.end() || server->name_ != requestedServer)
        { error(request, "conversation_not_found"); return; }
        const auto channel = std::ranges::find(server->catalog_.channels_, id, &ChannelRecord::id_);
        if(channel == server->catalog_.channels_.end()) { error(request, "conversation_not_found"); return; }
        clearConversation();
        user_ = std::move(user); server_ = requestedServer; channel_ = channel->channel_;
        channelId_ = id; generation_ = value("generation"); messageId_ = 0;
        submissionRevision_ = gapId_ = 0; sendRevision_ = 0; lastState_.clear();
        const auto subscription = subscription_;
        const std::weak_ptr<WebSocketConnection> weak = shared_from_this();
        const auto pending = std::make_shared<std::atomic<bool>>(false);
        conversationObserver_ = user_->archive().observe(server_, channel_, [weak, subscription, pending]
        {
            if(!pending->exchange(true))
                if(auto self = weak.lock()) asio::post(self->strand_, [self, subscription, pending]
                { *pending = false; self->changed(subscription); });
        });
        const auto entries = user_->archive().readRecentMessages(server_, channel_, BatchSize);
        if(!entries.empty()) messageId_ = entries.back().id_;
        const auto data = conversationData(entries, conversationState());
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
        json.StartObject(); json.Key("type"); json.String("result"); json.Key("id"); json.String(*request.id_);
        json.Key("data"); json.RawValue(data.data(), data.size(), rapidjson::kObjectType); json.EndObject();
        dirty_ = true; // Drain commits made after the snapshot even if their wake-up is still queued.
        if(validSession()) queue(WebSocketFrameOpcode::Text, {buffer.GetString(), buffer.GetString() + buffer.GetSize()});
    }

    void WebSocketConnection::changed(uint64_t subscription)
    {
        if(subscription != subscription_ || stopped_) return;
        dirty_ = true;
        pumpConversation();
    }

    std::string WebSocketConnection::conversationState()
    {
        const auto state = user_->conversationState(server_, channel_);
        const auto submissions = user_->submissionChanges(server_, channel_, submissionRevision_, BatchSize);
        const auto collection = user_->collectionInfo(server_, channel_, gapId_);
        submissionRevision_ = submissions.revision_;
        sendRevision_ = state.sendRevision_;
        if(!collection.gaps_.empty()) gapId_ = collection.gaps_.back().id_;
        stateMore_ = submissions.more_ || collection.more_;
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
        auto timestamp = [&](const auto &time)
        { json.String(std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(time.time_since_epoch()).count())); };
        json.StartObject(); json.Key("topic"); json.StartObject();
        json.Key("text"); if(state.topic_.text_) json.String(*state.topic_.text_); else json.Null();
        json.Key("state"); json.String(state.topic_.current_ ? "current" : state.topic_.text_ ? "last_known" : "waiting");
        json.Key("revision"); json.String(std::to_string(state.topic_.revision_)); json.EndObject();
        constexpr const char *membership[] = {"joining", "joined", "refused", "leaving", "archived", "stopped"};
        json.Key("membership"); json.StartObject(); json.Key("state"); json.String(membership[state.membership_.state_]);
        json.Key("reason"); json.String(state.membership_.reason_); json.EndObject();
        json.Key("send"); json.StartObject(); json.Key("available"); json.Bool(state.sendAvailable_);
        json.Key("feedback"); json.String(state.feedback_); json.EndObject();
        constexpr const char *collectionStates[] = {"waiting", "collecting", "interrupted", "unknown", "absent"};
        json.Key("collection"); json.StartObject(); json.Key("state"); json.String(collectionStates[collection.state_]);
        json.Key("more"); json.Bool(collection.more_); json.Key("gaps"); json.StartArray();
        for(const auto &gap : collection.gaps_)
        {
            json.StartObject(); json.Key("id"); json.String(std::to_string(gap.id_));
            json.Key("after_message"); json.String(std::to_string(gap.afterMessageId_));
            json.Key("stopped_at"); timestamp(gap.stoppedAt_);
            json.Key("resumed_at"); if(gap.resumedAt_) timestamp(*gap.resumedAt_); else json.Null();
            json.Key("uncertain_start"); json.Bool(gap.uncertainStart_);
            json.Key("reason"); json.String(gap.reason_ == CollectionGap::Outage ? "outage" : "planned_absence");
            json.Key("left_at"); if(gap.leftAt_) timestamp(*gap.leftAt_); else json.Null(); json.EndObject();
        }
        json.EndArray(); json.EndObject();
        constexpr const char *outcomes[] = {"pending", "sent", "failed", "unknown", "awaiting_feedback"};
        json.Key("submissions"); json.StartObject(); json.Key("more"); json.Bool(submissions.more_);
        json.Key("changes"); json.StartArray();
        for(const auto &submission : submissions.submissions_)
        {
            json.StartObject(); json.Key("id"); json.String(submission.id_); json.Key("text"); json.String(submission.text_);
            json.Key("state"); json.String(outcomes[submission.state_]); json.Key("sender"); json.String(submission.nickname_);
            json.Key("message"); if(submission.archiveId_) json.String(std::to_string(*submission.archiveId_)); else json.Null();
            json.Key("error"); json.String(submission.error_); json.EndObject();
        }
        json.EndArray(); json.EndObject(); json.EndObject();
        return {buffer.GetString(), buffer.GetSize()};
    }

    std::string WebSocketConnection::conversationData(const std::vector<LogLine> &entries, const std::string &state)
    {
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
        json.StartObject(); json.Key("server"); json.String(server_);
        json.Key("channel"); json.String(std::to_string(channelId_)); json.Key("generation"); json.String(generation_);
        json.Key("entries"); json.StartArray();
        for(const auto &entry : entries)
        {
            json.StartObject(); json.Key("id"); json.String(std::to_string(entry.id_));
            json.Key("timestamp"); json.String(std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(entry.time_.time_since_epoch()).count()));
            json.Key("sender"); json.String(entry.nickname_);
            json.Key("kind"); json.String(entry.logType_ == LogLine::NOTICE ? "notice" : "message");
            json.Key("direction"); json.String(entry.incoming_ ? "incoming" : "outgoing");
            json.Key("text"); json.String(entry.message_); json.EndObject();
        }
        json.EndArray(); json.Key("state"); json.RawValue(state.data(), state.size(), rapidjson::kObjectType);
        json.Key("position"); json.StartObject();
        json.Key("message"); json.String(std::to_string(messageId_));
        json.Key("submission"); json.String(std::to_string(submissionRevision_));
        json.Key("gap"); json.String(std::to_string(gapId_));
        json.Key("send"); json.String(std::to_string(sendRevision_)); json.EndObject(); json.EndObject();
        lastState_ = state;
        return {buffer.GetString(), buffer.GetSize()};
    }

    void WebSocketConnection::pumpConversation()
    {
        if(!dirty_ || !conversationObserver_ || writing_ || !output_.empty() || closing_ || !validSession()) return;
        dirty_ = false;
        try
        {
            const auto entries = user_->archive().readLaterMessages(server_, channel_, messageId_, BatchSize);
            const auto state = conversationState();
            if(entries.empty() && state == lastState_) return;
            if(!entries.empty()) messageId_ = entries.back().id_;
            const auto data = conversationData(entries, state);
            const auto envelope = std::string("{\"type\":\"event\",\"event\":\"conversation.batch\",\"data\":") + data + "}";
            dirty_ = entries.size() == BatchSize || stateMore_;
            if(validSession()) queue(WebSocketFrameOpcode::Text, {envelope.begin(), envelope.end()});
        }
        catch(const std::exception &) { stop(); }
    }
}
