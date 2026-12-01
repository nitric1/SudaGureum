#include "Common.h"
#include "Session.h"
#include "WebSocketParser.h"
#include "WebSocketServer.h"
#include "User.h"
#include "WebConversation.h"
#include "WebUnreadRoutes.h"
#include "WebTemplates.h"

namespace
{
    using namespace SudaGureum;
    std::vector<uint8_t> frame(uint8_t opcode, const std::string &payload, bool final = true)
    {
        std::vector<uint8_t> result{uint8_t((final ? 128 : 0) | opcode)};
        if(payload.size() < 126) result.push_back(uint8_t(128 | payload.size()));
        else
        {
            const size_t count = payload.size() <= 65535 ? 2 : 8;
            result.push_back(count == 2 ? 254 : 255);
            for(size_t index = count; index; --index) result.push_back(uint8_t(uint64_t(payload.size()) >> ((index - 1) * 8)));
        }
        result.insert(result.end(), {1, 2, 3, 4});
        for(size_t index = 0; index < payload.size(); ++index) result.push_back(uint8_t(payload[index]) ^ uint8_t(index % 4 + 1));
        return result;
    }
    void check(bool condition, const char *message) { if(!condition) throw std::runtime_error(message); }
}

namespace SudaGureum
{
    struct HeldWebSocket : BufferedWriterSocketBase
    {
        asio::any_io_executor executor;
        std::vector<std::vector<uint8_t>> frames;
        std::function<void(const std::error_code &, size_t)> write, read;
        bool aborted = false;
        explicit HeldWebSocket(asio::any_io_executor value) : executor(value) {}
        void asyncHandshakeAsServer(std::function<void(const std::error_code &)>) override { throw std::logic_error("unused"); }
        void asyncConnect(asio::ip::tcp::resolver::results_type,
            std::function<void(const std::error_code &, asio::ip::tcp::endpoint)>) override { throw std::logic_error("unused"); }
        void asyncReadSome(const asio::mutable_buffer &, std::function<void(const std::error_code &, size_t)> handler) override
        { read = std::move(handler); }
        void asyncWrite(const asio::const_buffer &, std::function<void(const std::error_code &, size_t)>) override { throw std::logic_error("unused"); }
        void asyncWrite(const asio::mutable_buffer &, std::function<void(const std::error_code &, size_t)>) override { throw std::logic_error("unused"); }
        void asyncWrite(std::vector<uint8_t> data, std::function<void(const std::error_code &, size_t)> handler) override
        { check(!write, "Overlapping writes"); frames.push_back(std::move(data)); write = std::move(handler); }
        void release()
        {
            auto handler = std::move(write);
            check(bool(handler), "No held write");
            asio::post(executor, [handler = std::move(handler)] { handler({}, 1); });
        }
        std::error_code close() override
        {
            aborted = true;
            for(auto *pending : {&write, &read})
                if(auto handler = std::move(*pending)) asio::post(executor, [handler = std::move(handler)]
                { handler(asio::error::operation_aborted, 0); });
            return {};
        }
    };

