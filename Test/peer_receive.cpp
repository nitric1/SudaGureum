#include "Common.h"
#include "IrcClient.cpp"
#include "DB.h"
#include "User.h"

namespace SudaGureum
{
    namespace
    {
        std::string captured;
        class Capture : public spdlog::sinks::base_sink<std::mutex>
        {
            void sink_it_(const spdlog::details::log_msg &message) override
            { captured.append(message.payload.data(), message.payload.size()); }
            void flush_() override {}
        };
        void require(bool value, const char *message)
        { if(!value) throw std::runtime_error(message); }
    }

    spdlog::logger &Log::instance()
    {
        static spdlog::logger logger("peer-receive-test", std::make_shared<Capture>());
        return logger;
    }

    struct IrcClientTestAccess
    {
        static std::shared_ptr<IrcClient> create(IrcClientPool &pool)
        {
            auto client = std::shared_ptr<IrcClient>(new IrcClient(pool, 777));
            client->attempt_ = std::make_shared<IrcClient::Attempt>(client->ioc_, nullptr, "localhost");
            client->attempt_->registered_ = true; client->attempt_->welcomeServer_ = "local";
            client->closed_ = false; client->connected_ = true; client->nickname_ = "Collector";
            return client;
        }
        static void deliver(const std::shared_ptr<IrcClient> &client, const std::string &prefix,
            const std::string &target, const std::string &body, const std::string &command = "PRIVMSG")
        { client->procMessage(IrcMessage(prefix, command, {target, body})); }
        static void mapping(const std::shared_ptr<IrcClient> &client, const std::string &mapping)
        { client->serverOptions_.insert_or_assign("CASEMAPPING", mapping); }
    };

    struct WebSocketConnectionTestAccess
    {
        static void bind(const std::shared_ptr<User> &user, const std::shared_ptr<IrcClient> &client)
        {
            {
                std::lock_guard<std::mutex> lock(user->serversLock_);
                const auto server = user->servers_.begin();
                user->servers_.modify(server, [&](auto &value) { value.ircClient_ = client; });
            }
            user->onIrcClientCreate(*client);
        }
        static void stale(const std::shared_ptr<User> &user, IrcClient::PersonalMessageArgs args)
        { args.attempt_ = "retired"; user->onIrcClientPersonalMessage(args); }
    };

