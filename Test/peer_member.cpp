#include "Common.h"
#include "IrcClient.cpp"
#include "User.h"
#include "Session.h"
#include "WebSocketServer.h"

namespace SudaGureum
{
    namespace
    {
        void require(bool value, const char *message) { if(!value) throw std::runtime_error(message); }
        class Silent : public spdlog::sinks::base_sink<std::mutex>
        { void sink_it_(const spdlog::details::log_msg &) override {} void flush_() override {} };
        class NoIrcSocket : public SocketBase
        {
        public:
            void asyncHandshakeAsServer(std::function<void(const std::error_code &)>) override { throw std::logic_error("unused"); }
            void asyncConnect(asio::ip::tcp::resolver::results_type, std::function<void(const std::error_code &, asio::ip::tcp::endpoint)>) override
            { throw std::logic_error("No network allowed"); }
            void asyncReadSome(const asio::mutable_buffer &, std::function<void(const std::error_code &, size_t)>) override {}
            void asyncWrite(const asio::const_buffer &, std::function<void(const std::error_code &, size_t)>) override
            { throw std::logic_error("peer.ensure must emit no IRC line"); }
            void asyncWrite(const asio::mutable_buffer &, std::function<void(const std::error_code &, size_t)>) override
            { throw std::logic_error("peer.ensure must emit no IRC line"); }
            std::error_code close() override { return {}; }
        };
        class HeldSocket : public BufferedWriterSocketBase
        {
        public:
            std::vector<std::vector<uint8_t>> frames;
            std::function<void(const std::error_code &, size_t)> write;
            void asyncHandshakeAsServer(std::function<void(const std::error_code &)>) override { throw std::logic_error("unused"); }
            void asyncConnect(asio::ip::tcp::resolver::results_type, std::function<void(const std::error_code &, asio::ip::tcp::endpoint)>) override
            { throw std::logic_error("No network allowed"); }
            void asyncReadSome(const asio::mutable_buffer &, std::function<void(const std::error_code &, size_t)>) override {}
            void asyncWrite(const asio::const_buffer &, std::function<void(const std::error_code &, size_t)>) override { throw std::logic_error("unused"); }
            void asyncWrite(const asio::mutable_buffer &, std::function<void(const std::error_code &, size_t)>) override { throw std::logic_error("unused"); }
            void asyncWrite(std::vector<uint8_t> data, std::function<void(const std::error_code &, size_t)> done) override
            { require(!write, "Overlapping WSS writes"); frames.push_back(std::move(data)); write = std::move(done); }
            std::error_code close() override { write = {}; return {}; }
            void release() { auto done = std::move(write); require(bool(done), "No held frame"); done({}, 1); }
        };
        rapidjson::Document decode(const std::vector<uint8_t> &frame)
        {
            size_t offset = frame[1] == 126 ? 4 : frame[1] == 127 ? 10 : 2;
            rapidjson::Document value; value.Parse(reinterpret_cast<const char *>(frame.data() + offset), frame.size() - offset); return value;
        }
    }
    spdlog::logger &Log::instance() { static spdlog::logger logger("peer-ensure-test", std::make_shared<Silent>()); return logger; }
    struct IrcClientTestAccess
    {
        static std::shared_ptr<IrcClient> create(IrcClientPool &pool)
        {
            auto client = std::shared_ptr<IrcClient>(new IrcClient(pool, 779));
            client->attempt_ = std::make_shared<IrcClient::Attempt>(client->ioc_, nullptr, "local");
            client->attempt_->socket_ = std::make_shared<NoIrcSocket>(); client->attempt_->registered_ = true;
            client->closed_ = false; client->connected_ = true; client->nickname_ = "Collector";
            client->updateConnection(IrcClient::ConnectionInfo::Connected); return client;
        }
        static void poll(const std::shared_ptr<IrcClient> &client) { client->ioc_.restart(); client->ioc_.poll(); }
        static void mapping(const std::shared_ptr<IrcClient> &client, const char *mapping)
        { client->serverOptions_.insert_or_assign("CASEMAPPING", mapping); ++client->mappingGeneration_; client->refreshPeerAvailability(); }
        static void stopped(const std::shared_ptr<IrcClient> &client, bool value)
        { client->updateConnection(value ? IrcClient::ConnectionInfo::Stopped : IrcClient::ConnectionInfo::Connected); }
        static std::shared_ptr<IrcClient::Roster> member(const std::shared_ptr<IrcClient> &client,
            const std::string &nickname, const std::string &token, uint64_t join, uint64_t availability, bool ready)
        {
            auto &channel = client->channels_["#seed"];
            channel.topicMembership_ = join; channel.rosterState_ = ready ? "ready" : "loading"; channel.participants_.clear();
            IrcClient::Participant person; person.nickname_ = nickname; person.token_ = token;
            channel.participants_[client->nicknameKey(nickname)] = person;
            auto roster = std::make_shared<IrcClient::Roster>();
            roster->state_ = channel.rosterState_; roster->caseMapping_ = client->caseMapping();
            roster->membership_ = 70; roster->mappingGeneration_ = client->mappingGeneration_;
            roster->availabilityGeneration_ = availability; roster->members_ = {person};
            return roster;
        }
        static void workerToken(const std::shared_ptr<IrcClient> &client, const std::string &nickname, const std::string &token)
        { client->channels_["#seed"].participants_[client->nicknameKey(nickname)].token_ = token; }

    };
    struct WebSocketConnectionTestAccess
    {
        static void run()
        {
            IrcClientPool pool;
            UserServerInfo profile; profile.name_ = "server"; profile.displayName_ = "Fixture"; profile.host_ = "127.0.0.1";
            profile.port_ = 1; profile.encoding_ = "UTF-8"; profile.nicknames_ = {"Collector"}; profile.channels_ = {"#seed"};
            UserServerInfoSet profiles; profiles.insert(profile);
            Users::instance().load(pool, {"owner", profiles}); const auto user = Users::instance().user("owner");
            auto irc = IrcClientTestAccess::create(pool);
            {
                std::lock_guard<std::mutex> lock(user->serversLock_);
                user->servers_.modify(user->servers_.begin(), [&](auto &server) { server.ircClient_ = irc; });
                user->onIrcClientCreate(*irc);
            }
            asio::io_context context;
            const auto session = UserSessions::instance().alloc("owner");
            auto socket = std::make_shared<HeldSocket>();
            auto connection = std::shared_ptr<WebSocketConnection>(new WebSocketConnection(asio::make_strand(context), socket, session));
            connection->start({});
            auto drain = [&]
            {
                for(int i = 0; i < 4; ++i) { IrcClientTestAccess::poll(irc); context.restart(); context.poll(); }
            };
            auto release = [&]
            {
                for(int i = 0; socket->write && i < 100; ++i) { socket->release(); drain(); }
                require(!socket->write, "Unbounded WSS frames");
            };
            auto request = [&](const std::string &id, const std::string &op, const std::string &params)
            {
                SudaGureumRequest value; value.valid_ = true; value.id_ = id; value.operation_ = op;
                value.parameters_ = "{\"params\":" + params + "}";
                connection->dispatch(value);
            };
            auto response = [&](const std::string &id)
            {
                for(auto i = socket->frames.rbegin(); i != socket->frames.rend(); ++i)
                { auto frame = decode(*i); if(frame.HasMember("id") && frame["id"].IsString() && frame["id"].GetString() == id) return frame; }
                throw std::runtime_error("Missing correlated peer response");
            };
            auto peerCount = [&]
            { return std::ranges::count_if(user->archive().conversations(), [](const auto &row) { return row.kind_ == ConversationKind::Peer; }); };
            const auto channel = user->servers().begin()->catalog_.channels_.front().id_;
            request("open", "conversation.open", std::format(R"({{"server":"server","conversation":"{}","generation":"view"}})", channel)); drain(); release();
            request("ensure", "peer.ensure", R"({"server":"server","generation":"view","nickname":"TypedPeer"})"); drain(); release();
            auto ensured = response("ensure");
            require(std::string_view(ensured["type"].GetString()) == "result" && ensured["data"].MemberCount() == 4 &&
                !ensured["data"].HasMember("generation") && std::string_view(ensured["data"]["kind"].GetString()) == "peer",
                "Typed ensure response shape changed");
            const std::string peer = ensured["data"]["conversation"].GetString();
            request("again", "peer.ensure", R"({"server":"server","generation":"view","nickname":"typedpeer"})"); drain(); release();
            require(std::string_view(response("again")["data"]["conversation"].GetString()) == peer && peerCount() == 1,
                "Equivalent typed names created duplicate peers");
            request("saved-peer", "conversation.open", std::format(R"({{"server":"server","conversation":"{}","generation":"private"}})", peer)); drain(); release();
            request("peer-query", "peer.ensure", R"({"server":"server","generation":"private","nickname":"SecondPeer"})"); drain(); release();
            require(response("peer-query").HasMember("data") && peerCount() == 2, "Typed Query required selected JOIN or WHOIS");
            for(const auto &[id, params] : std::vector<std::pair<std::string,std::string>>{
                {"self", R"({"server":"server","generation":"private","nickname":"Collector"})"},
                {"service", R"({"server":"server","generation":"private","nickname":"NickServ"})"},
                {"list", R"({"server":"server","generation":"private","nickname":"Peer,Other"})"},
                {"foreign-server", R"({"server":"foreign","generation":"private","nickname":"NoPeer"})"},
                {"stale-view", R"({"server":"server","generation":"old","nickname":"NoPeer"})"}})
            {
                request(id,"peer.ensure",params);drain();release();
                require(response(id).HasMember("error") && peerCount() == 2, "Invalid Query created a peer");
            }
            request("stale-dispatch","peer.ensure",R"({"server":"server","generation":"private","nickname":"NeverCreated"})");
            request("switch","conversation.open",std::format(R"({{"server":"server","conversation":"{}","generation":"next"}})", peer));
            drain();release();
            require(response("stale-dispatch").HasMember("error") && peerCount() == 2, "Old selected view created a queued peer");
            // Hold an unrelated write while a valid result reaches the output queue, then invalidate its worker snapshot.
            connection->queue(WebSocketFrameOpcode::Text, {'{','}'});
            request("held-result","peer.ensure",R"({"server":"server","generation":"next","nickname":"HeldPeer"})");drain();
            IrcClientTestAccess::mapping(irc,"ascii");release();
            require(response("held-result").HasMember("error"), "Queued result navigated after mapping availability changed");
            const auto beforeUnavailable = peerCount();
            request("unavailable","peer.ensure",R"({"server":"server","generation":"next","nickname":"UnavailablePeer"})");
            IrcClientTestAccess::stopped(irc,true);drain();release();
            require(response("unavailable").HasMember("error") && peerCount()==beforeUnavailable,"Worker loss mutated Query storage");
            IrcClientTestAccess::stopped(irc,false);
            std::pair<ConversationRecord,int64_t> receipt;
            ConversationRecord opened;
            const auto address = *PeerAddress::from("RacePeer","ascii");
            std::thread first([&]{opened=user->archive().ensurePeer("server",address);});
            std::thread second([&]{receipt=user->archive().insertPeerMessage("server",address,
                {std::chrono::system_clock::now(),"RacePeer",LogLine::PRIVMSG,"one raced receipt"});});
            first.join();second.join();drain();release();
            require(opened.id_==receipt.first.id_ && user->archive().readRecentMessages("server",opened.id_,10).size()==1,
                "Query and first receipt race duplicated identity or message");
            auto installMember = [&](const std::string &nickname, const std::string &token, uint64_t join,
                uint64_t availability, bool ready)
            {
                auto roster = IrcClientTestAccess::member(irc,nickname,token,join,availability,ready);
                std::lock_guard<std::mutex> lock(user->collectionStateLock_);
                user->memberships_[{"server","#seed"}] = {User::MembershipInfo::Joined,{}};
                auto &topic = user->topics_[{"server","#seed"}];
                topic.attempt_ = irc->peerAvailability().attempt_; topic.membership_ = join; topic.rosterMembership_ = 70;
                topic.joinToken_ = "fixture-join"; user->rosters_[{"server",channel}] = roster;
            };
            installMember("RowPeer","row-1",1,1,true);
            request("member-view","conversation.open",std::format(R"({{"server":"server","conversation":"{}","generation":"roster"}})",channel));drain();release();
            auto memberRequest = [&](const std::string &id,const std::string &token)
            { request(id,"peer.ensure",std::format(R"({{"server":"server","generation":"roster","channel":"{}","membership":"70","member":"{}"}})",channel,token)); };
            memberRequest("member-ok","row-1");drain();release();
            require(response("member-ok").HasMember("data") &&
                std::string_view(response("member-ok")["data"]["target"].GetString())=="RowPeer",
                "Current roster Message did not resolve its actual nickname");
            const auto beforeMemberErrors=peerCount();
            memberRequest("member-old-token","missing");drain();release();
            require(response("member-old-token").HasMember("error") && peerCount()==beforeMemberErrors,"Unknown row token created a peer");
            memberRequest("member-worker-join","row-1");
            IrcClientTestAccess::member(irc,"RowPeer","row-1",2,1,true);drain();release();
            require(response("member-worker-join").HasMember("error"),"Worker accepted an obsolete internal JOIN identity");
            installMember("RowPeer","row-1",2,2,true);
            memberRequest("member-worker-token","row-1");
            IrcClientTestAccess::workerToken(irc,"RowPeer","replacement-token");drain();release();
            require(response("member-worker-token").HasMember("error"),"Worker accepted a replaced member token");
            installMember("ReusedNick","row-2",2,3,true);
            memberRequest("member-reused-old","row-1");drain();release();
            require(response("member-reused-old").HasMember("error"),"Nickname reuse revived an old member token");
            memberRequest("member-new-token","row-2");drain();release();
            require(response("member-new-token").HasMember("data"),"Current replacement member could not open");
            connection->queue(WebSocketFrameOpcode::Text,{'{','}'});
            memberRequest("member-held","row-2");drain();
            installMember("ReusedNick","row-2",2,5,true);release();
            require(response("member-held").HasMember("error"),"Held Message success survived an availability generation change");
            installMember("Provisional","row-loading",2,6,false);
            memberRequest("member-loading","row-loading");drain();release();
            require(response("member-loading").HasMember("error"),"Provisional row created a private conversation");
            {
                std::lock_guard<std::mutex> lock(user->collectionStateLock_);
                user->memberships_[{"server","#seed"}] = {User::MembershipInfo::Archived,{}};
            }
            request("typed-after-leave","peer.ensure",R"({"server":"server","generation":"roster","nickname":"AfterLeave"})");drain();release();
            require(response("typed-after-leave").HasMember("data"),"Typed Query acquired a channel JOIN dependency");
            const auto beforeRevoke=peerCount();
            request("revoked","peer.ensure",R"({"server":"server","generation":"roster","nickname":"RevokedPeer"})");
            UserSessions::instance().remove(session.sessionKey_);drain();
            require(peerCount()==beforeRevoke,"Revoked session created a queued peer");
            connection->stop();drain();
            std::cout << "PASS: name/member ensure, internal JOIN/token/nickname/availability guards, held results, atomic first receipt and revocation\n";
        }
    };
}
int main()
{
    if(std::filesystem::exists("Data/Archive.db")) { std::cerr<<"Use an absent disposable archive\n";return 1; }
    try { SudaGureum::WebSocketConnectionTestAccess::run(); }
    catch(const std::exception &error) { std::cerr<<error.what()<<'\n';return 1; }
}