    struct WebSocketConnectionTestAccess
    {
        static void run()
        {
            IrcClientPool pool;
            UserServerInfo profile;
            profile.name_ = "fixture-server"; profile.displayName_ = "Fixture";
            profile.host_ = "127.0.0.1"; profile.port_ = 1; profile.encoding_ = "UTF-8";
            profile.nicknames_ = {"Collector"}; profile.channels_ = {"#dev"};
            UserServerInfoSet profiles; profiles.insert(profile);
            Users::instance().load(pool, {"fixture-owner", profiles});
            auto user = Users::instance().user("fixture-owner");
            const auto channel = user->servers().begin()->catalog_.channels_.front().id_;
            auto insert = [&](const std::string &text)
            { return user->archive().insert(profile.name_, channel, {std::chrono::system_clock::now(), "Peer", LogLine::PRIVMSG, text}); };
            const auto before = insert("before"); check(bool(before), "Initial archive insert failed");
            asio::io_context context;
            auto poll = [&] { context.restart(); return context.poll(); };
            struct Client { std::shared_ptr<WebSocketConnection> connection; std::shared_ptr<HeldWebSocket> socket; UserSession session; };
            auto connect = [&]
            {
                const auto session = UserSessions::instance().alloc("fixture-owner");
                auto strand = asio::make_strand(context);
                auto socket = std::make_shared<HeldWebSocket>(strand);
                auto connection = std::shared_ptr<WebSocketConnection>(new WebSocketConnection(strand, socket, session));
                connection->start({});
                SudaGureumRequest request;
                request.valid_ = true; request.id_ = "open"; request.operation_ = "conversation.open";
                request.parameters_ = std::format(R"({{"params":{{"server":"fixture-server","conversation":"{}","generation":"held"}}}})", channel);
                asio::post(strand, [connection, request] { connection->dispatch(request); }); poll();
                check(socket->frames.size() == 1 && bool(socket->write), "Snapshot was not held");
                return Client{connection, socket, session};
            };
            auto slow = connect();
            auto healthy = connect();
            for(size_t index = 0; index < 135; ++index) insert(std::to_string(index));
            check(poll() <= 2, "Notifications did not coalesce while the socket waited");
            check(slow.connection->messageId_ == *before && slow.socket->frames.size() == 1 && slow.connection->pendingBytes_ == 0,
                "A held socket eagerly read or queued catch-up pages");
            while(healthy.socket->write) { healthy.socket->release(); poll(); }
            check(healthy.connection->messageId_ == *before + 135 && healthy.socket->frames.size() == 4,
                "Healthy socket did not finish independent bounded catch-up");
            // A held snapshot and every later archive page retain their originating generation.
            while(slow.socket->write) { slow.socket->release(); poll(); }
            check(slow.connection->messageId_ == healthy.connection->messageId_ && slow.socket->frames == healthy.socket->frames,
                "Held snapshot handoff skipped, repeated or reordered a batch");
            insert("pending-revocation"); poll();
            check(bool(slow.socket->write), "Expected held live write");
            for(size_t index = 0; index < 135; ++index) insert("queued-" + std::to_string(index));
            poll();
            const auto delivered = slow.socket->frames.size();
            UserSessions::instance().remove(slow.session.sessionKey_); poll();
            check(slow.socket->aborted && slow.connection->stopped_ && slow.socket->frames.size() == delivered,
                "Revocation did not cancel held catch-up");
            while(healthy.socket->write) { healthy.socket->release(); poll(); }
            check(!healthy.socket->aborted && healthy.connection->messageId_ == *before + 271,
                "Revoking a slow session stopped the healthy client");
            user->archive().updateCollection(profile.name_, channel, {true, std::chrono::system_clock::now(), {}, std::chrono::system_clock::now()});
            for(size_t index = 0; index < 135; ++index)
            {
                const auto id = "failed-" + std::to_string(index);
                user->archive().reserveSubmission(profile.name_, channel, id, "attempt");
                user->archive().finishSubmission(profile.name_, channel, id, Submission::Failed, {}, "fixture refusal");
                for(bool active : {false, true})
                    user->archive().updateCollection(profile.name_, channel, {active, std::chrono::system_clock::now(), {}, std::chrono::system_clock::now()});
            }
            poll();
            while(healthy.socket->write) { healthy.socket->release(); poll(); }
            check(healthy.connection->submissionRevision_ >= 135 && healthy.connection->gapId_ >= 135,
                "Bounded durable state catch-up did not complete");
            auto recent = connect();
            const auto &frame = recent.socket->frames.front();
            size_t offset = 2;
            if(frame[1] == 126) offset += 2;
            else if(frame[1] == 127) offset += 8;
            rapidjson::Document result;
            result.Parse(reinterpret_cast<const char *>(frame.data() + offset), frame.size() - offset);
            const auto &data = result["data"];
            check(!data["more"].GetBool() && data["state"]["submissions"]["changes"].Size() == 50 &&
                data["state"]["collection"]["gaps"].Size() == 100, "Fresh open replayed unbounded durable history");
            recent.socket->release(); poll();
            check(recent.socket->frames.size() == 1, "Quiet snapshot produced redundant replay events");
            recent.connection->stop(); poll();
            auto switching = connect();
            const auto oldSubscription = switching.connection->subscription_;
            SudaGureumRequest replacement;
            replacement.valid_ = true; replacement.id_ = "replace"; replacement.operation_ = "conversation.open";
            replacement.parameters_ = std::format(R"({{"params":{{"server":"fixture-server","conversation":"{}","generation":"replacement"}}}})", channel);
            asio::post(switching.connection->strand_, [connection = switching.connection, replacement]
            { connection->dispatch(replacement); }); poll();
            switching.connection->changed(oldSubscription); // A notification queued by the detached interest.
            while(switching.socket->write) { switching.socket->release(); poll(); }
            check(switching.socket->frames.size() == 2 && switching.connection->generation_ == "replacement",
                "A held old delivery escaped its generation or woke a replaced subscription");
            switching.connection->stop(); poll();
            auto shared = connect();
            const auto sharedStart = shared.connection->messageId_;
            SudaGureumRequest account;
            account.valid_ = true; account.id_ = "account"; account.operation_ = "account.open";
            account.parameters_ = R"({"params":{"generation":"account"}})";
            asio::post(shared.connection->strand_, [connection = shared.connection, account] { connection->dispatch(account); }); poll();
            for(size_t index = 0; index < 135; ++index) insert("shared-" + std::to_string(index));
            user->renameServer(profile.name_, "Renamed while recovering"); poll();
            check(shared.socket->frames.size() == 1 && shared.connection->pendingBytes_ < 65536,
                "Shared subscriptions read ahead behind a held write");
            while(shared.socket->write) { shared.socket->release(); poll(); }
            check(shared.connection->messageId_ == sharedStart + 135 && shared.connection->accountRevision_ == 2,
                "Shared subscription starved a catalog change or conversation recovery");
            bool accountBeforeRecovery = false;
            for(size_t index = 0; index < std::min(size_t(4), shared.socket->frames.size()); ++index)
            {
                const auto &frame = shared.socket->frames[index];
                const auto offset = frame[1] == 126 ? 4 : frame[1] == 127 ? 10 : 2;
                rapidjson::Document envelope;
                envelope.Parse(reinterpret_cast<const char *>(frame.data() + offset), frame.size() - offset);
                if(envelope.HasMember("event") && std::string_view(envelope["event"].GetString()) == "account.batch")
                    accountBeforeRecovery = true;
            }
            check(accountBeforeRecovery, "Account publication waited behind the complete conversation recovery");
            // Exercise all three producers with a perpetually changing roster.
            auto installRoster = [&](uint64_t membership, uint64_t revision, uint64_t mapping, const char *state = "ready")
            {
                auto roster = std::make_shared<User::Roster>();
                roster->membership_ = membership; roster->revision_ = revision;
                roster->mappingGeneration_ = mapping; roster->state_ = state;
                for(size_t i = 0; i < 300; ++i) roster->members_.emplace_back("member" + std::to_string(i));
                std::lock_guard<std::mutex> lock(user->collectionStateLock_);
                user->rosters_[{profile.name_, channel}] = std::move(roster);
            };
            auto membersRequest = [&](Client &client, const std::string &id, const std::string &cursor = {})
            {
                SudaGureumRequest request; request.valid_ = true; request.id_ = id;
                request.operation_ = cursor.empty() ? "members.open" : "members.page";
                request.parameters_ = std::format(R"({{"params":{{"server":"fixture-server","channel":"{}","generation":"held"{}}}}})",
                    channel, cursor.empty() ? "" : std::format(R"(,"cursor":"{}")", cursor));
                client.connection->dispatch(request);
            };
            auto decode = [](const std::vector<uint8_t> &frame)
            {
                const size_t offset = frame[1] == 126 ? 4 : frame[1] == 127 ? 10 : 2;
                rapidjson::Document result;
                result.Parse(reinterpret_cast<const char *>(frame.data() + offset), frame.size() - offset);
                return result;
            };
            for(int invalidation = 0; invalidation < 4; ++invalidation)
            {
                installRoster(10, 10, 0);
                auto queued = connect(); // Hold conversation.open before the roster response.
                membersRequest(queued, "queued-members");
                check(queued.connection->pendingBytes_ > 0, "Roster response was not queued");
                if(invalidation == 0) installRoster(11, 11, 0);
                else if(invalidation == 1) installRoster(10, 11, 2); // Mapping changed and returned.
                else if(invalidation == 2) installRoster(10, 11, 0, "unavailable");
                else queued.connection->clearConversation();
                std::string freshCursor;
                if(invalidation < 2)
                {
                    membersRequest(queued, "fresh-members");
                    freshCursor = queued.connection->membersCursor_;
                    check(!freshCursor.empty(), "Replacement did not create a fresh cursor");
                }
                while(queued.socket->write) { queued.socket->release(); poll(); }
                auto reply = decode(queued.socket->frames.at(1));
                check(std::string_view(reply["type"].GetString()) == "error" &&
                    std::string_view(reply["id"].GetString()) == "queued-members", "Retired roster escaped the queue or did not complete its request");
                if(invalidation < 2)
                {
                    check(queued.connection->membersCursor_ == freshCursor, "An old queued page released a newer cursor");
                    membersRequest(queued, "advance-fresh", freshCursor);
                    auto advanced = decode(queued.socket->frames.back());
                    check(std::string_view(advanced["type"].GetString()) == "result", "Replacement page carried an unusable cursor");
                    while(queued.socket->write) { queued.socket->release(); poll(); }
                    const auto nextCursor = queued.connection->membersCursor_;
                    membersRequest(queued, "replayed-token", freshCursor);
                    check(queued.connection->membersCursor_ == nextCursor, "A replayed token released its successor");
                    while(queued.socket->write) { queued.socket->release(); poll(); }
                }
                queued.connection->stop(); poll();
            }
            // Fixed control feedback must complete a live same-view request after
            // attempt loss, even when its result was queued behind a held frame.
            for(int invalidation = 0; invalidation < 4; ++invalidation)
            {
                auto queued = connect();
                auto control = std::make_shared<WebSocketConnection::ControlDelivery>();
                control->scope_ = std::make_shared<IrcClient::ControlScope>();
                control->request_.id_ = "held-control";
                control->server_ = profile.name_; control->generation_ = "held";
                bool attemptCurrent = true;
                control->scope_->valid_ = [&attemptCurrent] { return attemptCurrent; };
                queued.connection->interactiveControl_ = control->scope_;
                queued.connection->result(control->request_, queued.connection->controlResult(*control, "confirmed"), std::nullopt, {}, control);
                attemptCurrent = false;
                if(invalidation == 1) queued.connection->clearConversation();
                else if(invalidation == 2) { UserSessions::instance().remove(queued.session.sessionKey_); poll(); }
                else if(invalidation == 3)
                {
                    queued.connection->close(1000);
                    check(!control->scope_->current_, "WebSocket Close left queued IRC control authorized");
                }
                while(queued.socket->write && !queued.socket->aborted) { queued.socket->release(); poll(); }
                if(!invalidation)
                {
                    auto result = decode(queued.socket->frames.at(1));
                    check(std::string_view(result["id"].GetString()) == "held-control" &&
                        std::string_view(result["data"]["state"].GetString()) == "unconfirmed",
                        "IRC attempt loss stranded a live control request or released false confirmation");
                }
                else check(queued.socket->frames.size() == (invalidation == 3 ? 2 : 1),
                    "Control result escaped view replacement, Close or revocation");
                queued.connection->stop(); poll();
            }
            // A private result held behind an ordinary snapshot must be checked
            // at the actual write, even if its IRC callback was authorized earlier.
            auto queuedPrivate = connect();
            auto delivery = std::make_shared<WebSocketConnection::WhoisDelivery>();
            delivery->request_.valid_ = true; delivery->request_.id_ = "held-private";
            delivery->scope_ = std::make_shared<IrcClient::WhoisScope>();
            delivery->scope_->accepted_ = Whois::Clock::now();
            delivery->subscription_ = queuedPrivate.connection->subscription_;
            delivery->server_ = profile.name_; delivery->channelId_ = channel; delivery->generation_ = "held";
            queuedPrivate.connection->whois_ = delivery;
            queuedPrivate.connection->result(delivery->request_, R"({"whois":{"realname":"private-queued-secret"}})", std::nullopt, delivery);
            check(queuedPrivate.connection->pendingBytes_ > 0, "Private reply was not queued");
            delivery->scope_->current_ = false;
            while(queuedPrivate.socket->write) { queuedPrivate.socket->release(); poll(); }
            auto dropped = decode(queuedPrivate.socket->frames.at(1));
            check(std::string_view(dropped["type"].GetString()) == "error" &&
                std::string_view(dropped["error"]["code"].GetString()) == "whois_stale", "Retired private reply escaped write-time guard");
            for(const auto &frame : queuedPrivate.socket->frames)
                check(std::string(frame.begin(), frame.end()).find("private-queued-secret") == std::string::npos, "Queued private body leaked");
            queuedPrivate.connection->stop(); poll();

            installRoster(20, 20, 0);
            auto expiry = connect();
            while(expiry.socket->write) { expiry.socket->release(); poll(); }
            membersRequest(expiry, "initial-members");
            const auto oldCursor = expiry.connection->membersCursor_;
            check(!oldCursor.empty(), "Large roster did not allocate a cursor");
            while(expiry.socket->write) { expiry.socket->release(); poll(); }
            // The strand has not dispatched its timer. Request validation alone
            // must reject an expired cursor.
            expiry.connection->membersCursorExpires_ = std::chrono::steady_clock::now() - std::chrono::seconds(1);
            membersRequest(expiry, "expired-members", oldCursor);
            auto expired = decode(expiry.socket->frames.back());
            check(std::string_view(expired["error"]["code"].GetString()) == "stale_cursor", "Delayed timer extended a cursor deadline");
            while(expiry.socket->write) { expiry.socket->release(); poll(); }
            expiry.connection->stop(); poll();
            membersRequest(shared, "shared-members");
            while(shared.socket->write) { shared.socket->release(); poll(); }
            const auto rosterStart = shared.socket->frames.size();
            const auto messageStart = shared.connection->messageId_;
            for(uint64_t revision = 21; revision < 33; ++revision)
            {
                installRoster(20, revision, 0);
                shared.connection->membersDirty_ = true;
                insert("busy-roster-" + std::to_string(revision));
                user->renameServer(profile.name_, "Busy " + std::to_string(revision)); poll();
                if(shared.socket->write) { shared.socket->release(); poll(); }
            }
            check(shared.connection->messageId_ > messageStart && shared.connection->accountRevision_ > 2,
                "Busy roster starved account or conversation traffic");
            bool rosterDelivered = false;
            for(size_t i = rosterStart; i < shared.socket->frames.size(); ++i)
            {
                auto frame = decode(shared.socket->frames[i]);
                if(frame.HasMember("event") && std::string_view(frame["event"].GetString()) == "members.changed") rosterDelivered = true;
            }
            check(rosterDelivered, "Fair scheduling starved roster notifications");
            while(shared.socket->write) { shared.socket->release(); poll(); }
            shared.connection->clearMembers();
            // A second loaded account has a separate catalog and no access to
            // the first account's roster, even for the same server/channel names.
            Users::instance().load(pool, {"second-owner", profiles});
            auto secondUser = Users::instance().user("second-owner");
            auto secondSession = UserSessions::instance().alloc("second-owner");
            auto secondStrand = asio::make_strand(context);
            auto secondSocket = std::make_shared<HeldWebSocket>(secondStrand);
            auto secondConnection = std::shared_ptr<WebSocketConnection>(new WebSocketConnection(secondStrand, secondSocket, secondSession));
            secondConnection->start({});
            auto foreign = replacement;
            foreign.id_ = "foreign";
            secondConnection->dispatch(foreign);
            auto denied = decode(secondSocket->frames.back());
            check(std::string_view(denied["error"]["code"].GetString()) == "conversation_not_found", "Second account selected a foreign catalog ID");
            while(secondSocket->write) { secondSocket->release(); poll(); }
            const auto ownChannel = secondUser->servers().begin()->catalog_.channels_.front().id_;
            foreign.parameters_ = std::format(R"({{"params":{{"server":"fixture-server","conversation":"{}","generation":"second"}}}})", ownChannel);
            secondConnection->dispatch(foreign);
            while(secondSocket->write) { secondSocket->release(); poll(); }
            foreign.id_ = "second-members"; foreign.operation_ = "members.open";
            foreign.parameters_ = std::format(R"({{"params":{{"server":"fixture-server","channel":"{}","generation":"second"}}}})", ownChannel);
            secondConnection->dispatch(foreign);
            auto isolated = decode(secondSocket->frames.back());
            check(isolated["data"]["count"].IsNull() && isolated["data"]["members"].Empty(), "Second account inherited a foreign roster");
            secondConnection->stop(); poll();
            std::cout << "PASS: queued roster scope/state revalidation, correlated errors, deadline validation and fair three-way publication\n";
            const auto idleFrames = shared.socket->frames.size();
            const auto unread = user->archive().unreadState(50);
            const auto repeated = user->archive().unreadState(50);
            check(unread.unread_.revision_ == unread.mentions_.revision_ && unread.unread_.revision_ == repeated.unread_.revision_,
                "Account snapshot reads mutated revision or mixed unread/mention versions");
            user->archive().publish(profile.name_, channel); poll();
            check(shared.socket->frames.size() == idleFrames && !shared.socket->write,
                "Unchanged account state emitted an idle event");
            const auto acknowledged = user->archive().acknowledgeRead(profile.name_, channel, shared.connection->messageId_);
            check(acknowledged && acknowledged->revision_ > unread.unread_.revision_, "Read progress did not advance the mutation revision");
            poll();
            while(shared.socket->write) { shared.socket->release(); poll(); }
            const auto readFrames = shared.socket->frames.size();
            const auto repeatedRead = user->archive().acknowledgeRead(profile.name_, channel, *before);
            check(repeatedRead && repeatedRead->revision_ == acknowledged->revision_, "An older read mutated progress");
            poll();
            check(shared.socket->frames.size() == readFrames && !shared.socket->write, "An already-read acknowledgement published idle state");
            user->renameServer(profile.name_, "Pending account revocation"); poll();
            check(bool(shared.socket->write), "Expected held account state write");
            const auto privateFrames = shared.socket->frames.size();
            UserSessions::instance().remove(shared.session.sessionKey_); poll();
            check(shared.socket->aborted && !shared.connection->accountObserver_ && !shared.connection->conversationObserver_ &&
                shared.socket->frames.size() == privateFrames, "Revocation did not detach both shared subscriptions");
            auto bounded = connect();
            bounded.connection->queue(WebSocketFrameOpcode::Text, std::vector<uint8_t>(WebSocketConnection::MaxPendingBytes / 2 + 1, 'x'));
            bounded.connection->queue(WebSocketFrameOpcode::Text, std::vector<uint8_t>(WebSocketConnection::MaxPendingBytes / 2 + 1, 'x'));
            poll();
            check(bounded.socket->aborted && bounded.connection->pendingBytes_ == 0,
                "A slow socket exceeded its pending-output budget");
            // Exercise the definitive shared identity without enabling peer IRC product entrypoints.
            int64_t peer = 0;
            {
                SQLite::Database fixture("Data/Archive.db", SQLite::OPEN_READWRITE);
                fixture.exec("PRAGMA foreign_keys=ON");
                SQLite::Transaction transaction(fixture, SQLite::TransactionBehavior::IMMEDIATE);
                SQLite::Statement insert(fixture, "INSERT INTO Conversation(userId,serverName,kind,target,caseMapping,foldedNickname)"
                    " VALUES(?,?,'peer','Peer<&>','rfc1459','peer<&>')");
                insert.bind(1, user->userId()); insert.bind(2, profile.name_); insert.exec();
                peer = fixture.getLastInsertRowid();
                transaction.commit();
            }
            const auto peerMessage = user->archive().insert(profile.name_, peer,
                {std::chrono::system_clock::now(), "Peer", LogLine::PRIVMSG, "private archive fixture"});
            check(bool(peerMessage), "Peer fixture insert failed");
            check(user->conversation(peer)->kind_ == ConversationKind::Peer &&
                !secondUser->conversation(peer) && !user->conversation(profile.name_, peer, ConversationKind::Channel),
                "Owned selector or channel kind boundary failed");
            HttpRequest::Queries selection{{"conversation", std::to_string(peer)}};
            const auto selectedPeer = resolveConversation(*user, selection);
            check(std::holds_alternative<Conversation>(selectedPeer) &&
                std::get<Conversation>(selectedPeer).record_.id_ == peer, "Saved peer lookup required membership");
            HttpResponse response;
            check(!resolveJsonChannel(*user, {{"channel", std::to_string(peer)}}, response), "Peer reached a channel-only route");
            check(!resolveJsonConversation(*user, {}, response), "A shared JSON operation guessed the default conversation");
            auto privateClient = connect();
            while(privateClient.socket->write) { privateClient.socket->release(); poll(); }
            auto openPeer = replacement;
            openPeer.id_ = "open-peer";
            openPeer.parameters_ = std::format(R"({{"params":{{"server":"fixture-server","conversation":"{}","generation":"private"}}}})", peer);
            privateClient.connection->dispatch(openPeer);
            const auto peerFrame = decode(privateClient.socket->frames.back());
            const auto &peerData = peerFrame["data"];
            check(std::string_view(peerData["kind"].GetString()) == "peer" &&
                std::string_view(peerData["conversation"].GetString()) == std::to_string(peer) &&
                std::string_view(peerData["position"]["gap"].GetString()) == "0" &&
                !peerData["state"].HasMember("topic") && !peerData["state"].HasMember("membership") &&
                !peerData["state"].HasMember("collection") && peerData["state"].HasMember("send") &&
                peerData["state"].HasMember("submissions"), "Peer shared batch leaked channel state");
            while(privateClient.socket->write) { privateClient.socket->release(); poll(); }
            SudaGureumRequest catalog;
            catalog.valid_ = true; catalog.id_ = "typed-catalog"; catalog.operation_ = "catalog.list";
            privateClient.connection->dispatch(catalog);
            const auto catalogFrame = decode(privateClient.socket->frames.back());
            const auto &conversations = catalogFrame["data"]["servers"][0]["conversations"];
            bool foundPeer = false;
            for(const auto &record : conversations.GetArray())
                if(std::string_view(record["id"].GetString()) == std::to_string(peer))
                    foundPeer = std::string_view(record["kind"].GetString()) == "peer" &&
                        !record.HasMember("desired_membership");
            check(foundPeer && !catalogFrame["data"]["servers"][0].HasMember("channels"), "Typed catalog shape drifted");
            while(privateClient.socket->write) { privateClient.socket->release(); poll(); }
            SudaGureumRequest read;
            read.valid_ = true; read.id_ = "read-peer"; read.operation_ = "conversation.read";
            read.parameters_ = std::format(R"({{"params":{{"server":"fixture-server","conversation":"{}","displayed":"{}"}}}})", peer, *peerMessage);
            privateClient.connection->dispatch(read);
            const auto readFrame = decode(privateClient.socket->frames.back());
            check(std::string_view(readFrame["data"]["conversation"].GetString()) == std::to_string(peer) &&
                std::string_view(readFrame["data"]["unread"].GetString()) == "0", "Shared peer read was not acknowledged");
            privateClient.connection->stop(); poll();
            std::cout << "PASS: owned typed catalog, saved peer read, peer-safe batches and channel kind rejection\n";
            healthy.connection->stop(); poll();
            std::cout << "PASS: deterministic held snapshot, coalesced notifications, bounded catch-up, healthy peer and queued revocation\n";
        }
    };
}