    void verifyPeerReceipt()
    {
        IrcClientPool pool;
        UserServerInfo profile;
        profile.name_ = "fixture-server"; profile.displayName_ = "Fixture";
        profile.host_ = "127.0.0.1"; profile.port_ = 1; profile.encoding_ = "UTF-8";
        profile.nicknames_ = {"Collector"}; profile.channels_ = {"#seed"};
        UserServerInfoSet profiles; profiles.insert(profile);
        auto user = std::make_shared<User>("owner", pool, profiles);
        auto client = IrcClientTestAccess::create(pool);
        WebSocketConnectionTestAccess::bind(user, client);
        IrcClient::PersonalMessageArgs last;
        client->onPersonalMessage += [&](const auto &args) { last = args; };
        size_t notifications = 0;
        const auto observer = user->archive().observe({}, 0, [&] { ++notifications; });
        auto peers = [&]
        {
            auto rows = user->archive().conversations();
            std::erase_if(rows, [](const auto &row) { return row.kind_ != ConversationKind::Peer; });
            return rows;
        };
        auto named = [&](const std::string &name, const std::string &mapping)
        {
            const auto rows = peers();
            const auto found = std::ranges::find_if(rows, [&](const auto &row)
            { return row.target_ == name && row.caseMapping_ == mapping; });
            require(found != rows.end(), "Expected peer is missing");
            return *found;
        };
        auto send = [&](const std::string &from, const std::string &text)
        { IrcClientTestAccess::deliver(client, from, "Collector", text); };
        send("Peer[!u@host", "private-first-marker");
        const auto first = named("Peer[", "rfc1459");
        require(first.foldedNickname_ == "peer{" && notifications == 1, "First receipt identity/notification failed");
        send("Peer{!u@host", "private-equivalent-marker");
        require(peers().size() == 1 && user->archive().readRecentMessages(profile.name_, first.id_, 10).size() == 2,
            "Equivalent nicknames created duplicate peers");
        send("ShortNick", "private-short-prefix-marker");
        const auto shortPeer = named("ShortNick", "rfc1459");
        require(shortPeer.id_ != first.id_, "Valid short nickname prefix was dropped");
        const auto beforeExcluded = peers().size();
        send("local", "private-server-marker");
        send("server.example", "private-server-host-marker");
        send("NickServ!service@host", "private-service-marker");
        IrcClientTestAccess::deliver(client, "Peer!u@host", "Collector", "private-notice-marker", "NOTICE");
        IrcClientTestAccess::deliver(client, "Peer!u@host", "Collector,Other", "private-list-marker");
        send("Peer!u@host", "\x01" "VERSION\x01");
        require(peers().size() == beforeExcluded, "Service/server/list/NOTICE/CTCP became a peer");
        IrcClientTestAccess::deliver(client, "Collector", "OwnPeer", "private-own-echo-marker");
        const auto own = named("OwnPeer", "rfc1459");
        const auto ownRows = user->archive().readRecentMessages(profile.name_, own.id_, 10);
        require(ownRows.size() == 1 && !ownRows[0].incoming_, "Own echo direction was lost");
        IrcClientTestAccess::mapping(client, "strict-rfc1459");
        send("Strict^!u@host", "private-strict-alias-one");
        IrcClientTestAccess::mapping(client, "rfc1459-strict");
        send("Strict^!u@host", "private-strict-alias-two");
        const auto strict = named("Strict^", "rfc1459-strict");
        require(user->archive().readRecentMessages(profile.name_, strict.id_, 10).size() == 2,
            "Strict aliases created separate identity buckets");
        IrcClientTestAccess::mapping(client, "unsupported-map");
        send("Exact!u@host", "private-exact-upper");
        send("exact!u@host", "private-exact-lower");
        require(named("Exact", "exact").id_ != named("exact", "exact").id_, "Unsupported mapping folded case");
        require(!PeerAddress::from("Peer", "").has_value(), "Offline null mapping invented authority");
        require(user->archive().readRecentMessages(profile.name_, first.id_, 10).size() == 2,
            "Mapping change damaged older saved history");
        auto other = std::make_shared<User>("other-owner", pool, profiles);
        require(!other->conversation(first.id_), "Another account resolved a private conversation");
        const auto otherAddress = *PeerAddress::from("Peer[", "rfc1459");
        const auto otherReceipt = other->archive().insertPeerMessage(profile.name_, otherAddress,
            {std::chrono::system_clock::now(), "Peer[", LogLine::PRIVMSG, "private-other-account"});
        require(otherReceipt.first.id_ != first.id_, "Same nickname merged installation accounts");
        auto additional = profile; additional.name_ = "second-server";
        ArchiveDB::instance().addServer(user->userId(), additional);
        const auto secondServer = user->archive().insertPeerMessage(additional.name_, otherAddress,
            {std::chrono::system_clock::now(), "Peer[", LogLine::PRIVMSG, "private-other-server"});
        require(secondServer.first.id_ != first.id_, "Same nickname merged IRC servers");
        const auto snapshot = user->archive().unreadState(50);
        const auto firstUnread = std::ranges::find(snapshot.unread_.conversations_, first.id_, &ConversationUnread::conversationId_);
        const auto ownUnread = std::ranges::find(snapshot.unread_.conversations_, own.id_, &ConversationUnread::conversationId_);
        require(firstUnread->count_ == 2 && ownUnread->count_ == 0 && snapshot.mentions_.mentions_.empty(),
            "Private unread direction or mention isolation failed");
        const auto rows = user->archive().readRecentMessages(profile.name_, first.id_, 10);
        require(user->archive().acknowledgeRead(profile.name_, first.id_, rows.back().id_)->conversations_[0].count_ == 0,
            "Saved peer read did not advance");
        require(!user->archive().acknowledgeRead(profile.name_, first.id_, otherReceipt.second),
            "Another conversation's displayed ID advanced a private read");
        const auto beforeStale = peers().size(), beforeStaleNotifications = notifications;
        WebSocketConnectionTestAccess::stale(user, last);
        require(peers().size() == beforeStale && notifications == beforeStaleNotifications,
            "Retired IRC receipt mutated storage");
        {
            SQLite::Database fixture("Data/Archive.db", SQLite::OPEN_READWRITE);
            fixture.exec("PRAGMA foreign_keys=ON");
            fixture.exec("CREATE TRIGGER FailPrivate BEFORE INSERT ON Log WHEN NEW.message='private-fault-marker'"
                " BEGIN SELECT RAISE(ABORT,'private-fault-marker'); END");
            const auto before = peers().size(), wakes = notifications;
            send("FailedPeer!u@host", "private-fault-marker");
            require(peers().size() == before && notifications == wakes, "Failed first receipt left a peer or success wake-up");
            fixture.exec("DROP TRIGGER FailPrivate");
            SQLite::Statement channelState(fixture, "SELECT count(*) FROM ChannelMembership WHERE conversationId=?");
            channelState.bind(1, first.id_); channelState.executeStep();
            require(channelState.getColumn(0).getInt64() == 0, "Peer acquired channel membership");
            require(fixture.execAndGet("PRAGMA integrity_check").getString() == "ok", "Fixture integrity check failed");
        }
        require(captured.find("private-first-marker") == std::string::npos &&
            captured.find("private-own-echo-marker") == std::string::npos &&
            captured.find("private-short-prefix-marker") == std::string::npos &&
            captured.find("private-fault-marker") == std::string::npos &&
            captured.find("Peer[") == std::string::npos, "Private target/body entered ordinary logs");
        user->archive().detach(observer);
        std::cout << "PASS: first DM atomicity, worker ownership, saved reads, mapping/account/server isolation, short prefixes and private logs\n";
    }
}

int main()
{
    if(std::filesystem::exists("Data/Archive.db"))
    { std::cerr << "Run with an absent disposable Data/Archive.db\n"; return 1; }
    try { SudaGureum::verifyPeerReceipt(); }
    catch(const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}

