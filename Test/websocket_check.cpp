#include "Common.h"
#include "Session.h"
#include "WebSocketParser.h"
#include "WebSocketServer.h"
#include "User.h"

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
            { return user->archive().insert(profile.name_, "#dev", {std::chrono::system_clock::now(), "Peer", LogLine::PRIVMSG, text}); };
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
                request.parameters_ = std::format(R"({{"params":{{"server":"fixture-server","channel":"{}","generation":"held"}}}})", channel);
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
            user->archive().updateCollection(profile.name_, "#dev", {true, std::chrono::system_clock::now(), {}, std::chrono::system_clock::now()});
            for(size_t index = 0; index < 135; ++index)
            {
                const auto id = "failed-" + std::to_string(index);
                user->archive().reserveSubmission(profile.name_, "#dev", id, "attempt");
                user->archive().finishSubmission(profile.name_, "#dev", id, Submission::Failed, {}, "fixture refusal");
                for(bool active : {false, true})
                    user->archive().updateCollection(profile.name_, "#dev", {active, std::chrono::system_clock::now(), {}, std::chrono::system_clock::now()});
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
            replacement.parameters_ = std::format(R"({{"params":{{"server":"fixture-server","channel":"{}","generation":"replacement"}}}})", channel);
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
            const auto idleFrames = shared.socket->frames.size();
            const auto unread = user->archive().unreadState(50);
            const auto repeated = user->archive().unreadState(50);
            check(unread.unread_.revision_ == unread.mentions_.revision_ && unread.unread_.revision_ == repeated.unread_.revision_,
                "Account snapshot reads mutated revision or mixed unread/mention versions");
            user->archive().publish(profile.name_, "#dev"); poll();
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
        const std::string open = R"({"type":"request","id":"open","op":"conversation.open","params":{"server":"a","channel":"1","generation":"v"}})";
        check(invalid.parse(frame(1, open), control, [&](const auto &value)
            { check(value.valid_ && value.parameters_ == open, "Operation parameters were lost"); }), "Parameterized request rejected");
        const std::string resume = R"({"type":"request","id":"open","op":"conversation.open","params":{"server":"a","channel":"1","generation":"v","position":{"server":"a","channel":"1","message":"9","submission":"2","gap":"0","send":"1","epoch":"process-a"}}})";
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