int main(int argc, char **argv)
{
    try
    {
        using namespace SudaGureum;
        const std::string request = R"({"type":"request","id":"one","op":"catalog.list"})";
        size_t messages = 0, pings = 0, closes = 0;
        auto application = [&](const SudaGureumRequest &value)
        {
            check(value.valid_ && value.id_ == "one" && value.operation_ == "catalog.list", "Invalid parsed request");
            ++messages;
        };
        auto control = [&](const WebSocketRequest &value)
        {
            if(value.command_ == WebSocketRequest::Command::Ping) ++pings;
            else ++closes;
        };
        WebSocketParser parser;
        auto first = frame(1, request.substr(0, 11), false);
        auto ping = frame(9, "");
        auto second = frame(0, request.substr(11));
        first.insert(first.end(), ping.begin(), ping.end());
        first.insert(first.end(), second.begin(), second.end());
        for(const auto byte : first) check(parser.parse({byte}, control, application), "Fragment/control parsing failed");
        check(messages == 1 && pings == 1, "Interleaved control changed application delivery");
        check(parser.parse(frame(10, "pong"), control, application), "Pong rejected");
        check(parser.parse(frame(8, std::string("\x03\xe8", 2)), control, application) && closes == 1, "Normal close rejected");
        std::string padded = request;
        padded.resize(WebSocketParser::MaxMessageBytes, ' ');
        WebSocketParser boundary;
        check(boundary.parse(frame(1, padded), control, application) && messages == 2, "Exact input limit rejected");
        padded.push_back(' ');
        WebSocketParser larger;
        check(!larger.parse(frame(1, padded), control, application) && larger.errorCode() == 1009 && messages == 2,
            "Input bound did not stop parsing");
        WebSocketParser fragments;
        check(fragments.parse(frame(1, std::string(40000, ' '), false), control, application), "First bounded fragment failed");
        check(!fragments.parse(frame(0, std::string(30000, ' ')), control, application) && fragments.errorCode() == 1009,
            "Fragmented input bound failed");
        WebSocketParser invalid;
        check(invalid.parse(frame(1, "{}"), control, [&](const auto &value) { check(!value.valid_, "Invalid request accepted"); }),
            "Envelope failure closed supported text transport");
        const std::string open = R"({"type":"request","id":"open","op":"conversation.open","params":{"server":"a","conversation":"1","generation":"v"}})";
        check(invalid.parse(frame(1, open), control, [&](const auto &value)
            { check(value.valid_ && value.parameters_ == open, "Operation parameters were lost"); }), "Parameterized request rejected");
        const std::string resume = R"({"type":"request","id":"open","op":"conversation.open","params":{"server":"a","conversation":"1","generation":"v","position":{"server":"a","conversation":"1","message":"9","submission":"2","gap":"0","send":"1","epoch":"process-a"}}})";
        check(invalid.parse(frame(1, resume), control, [&](const auto &value)
            { check(value.valid_ && value.parameters_ == resume, "Nested position was not preserved"); }), "Resume JSON transport rejected");

        auto now = std::chrono::steady_clock::time_point{};
        UserSessions sessions([&] { return now; });
        sessions.setLifetime(std::chrono::seconds(10));
        const auto firstSession = sessions.alloc("owner");
        unsigned revoked = 0;
        const auto observer = sessions.observeRevocation(firstSession.sessionKey_, [&] { ++revoked; });
        const auto detached = sessions.observeRevocation(firstSession.sessionKey_, [&] { throw std::runtime_error("Detached observer fired"); });
        sessions.detach(firstSession.sessionKey_, detached);
        check(observer != 0, "Live session registration failed");
        now += std::chrono::seconds(10);
        check(!sessions.get(firstSession.sessionKey_) && revoked == 1, "Lookup did not revoke connected session");
        sessions.expire(); sessions.remove(firstSession.sessionKey_);
        check(revoked == 1 && !sessions.observeRevocation(firstSession.sessionKey_, [] {}), "Revocation registration/race failed");
        const auto other = sessions.alloc("owner");
        sessions.observeRevocation(other.sessionKey_, [&] { ++revoked; });
        now += std::chrono::seconds(10);
        sessions.expire();
        check(revoked == 2, "Idle timer did not revoke session");
        std::cout << "PASS: incremental fragmented text/control frames, input limits, typed envelope failure and session observers\n";
        if(argc == 2)
        {
            std::filesystem::current_path(argv[1]);
            WebSocketConnectionTestAccess::run();
        }
    }
    catch(const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
