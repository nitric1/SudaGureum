#include "Common.h"
#include "IrcClient.cpp"
#include "DB.h"
#include "User.h"

namespace SudaGureum
{
    namespace
    {
        void require(bool value, const char *message) { if(!value) throw std::runtime_error(message); }
        std::string captured;
        class Capture : public spdlog::sinks::base_sink<std::mutex>
        {
            void sink_it_(const spdlog::details::log_msg &message) override { captured.append(message.payload.data(), message.payload.size()); }
            void flush_() override {}
        };
        class ReplySocket : public SocketBase
        {
        public:
            std::string current;
            std::vector<std::string> writes;
            std::function<void(const std::error_code &, size_t)> callback;
            void asyncHandshakeAsServer(std::function<void(const std::error_code &)>) override { throw std::logic_error("unused"); }
            void asyncConnect(asio::ip::tcp::resolver::results_type, std::function<void(const std::error_code &, asio::ip::tcp::endpoint)>) override
            { throw std::logic_error("No network permitted"); }
            void asyncReadSome(const asio::mutable_buffer &, std::function<void(const std::error_code &, size_t)>) override {}
            void asyncWrite(const asio::const_buffer &buffer, std::function<void(const std::error_code &, size_t)> done) override
            {
                require(!callback, "Overlapping reply writes");
                current.assign(static_cast<const char *>(buffer.data()), buffer.size()); writes.push_back(current); callback = std::move(done);
            }
            void asyncWrite(const asio::mutable_buffer &buffer, std::function<void(const std::error_code &, size_t)> done) override
            { asyncWrite(asio::const_buffer(buffer), std::move(done)); }
            std::error_code close() override { return {}; }
            void complete()
            {
                const auto size = current.size(); auto done = std::move(callback);
                require(bool(done), "No reply write pending"); done({}, size);
            }
        };
    }
    spdlog::logger &Log::instance()
    {
        static spdlog::logger logger("peer-reply-test", std::make_shared<Capture>()); return logger;
    }
    struct WebSocketConnectionTestAccess
    {
        static void bind(const std::shared_ptr<User> &user, const std::shared_ptr<IrcClient> &client)
        {
            std::lock_guard<std::mutex> lock(user->serversLock_);
            user->servers_.modify(user->servers_.begin(), [&](auto &server) { server.ircClient_ = client; });
            user->onIrcClientCreate(*client);
        }
    };
    struct IrcClientTestAccess
    {
        static void run()
        {
            IrcClientPool pool;
            UserServerInfo profile;
            profile.name_ = "server"; profile.displayName_ = "Fixture"; profile.host_ = "127.0.0.1";
            profile.port_ = 1; profile.encoding_ = "UTF-8"; profile.nicknames_ = {"Collector"}; profile.channels_ = {"#seed"};
            UserServerInfoSet profiles; profiles.insert(profile);
            auto user = std::make_shared<User>("owner", pool, profiles);
            auto client = std::shared_ptr<IrcClient>(new IrcClient(pool, 778));
            auto socket = std::make_shared<ReplySocket>();
            client->attempt_ = std::make_shared<IrcClient::Attempt>(client->ioc_, nullptr, "local");
            client->attempt_->socket_ = socket; client->attempt_->registered_ = true; client->attempt_->labelsEnabled_ = true;
            client->attempt_->welcomeServer_ = "local"; client->closed_ = false; client->connected_ = true; client->nickname_ = "Collector";
            WebSocketConnectionTestAccess::bind(user, client);
            client->updateConnection(IrcClient::ConnectionInfo::Connected);
            auto poll = [&] { client->ioc_.restart(); client->ioc_.poll(); };
            auto wire = [&](const std::string &line)
            { require(IrcParser().parse(line, [&](const auto &message) { client->procMessage(message); }), "Bad reply fixture wire"); };
            for(bool nickServ : {false, true})
            {
                client->attempt_->serverPassword_ = nickServ ? "" : "cat";
                client->attempt_->nickServ_.password = nickServ ? "cat" : "";
                for(const auto *line : {":Bob!cathy@host PRIVMSG Collector :hello\r\n",
                                       ":Bob!u@cat.host PRIVMSG Collector :hello\r\n",
                                       "@cat-key=safe :Bob!u@host PRIVMSG Collector :hello\r\n",
                                       "@meta=cat :Bob!u@host PRIVMSG Collector :hello\r\n"}) wire(line);
                const auto bob = user->archive().peerConversation("server", *PeerAddress::from("Bob", "rfc1459"));
                require(bool(bob), "Private metadata suppressed first peer persistence");
                const auto rows = user->archive().readRecentMessages("server", bob->id_, 100);
                require(rows.size() == (nickServ ? 8 : 4) && std::ranges::all_of(rows, [](const auto &row)
                    { return row.nickname_ == "Bob" && row.message_ == "hello"; }), "Private metadata leaked or changed stored sender/body");
                wire(":Bob!u@host PRIVMSG Collector :reflected cat\r\n");
                wire(":cat!u@host PRIVMSG Collector :hello\r\n");
                require(user->archive().readRecentMessages("server", bob->id_, 100).size() == rows.size() &&
                    !user->archive().peerConversation("server", *PeerAddress::from("cat", "rfc1459")),
                    "Actual credential-bearing archive fields were persisted");
            }
            client->attempt_->serverPassword_.clear(); client->attempt_->nickServ_.password.clear();
            require(captured.find("cathy") == std::string::npos && captured.find("cat.host") == std::string::npos &&
                captured.find("cat-key") == std::string::npos && captured.find("reflected cat") == std::string::npos,
                "Credential-bearing private raw metadata/body entered logs");
            wire(":Peer!u@h PRIVMSG Collector :incoming peer marker\r\n");
            const auto address = *PeerAddress::from("Peer", "rfc1459");
            const auto peer = *user->archive().peerConversation("server", address);
            const auto server = *user->servers().begin();
            require(user->sendAvailable("server", peer.id_) && client->channels_.empty(), "Peer reply required channel JOIN");
            auto send = [&](char seed, const std::string &text, std::function<bool()> authorization = std::function<bool()>{})
            {
                const auto id = std::string(32, seed);
                const auto reserved = user->submit(server, peer, id, text, std::move(authorization));
                require(reserved.created_ && !reserved.conflict_, "Reply reservation failed"); poll(); return id;
            };
            auto label = [&]
            {
                require(socket->current.starts_with("@label="), "Missing exact reply label");
                return socket->current.substr(7, socket->current.find(' ') - 7);
            };
            auto finish = [&]
            {
                if(socket->callback) socket->complete();
                if(client->awaitingResponse_)
                {
                    const auto barrier = client->awaitingResponse_->barrier_;
                    wire(":local PONG local :" + barrier + "\r\n");
                }
                poll();
            };
            auto countWrites = [&]
            { return std::ranges::count_if(socket->writes, [](const auto &line) { return line.find("PRIVMSG Peer :") != std::string::npos; }); };
            // A runtime reservation with the same text as startup traffic owns its
            // exact label, including replay and BATCH after the initial window.
            client->attempt_->startupCommands_ = StartupCommands("PRIVMSG Peer :same private payload");
            client->attempt_->startupWritten_ = 1;
            client->attempt_->whois_.startup(IrcMessage("PRIVMSG", {"Peer", "same private payload"}));
            auto first = send('1', "same private payload");
            client->attempt_->startupEchoes_.emplace_back("PRIVMSG", std::vector<std::string>{"Peer", "same private payload"});
            const auto firstLabel = label();
            socket->complete(); // Written outcome and PING are now pending.
            wire("@label=" + firstLabel + " :Collector PRIVMSG Peer :same private payload\r\n");
            const auto firstResult = *user->submission("server", peer.id_, first);
            require(firstResult.state_ == Submission::Sent && firstResult.archiveId_, "Exact peer echo did not settle");
            const auto rows = user->archive().readRecentMessages("server", peer.id_, 100).size();
            wire("@label=" + firstLabel + " :Collector PRIVMSG Peer :same private payload\r\n");
            require(user->archive().readRecentMessages("server", peer.id_, 100).size() == rows, "Repeated direct peer label duplicated history");
            finish();
            auto second = send('2', "same private payload");
            const auto secondLabel = label();
            socket->complete();
            wire("@label=" + firstLabel + " :Collector PRIVMSG Peer :same private payload\r\n");
            require(user->submission("server", peer.id_, second)->state_ == Submission::AwaitingFeedback,
                "Consumed label claimed a different equal-text submission");
            wire("@label=foreign :Collector PRIVMSG Peer :same private payload\r\n");
            require(user->submission("server", peer.id_, second)->state_ == Submission::AwaitingFeedback,
                "Foreign label fell back to equal-text FIFO");
            wire("@label=" + secondLabel + " :local BATCH +reply labeled-response\r\n");
            wire("@batch=reply :Collector PRIVMSG Peer :same private payload\r\n");
            wire(":local BATCH -reply\r\n");
            const auto secondResult = *user->submission("server", peer.id_, second);
            require(secondResult.state_ == Submission::Sent && secondResult.archiveId_ != firstResult.archiveId_,
                "Different equal-text submissions merged");
            const auto afterBatch = user->archive().readRecentMessages("server", peer.id_, 100).size();
            wire("@label=" + secondLabel + " :local BATCH +repeat labeled-response\r\n");
            wire("@batch=repeat :Collector PRIVMSG Peer :same private payload\r\n");
            wire(":local BATCH -repeat\r\n");
            require(user->archive().readRecentMessages("server", peer.id_, 100).size() == afterBatch,
                "Repeated effective BATCH peer label duplicated history");
            finish();
            // End the startup-only fixture phase before ordinary 301/WHOIS checks.
            client->attempt_->startupCommands_ = StartupCommands(); client->attempt_->startupWritten_ = 0;
            client->attempt_->startupEchoes_.clear(); client->attempt_->whois_ = Whois();
            const auto written = countWrites();
            require(!user->submit(server, peer, second, "same private payload").created_, "Repeated ID reserved a second send");
            require(user->submit(server, peer, second, "changed payload").conflict_, "Submission text conflict disappeared");
            user->submission("server", peer.id_, second); user->submission("server", peer.id_, second); poll();
            require(countWrites() == written, "Lookup/recovery retransmitted a peer message");
            auto action = send('3', "\x01" "ACTION waves privately\x01");
            const auto actionLabel = label(); socket->complete();
            wire("@label=" + actionLabel + " :Collector PRIVMSG Peer :\x01" "ACTION waves privately\x01\r\n");
            require(user->submission("server", peer.id_, action)->state_ == Submission::Sent, "Peer ACTION did not reconcile");
            finish();
            auto refused = send('4', "private refusal payload");
            const auto refusedLabel = label(); socket->complete();
            wire("@label=" + refusedLabel + " :local 401 Collector Peer :No such nick\r\n");
            require(user->submission("server", peer.id_, refused)->state_ == Submission::Failed, "Attributable peer 401 did not fail");
            finish();
            client->attempt_->labelsEnabled_ = false;
            client->attempt_->whois_.startup(IrcMessage("PRIVMSG", {"Peer", "startup greeting"}));
            std::vector<std::string> uncertainIds;
            for(char seed : {'c', 'd', 'e'})
            {
                const auto count = countWrites();
                const auto id = send(seed, "private explicit retry payload"); socket->complete();
                require(countWrites() == count + 1 && client->awaitingResponse_, "Fresh durable retry was suppressed");
                wire(":local 401 Collector Peer :possibly old startup refusal\r\n"); finish();
                require(user->submission("server", peer.id_, id)->state_ == Submission::Unknown &&
                    user->submission("server", peer.id_, id)->archiveId_, "Written retry lost its archived row or uncertainty");
                uncertainIds.push_back(id);
            }
            require(client->attempt_->retiredPeers_.size() == 1, "Durable retries duplicated retired attribution");
            const auto retryWrites = countWrites();
            for(const auto &id : uncertainIds) user->submission("server", peer.id_, id);
            poll(); require(countWrites() == retryWrites, "Unknown lookup automatically retransmitted");
            client->attempt_->labelsEnabled_ = true;
            const auto confirmedRetry = send('f', "private explicit retry payload");
            const auto confirmedRetryLabel = label(); socket->complete();
            wire("@label=" + confirmedRetryLabel + " :Collector PRIVMSG Peer :private explicit retry payload\r\n"); finish();
            require(user->submission("server", peer.id_, confirmedRetry)->state_ == Submission::Sent &&
                user->submission("server", peer.id_, confirmedRetry)->archiveId_, "Matched label lost an explicit retry");
            for(const auto &id : uncertainIds) require(user->submission("server", peer.id_, id)->state_ == Submission::Unknown,
                "Matched retry label settled an older uncertain ID");
            const auto retriedRows = user->archive().readRecentMessages("server", peer.id_, 100);
            require(std::ranges::count_if(retriedRows, [](const auto &row) { return row.message_ == "private explicit retry payload"; }) == 4,
                "Explicit writes did not retain exactly one row per fresh submission ID");
            client->attempt_->whois_ = Whois(); // End the startup-specific fixture phase.
            auto away = send('5', "private away payload");
            const auto awayLabel = label(); socket->complete();
            wire(":local 301 Collector Peer :Away advisory\r\n");
            require(user->submission("server", peer.id_, away)->state_ != Submission::Failed &&
                user->sendFeedback("server", peer.id_).find("Away") != std::string::npos, "301 was not advisory");
            wire("@label=" + awayLabel + " :Collector PRIVMSG Peer :private away payload\r\n"); finish();
            auto queued = [&](char seed, bool revoke)
            {
                client->sendMessage(IrcMessage("PING", {"hold-scope"}));
                const auto count = countWrites();
                bool authorized = true;
                const auto id = send(seed, "private queued payload", [&] { return authorized; });
                if(revoke) authorized = false;
                else
                {
                    wire(":local 005 Collector CASEMAPPING=ascii :supported\r\n");
                    wire(":local 005 Collector CASEMAPPING=rfc1459 :supported\r\n");
                }
                socket->complete(); poll();
                require(countWrites() == count && user->submission("server", peer.id_, id)->state_ == Submission::Failed,
                    "Queued stale mapping/availability/session wrote to IRC");
            };
            queued('6', false); queued('7', true);
            require(user->sendAvailable("server", peer.id_), "Restored mapping did not restore future reply availability");
            const auto early = send('9', "private early echo");
            const auto earlyLabel = label();
            wire("@label=" + earlyLabel + " :Collector PRIVMSG Peer :private early echo\r\n");
            const auto earlyMessage = user->submission("server", peer.id_, early)->archiveId_;
            socket->complete(); finish();
            require(earlyMessage && user->submission("server", peer.id_, early)->archiveId_ == earlyMessage,
                "Echo before completion created another outgoing row");
            const auto late = send('a', "private late echo");
            const auto lateLabel = label(); socket->complete(); finish();
            const auto lateRows = user->archive().readRecentMessages("server", peer.id_, 100).size();
            wire("@label=" + lateLabel + " :Collector PRIVMSG Peer :private late echo\r\n");
            wire("@label=" + lateLabel + " :Collector PRIVMSG Peer :private late echo\r\n");
            require(user->archive().readRecentMessages("server", peer.id_, 100).size() == lateRows,
                "Late or repeated late echo duplicated the written row");
            const auto mapped = send('b', "private in-flight mapping");
            const auto mappedLabel = label(); socket->complete();
            wire(":local 005 Collector CASEMAPPING=ascii :supported\r\n");
            wire("@label=" + mappedLabel + " :Collector PRIVMSG Peer :private in-flight mapping\r\n");
            require(user->submission("server", peer.id_, mapped)->state_ == Submission::Sent &&
                !user->archive().peerConversation("server", *PeerAddress::from("Peer","ascii")),
                "Exact in-flight label was rebound to a changed mapping");
            finish(); wire(":local 005 Collector CASEMAPPING=rfc1459 :supported\r\n");
            const auto unknown = send('8', "private lost-reply payload"); socket->complete();
            const auto beforeUnknown = countWrites(); client->forceClose(); poll();
            ArchiveDB::instance().recoverSubmissions(user->userId());
            require(user->submission("server", peer.id_, unknown)->state_ == Submission::Unknown, "Disconnected outcome was not recoverable as unknown");
            user->submission("server", peer.id_, unknown); user->submission("server", peer.id_, unknown); poll();
            require(countWrites() == beforeUnknown, "Unknown recovery replayed IRC");
            require(user->archive().unreadMentions(100).mentions_.empty(), "Private send created a channel mention");
            for(const auto *body : {"same private payload","waves privately","private refusal payload","private queued payload","private lost-reply payload","private explicit retry payload"})
                require(captured.find(body) == std::string::npos, "Private reply entered ordinary logs");
            std::cout << "PASS: shared peer reply/ACTION, exact direct/BATCH replay, foreign/equal-text isolation, recovery, 401/301 and queued scope guards\n";
        }
    };
}
int main()
{
    if(std::filesystem::exists("Data/Archive.db")) { std::cerr << "Use a fresh disposable fixture\n"; return 1; }
    try { SudaGureum::IrcClientTestAccess::run(); }
    catch(const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}

