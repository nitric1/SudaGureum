#include "Common.h"
#include "IrcClient.cpp"

namespace SudaGureum
{
    namespace
    {
        std::string logged;
        class Capture : public spdlog::sinks::base_sink<std::mutex>
        {
            void sink_it_(const spdlog::details::log_msg &msg) override { logged.append(msg.payload.data(), msg.payload.size()); }
            void flush_() override {}
        };
        void check(bool condition, const char *message) { if(!condition) throw std::runtime_error(message); }
        class HeldSocket : public SocketBase
        {
        public:
            std::string last_;
            size_t writes_ = 0;
            std::function<void(const std::error_code &, size_t)> callback_;
            void asyncHandshakeAsServer(std::function<void(const std::error_code &)>) override { throw std::logic_error("unused"); }
            void asyncConnect(asio::ip::tcp::resolver::results_type, std::function<void(const std::error_code &, asio::ip::tcp::endpoint)>) override
            { throw std::logic_error("No network allowed"); }
            void asyncReadSome(const asio::mutable_buffer &, std::function<void(const std::error_code &, size_t)>) override {}
            void asyncWrite(const asio::const_buffer &data, std::function<void(const std::error_code &, size_t)> cb) override
            {
                check(!callback_, "Overlapping writes");
                last_.assign(static_cast<const char *>(data.data()), data.size()); callback_ = std::move(cb); ++writes_;
            }
            void asyncWrite(const asio::mutable_buffer &data, std::function<void(const std::error_code &, size_t)> cb) override
            { asyncWrite(asio::const_buffer(data), std::move(cb)); }
            std::error_code close() override { return {}; }
            void complete() { auto cb = std::move(callback_); check(bool(cb), "No pending write"); cb({}, last_.size()); }
        };
    }

    // Capture the production logging calls without initializing the application or writing files.
    spdlog::logger &Log::instance()
    {
        static spdlog::logger logger("whois-test", std::make_shared<Capture>());
        return logger;
    }

    struct IrcClientTestAccess
    {
        static int run()
        {
            IrcClientPool pool;
            auto client = std::shared_ptr<IrcClient>(new IrcClient(pool, 1));
            size_t serverMessages = 0;
            client->onServerMessage += [&](const auto &) { ++serverMessages; };
            auto install = [&](bool labels)
            {
                if(client->attempt_) { client->quitReady_ = true; client->forceClose(); }
                client->attempt_ = std::make_shared<IrcClient::Attempt>(client->ioc_, nullptr, "localhost");
                auto socket = std::make_shared<HeldSocket>(); client->attempt_->socket_ = socket;
                client->attempt_->registered_ = true; client->attempt_->labelsEnabled_ = labels;
                client->closed_ = false; client->connected_ = true; client->quitReady_ = false; client->inWrite_ = false;
                client->nickname_ = "Collector"; client->channels_.clear(); client->mappingGeneration_ = 0; client->serverOptions_.clear();
                auto &channel = client->channels_["#send"]; channel.topicMembership_ = 1; channel.rosterState_ = "ready";
                IrcClient::Participant member("Peer"); member.token_ = "fixture-token";
                channel.participants_.emplace(client->nicknameKey("Peer"), member);
                return socket;
            };
            auto scope = [&]
            {
                auto value = std::make_shared<IrcClient::WhoisScope>();
                value->channel_ = "#send"; value->attempt_ = client->attempt_->echoScope_;
                value->membership_ = 1; value->rosterMembership_ = 41; value->mappingGeneration_ = client->mappingGeneration_; value->nickname_ = "Peer"; value->memberToken_ = "fixture-token";
                value->accepted_ = Whois::Clock::now(); value->valid_ = [] { return true; };
                return value;
            };
            auto wire = [&](const std::string &line)
            {
                check(IrcParser().parse(line, [&](const auto &message) { client->procMessage(message); }), "Invalid fixture IRC");
            };
            std::vector<Whois::Result> results;
            auto result = [&](auto value) { results.push_back(std::move(value)); };

            auto socket = install(true);
            client->requestWhois(scope(), result);
            check(socket->last_.starts_with("@label=whois-") && socket->last_.ends_with(" WHOIS Peer\r\n"), "WHOIS wire incorrect");
            const auto label = socket->last_.substr(7, socket->last_.find(' ') - 7);
            socket->complete();
            wire("@label=old-send :local 401 Collector Peer :old private failure\r\n");
            check(results.empty() && client->attempt_->whois_.pending(), "Unrelated label stole query");
            wire("@label=" + label + " :local BATCH +lookup labeled-response\r\n");
            wire("@batch=lookup :local 311 Collector Peer secret-user secret-host * :secret-real\r\n");
            wire("@batch=lookup :local 330 Collector Peer secret-account :logged in\r\n");
            wire("@batch=lookup :local 318 Collector Peer :end\r\n:local BATCH -lookup\r\n");
            check(results.size() == 1 && results.back().error_.empty() && results.back().account_ == "secret-account", "Labelled BATCH failed");
            wire("@label=" + label + " :local 311 Collector Peer late-user late-host * :late-real\r\n");
            wire(":local 311 Collector Peer unsolicited-user unsolicited-host * :unsolicited-real\r\n");
            check(logged.find("secret-") == std::string::npos && logged.find("late-") == std::string::npos &&
                logged.find("unsolicited-") == std::string::npos, "WHOIS details reached logs");
            check(client->messageForLog(IrcMessage("WHOIS", {"secret-target"})).find("secret-target") == std::string::npos, "Outgoing target logged");

            socket = install(false); results.clear();
            client->attempt_->startupCommands_ = StartupCommands("WHOIS Peer");
            client->writeStartupOrJoin();
            check(socket->last_ == "WHOIS Peer\r\n", "Startup WHOIS missing"); socket->complete();
            check(client->attempt_->startupWritten_ == 1, "Startup write did not complete");
            client->requestWhois(scope(), result);
            check(results.size() == 1 && results.back().error_ == "whois_startup_overlap", "Startup tail attributed to browser");
            wire(":local 311 Collector Peer startup-user startup-host * :startup-real\r\n:local 318 Collector Peer :end\r\n");
            client->requestWhois(scope(), result); check(client->attempt_->whois_.pending(), "Drained startup did not permit query");
            socket->complete();
            const auto previous = serverMessages;
            wire(":local 461 Collector WHOIS :generic refusal\r\n");
            check(serverMessages == previous + 1 && client->attempt_->whois_.pending(), "Generic error swallowed");
            wire(":local 401 Collector Peer :private-not-found\r\n");
            check(results.back().error_ == "whois_not_found" && serverMessages == previous + 1, "WHOIS error reached generic path");
            check(logged.find("startup-user") == std::string::npos && logged.find("private-not-found") == std::string::npos, "Tail or error privacy lost");

            socket = install(false); results.clear();
            client->attempt_->startupCommands_ = StartupCommands("PRIVMSG Peer :hello");
            client->writeStartupOrJoin(); socket->complete();
            client->requestWhois(scope(), result);
            check(results.back().error_ == "whois_startup_overlap" && socket->writes_ == 1,
                "Plain WHOIS overlapped same-target startup PRIVMSG");
            const auto genericBefore = serverMessages;
            wire(":local 401 Collector Peer :delayed ordinary startup refusal\r\n");
            check(serverMessages == genericBefore + 1, "Same-target startup 401 was swallowed");

            socket = install(false); results.clear();
            client->channels_["#send"].participants_.clear();
            IrcClient::Participant aliasMember("Peer["); aliasMember.token_ = "fixture-token";
            client->channels_["#send"].participants_.emplace(client->nicknameKey("Peer["), aliasMember);
            auto beforeRemap = scope(); beforeRemap->nickname_ = "Peer["; beforeRemap->accepted_ -= std::chrono::seconds(2);
            client->requestWhois(beforeRemap, result); socket->complete();
            wire(":local 005 Collector CASEMAPPING=ascii :supported\r\n");
            auto afterRemap = scope(); afterRemap->nickname_ = "Peer[";
            client->requestWhois(afterRemap, result);
            check(!results.empty() && results.back().error_ == "whois_draining", "Mapping change lost the retired alias");
            const auto aliasFeedback = serverMessages;
            wire(":local 401 Collector Peer{ :late-alias-private\r\n:local 318 Collector Peer{ :end\r\n");
            check(serverMessages == aliasFeedback && logged.find("late-alias-private") == std::string::npos,
                "Late old-fold 401 reached generic routing or logs");

            socket = install(false); results.clear();
            client->sendMessage(IrcMessage("PING", {"hold"}));
            auto pending = scope(); client->requestWhois(pending, result);
            pending->current_ = false; socket->complete();
            check(socket->writes_ == 1 && !client->attempt_->whois_.pending() && !client->attempt_->whois_.drains() && results.empty(),
                "Invalid queued scope dispatched or leaked completion");

            socket = install(false); results.clear();
            const auto beforeToken = client->channels_["#send"].participants_.at(client->nicknameKey("Peer")).token_;
            wire(":Visitor!u@h JOIN #send\r\n");
            check(client->channels_["#send"].participants_.at(client->nicknameKey("Peer")).token_ == beforeToken,
                "Unrelated join changed member token");
            wire(":Peer!u@h NICK Renamed\r\n");
            const auto renamedToken = client->channels_["#send"].participants_.at(client->nicknameKey("Renamed")).token_;
            check(!renamedToken.empty() && renamedToken != beforeToken, "Rename retained member token");
            wire(":Renamed!u@h PART #send\r\n:Peer!u@h JOIN #send\r\n");
            const auto reusedToken = client->channels_["#send"].participants_.at(client->nicknameKey("Peer")).token_;
            check(reusedToken != beforeToken && reusedToken != renamedToken, "Nickname reuse restored old token");
            auto staleMember = scope(); client->requestWhois(staleMember, result);
            check(!results.empty() && results.back().error_ == "whois_stale" && socket->writes_ == 0,
                "Stale member token reached native dispatch");

            socket = install(true); results.clear();
            std::vector<IrcClient::WriteOutcome> sends;
            client->submitChannelMessage("#send", "normal message", [](const auto &, auto, const auto &) { return true; },
                [&](auto outcome, const auto &, const auto &) { sends.push_back(outcome); });
            client->ioc_.restart(); client->ioc_.poll();
            socket->complete(); check(socket->last_.starts_with("PING :"), "Send barrier missing"); socket->complete();
            const auto sendLabel = client->awaitingResponse_->barrier_;
            client->requestWhois(scope(), result); socket->complete();
            wire("@label=" + sendLabel + " :local 404 Collector #send :ordinary refusal\r\n");
            check(std::ranges::find(sends, IrcClient::WriteOutcome::Failed) != sends.end() &&
                client->attempt_->whois_.pending() && results.empty(), "WHOIS broke send-label feedback");
            auto active = client->attempt_->whoisScope_; client->cancelWhois(active);
            client->quitReady_ = true; client->forceClose(); client->ioc_.stop();
            std::cout << "PASS: actual IRC parser/BATCH, startup tail, dispatch cancellation, logs and send-label coexistence\n";
            return 0;
        }
    };
}
int main()
{
    try { return SudaGureum::IrcClientTestAccess::run(); }
    catch(const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
