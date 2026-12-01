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
            auto client = std::shared_ptr<IrcClient>(new IrcClient(pool, 771));
            std::vector<IrcClient::WriteOutcome> outcomes;
            std::vector<Whois::Result> lookups;
            std::vector<std::string> controls;
            size_t started = 0, cases = 0;
            uint64_t requestSequence = 0;
            auto poll = [&] { client->ioc_.restart(); client->ioc_.poll(); };
            auto install = [&](bool labels)
            {
                if(client->attempt_) { client->quitReady_ = true; client->forceClose(); poll(); }
                outcomes.clear(); lookups.clear(); controls.clear(); started = 0;
                auto attempt = std::make_shared<IrcClient::Attempt>(client->ioc_, nullptr, "local");
                auto socket = std::make_shared<HeldSocket>(); attempt->socket_ = socket;
                attempt->registered_ = true; attempt->labelsEnabled_ = labels; attempt->welcomeServer_ = "local";
                client->attempt_ = attempt; client->closed_ = false; client->connected_ = true; client->quitReady_ = false;
                client->inWrite_ = false; client->nickname_ = "Collector"; client->serverOptions_.clear();
                auto &channel = client->channels_["#send"]; channel.topicMembership_ = 1; channel.rosterState_ = "ready";
                for(const auto *nick : {"Peer", "Fresh"})
                {
                    IrcClient::Participant member(nick); member.token_ = std::string(nick) + "-token";
                    channel.participants_.emplace(client->nicknameKey(nick), member);
                }
                client->updateConnection(IrcClient::ConnectionInfo::Connected);
                client->refreshPeerAvailability();
                return socket;
            };
            auto wire = [&](const std::string &line)
            { check(IrcParser().parse(line, [&](const auto &message) { client->procMessage(message); }), "Malformed controlled IRC line"); };
            auto whoisScope = [&](const std::string &nick)
            {
                auto scope = std::make_shared<IrcClient::WhoisScope>();
                scope->channel_ = "#send"; scope->attempt_ = client->attempt_->echoScope_; scope->membership_ = 1;
                scope->nickname_ = nick; scope->memberToken_ = nick + "-token"; scope->mappingGeneration_ = client->mappingGeneration_;
                scope->accepted_ = Whois::Clock::now(); scope->valid_ = [] { return true; }; return scope;
            };
            auto inviteScope = [&](const std::string &nick)
            {
                auto scope = std::make_shared<IrcClient::ControlScope>();
                scope->command_ = "INVITE"; scope->argument_ = nick; scope->channel_ = "#send";
                scope->attempt_ = client->attempt_->echoScope_; scope->membership_ = 1;
                scope->accepted_ = Whois::Clock::now(); scope->valid_ = [] { return true; }; return scope;
            };
            auto lookup = [&](const std::string &nick)
            { client->requestWhois(whoisScope(nick), [&](auto result) { lookups.push_back(std::move(result)); }); };
            auto invite = [&](const std::string &nick)
            { client->requestControl(inviteScope(nick), [&](auto result) { controls.push_back(std::move(result)); }); };
            auto send = [&](const std::string &nick)
            {
                client->submitPeerMessage(nick, "private-send-marker", client->peerAvailability(),
                    [&](const auto &, auto, const auto &) { ++started; return true; },
                    [&](auto outcome, const auto &, const auto &) { if(outcome != IrcClient::WriteOutcome::Written) outcomes.push_back(outcome); },
                    std::format("{:032x}", ++requestSequence), 1);
                poll();
            };
            auto completeSend = [&](const auto &socket)
            {
                check(socket->last_.find("PRIVMSG Peer :") != std::string::npos, ("Expected peer PRIVMSG at case " + std::to_string(cases) + ": " + socket->last_).c_str());
                socket->complete(); check(bool(client->awaitingResponse_), "Missing peer response window");
                const auto barrier = client->awaitingResponse_->barrier_;
                socket->complete(); return barrier; // PING write only, no reply yet.
            };
            auto refused = [&] { return !outcomes.empty() && outcomes.back() == IrcClient::WriteOutcome::Failed; };
            auto unknown = [&] { return !outcomes.empty() && outcomes.back() == IrcClient::WriteOutcome::Unknown; };
            auto socket = install(false);
            send("Peer"); const auto barrier = completeSend(socket);
            lookup("Peer"); invite("Peer");
            check(lookups.size() == 1 && lookups.back().error_ == "whois_draining", "Active peer did not exclude same-nick WHOIS");
            check(controls == std::vector<std::string>{"busy"}, "Active peer did not exclude same-nick INVITE");
            wire(":local 401 Collector Peer :private-refusal-marker\r\n");
            check(refused(), "Unique peer 401 was not a refusal");
            wire(":local PONG local :" + barrier + "\r\n");
            check(refused() && outcomes.size() == 1, "PONG converted refusal to Sent"); ++cases;

            socket = install(false); lookup("Peer"); socket->complete();
            send("Peer"); check(started == 0 && !socket->callback_, "Peer raced an active WHOIS onto the wire");
            wire(":local 311 Collector Peer user host * :Real\r\n:local 318 Collector Peer :end\r\n"); poll();
            check(started == 1 && socket->last_.starts_with("PRIVMSG Peer :"), "Conclusive WHOIS end did not release queued peer");
            const auto afterWhois = completeSend(socket); wire(":local 401 Collector Peer :no peer\r\n");
            wire(":local PONG local :" + afterWhois + "\r\n"); check(refused(), "Peer refusal was swallowed after WHOIS end"); ++cases;

            socket = install(false); lookup("Peer"); socket->complete();
            auto expired = client->attempt_->whois_.expire(Whois::Clock::now() + std::chrono::seconds(9));
            check(bool(expired), "WHOIS expiry fixture failed"); client->completeWhois(std::move(*expired));
            const auto before = socket->writes_; send("Peer");
            check(started == 1 && socket->writes_ == before + 1, "WHOIS drain permanently blocked a new explicit send");
            const auto afterDrain = completeSend(socket);
            wire(":local 401 Collector Peer :late WHOIS refusal\r\n");
            wire(":local PONG local :" + afterDrain + "\r\n");
            check(unknown() && !refused(), "Retired WHOIS refusal was assigned to the new send"); ++cases;

            socket = install(false); invite("Peer"); socket->complete(); send("Peer");
            check(started == 0, "Peer raced an active INVITE");
            wire(":local 341 Collector Peer #send\r\n"); poll();
            check(controls == std::vector<std::string>{"confirmed"} && started == 1, "INVITE completion did not release peer");
            const auto afterInvite = completeSend(socket); wire(":local 401 Collector Peer :no peer\r\n");
            wire(":local PONG local :" + afterInvite + "\r\n"); check(refused(), "Unique post-INVITE peer refusal was lost"); ++cases;

            socket = install(false); invite("Peer"); socket->complete(); client->finishControl("unconfirmed");
            const auto inviteWrites = socket->writes_; send("Peer");
            check(started == 1 && socket->writes_ == inviteWrites + 1, "Retired INVITE suppressed a new explicit send");
            const auto retiredInviteBarrier = completeSend(socket);
            wire(":local 401 Collector Peer :late invite failure\r\n");
            wire(":local PONG local :" + retiredInviteBarrier + "\r\n");
            check(unknown() && !refused(), "Retired INVITE failed an unrelated send"); ++cases;

            socket = install(false); send("Peer"); completeSend(socket); client->finishResponseWindow(true);
            check(unknown() && client->attempt_->retiredPeers_.size() == 1, "Peer timeout was silently confirmed or unbounded");
            lookup("Peer"); invite("Peer");
            check(lookups.back().error_ == "whois_draining" && controls.back() == "unconfirmed", "Retired peer did not exclude WHOIS/INVITE");
            for(size_t retry = 0; retry < 40; ++retry)
            {
                const auto count = started; send("Peer"); check(started == count + 1, "Retired peer suppressed explicit retry");
                const auto retryBarrier = completeSend(socket);
                wire(":local 401 Collector Peer :possibly old peer refusal\r\n");
                wire(":local PONG local :" + retryBarrier + "\r\n");
                check(unknown() && !refused(), "Retry claimed an indistinguishable old refusal");
            }
            check(client->attempt_->retiredPeers_.size() == 1, "Repeated same-target uncertainty exhausted the drain bound");
            send("Peer"); const auto cleanRetryBarrier = completeSend(socket);
            wire(":local PONG local :" + cleanRetryBarrier + "\r\n");
            check(outcomes.back() == IrcClient::WriteOutcome::Sent, "Old ambiguity forced an error-free explicit retry to fail");
            const auto freshStarted = started; send("Fresh");
            check(started == freshStarted + 1 && socket->last_.starts_with("PRIVMSG Fresh :"), "Retired peer blocked a different nick");
            socket->complete(); const auto distinctBarrier = client->awaitingResponse_->barrier_; socket->complete();
            wire(":local 401 Collector Fresh :unique fresh refusal\r\n");
            wire(":local PONG local :" + distinctBarrier + "\r\n");
            check(refused(), "Same-target retirement polluted a distinct nick's unique refusal"); ++cases;

            // Defensive receive arbitration: inject old WHOIS ownership after a peer
            // was dispatched, as can happen when processing late attempt-local evidence.
            socket = install(false); send("Peer"); const auto ambiguous = completeSend(socket);
            const auto now = Whois::Clock::now();
            check(!client->attempt_->whois_.begin("Peer", "", now, now, [&](auto a, auto b) { return client->sameChannel(a,b); }), "WHOIS overlap setup failed");
            check(client->attempt_->whois_.dispatch(now), "WHOIS overlap not dispatched");
            wire(":local 401 Collector Peer :private-overlap-marker\r\n");
            check(unknown() && client->attempt_->whois_.pending(), "Ambiguous 401 was privately consumed or claimed");
            wire(":local PONG local :" + ambiguous + "\r\n");
            check(unknown() && std::ranges::none_of(outcomes, [](auto value) { return value == IrcClient::WriteOutcome::Sent; }),
                "PONG silently confirmed overlapping feedback"); ++cases;

            socket = install(false); send("Peer"); const auto ambiguousInvite = completeSend(socket);
            client->attempt_->retiredControls_.push_back({"INVITE","Peer","Collector","#send"});
            wire(":local 401 Collector Peer :late-invite-marker\r\n");
            wire(":local PONG local :" + ambiguousInvite + "\r\n");
            check(unknown() && !refused(), "Late INVITE refusal was misclaimed by a peer send"); ++cases;

            socket = install(true); send("Peer");
            const auto peerLabel = socket->last_.substr(7,socket->last_.find(' ')-7);
            const auto labeledBarrier = completeSend(socket); lookup("Peer");
            const auto whoisLabel = socket->last_.substr(7,socket->last_.find(' ')-7); socket->complete();
            check(whoisLabel.starts_with("whois-"), "Exact labeled WHOIS was blocked by peer");
            wire("@label=" + whoisLabel + " :local 401 Collector Peer :private-whois-marker\r\n");
            check(lookups.size() == 1 && lookups.back().error_ == "whois_not_found" && outcomes.empty(), "WHOIS label claimed peer send");
            wire("@label=old-peer :local 401 Collector Peer :private-old-marker\r\n");
            check(outcomes.empty(), "Delayed old label claimed current peer");
            wire("@label=" + peerLabel + " :local 401 Collector Peer :no peer\r\n");
            wire(":local PONG local :" + labeledBarrier + "\r\n"); check(refused(), "Exact peer label lost independence"); ++cases;

            socket = install(false); lookup("Peer"); socket->complete(); send("Peer");
            check(started == 0, "Cancellation fixture failed to hold peer");
            client->cancelWhois(client->attempt_->whoisScope_); poll();
            check(started == 1, "WHOIS cancellation stranded queued explicit peer send");
            const auto cancelledBarrier = completeSend(socket);
            wire(":local 401 Collector Peer :cancelled WHOIS refusal\r\n");
            wire(":local PONG local :" + cancelledBarrier + "\r\n");
            check(unknown(), "Cancelled WHOIS refusal was misattributed"); ++cases;

            socket = install(false);
            client->attempt_->whois_.startup(IrcMessage("PRIVMSG", {"Peer,Fresh", "startup chat"}));
            send("Peer"); check(started == 1, "Startup recipient permanently blocked a valid runtime reply");
            const auto startupPlain = completeSend(socket);
            wire(":local 401 Collector Peer :ambiguous startup refusal\r\n");
            check(unknown() && !refused(), "Startup 401 was assigned to the runtime send");
            wire(":local PONG local :" + startupPlain + "\r\n");
            check(unknown(), "PONG confirmed ambiguous startup feedback");
            for(size_t retry = 0; retry < 5; ++retry)
            {
                const auto count = started; send("Peer"); check(started == count + 1, "Completed startup uncertainty blocked a new explicit send");
                const auto retryBarrier = completeSend(socket);
                wire(":local 401 Collector Peer :possibly old startup refusal\r\n");
                wire(":local PONG local :" + retryBarrier + "\r\n"); check(unknown(), "Startup retry was falsely confirmed");
            }
            check(client->attempt_->retiredPeers_.size() == 1, "Startup retries grew duplicate attribution records");
            send("Fresh"); check(started == 7 && socket->last_.starts_with("PRIVMSG Fresh :"),
                "Multi-target startup blocked another valid runtime reply");
            socket->complete(); const auto freshBarrier = client->awaitingResponse_->barrier_; socket->complete();
            wire(":local PONG local :" + freshBarrier + "\r\n");
            check(outcomes.back() == IrcClient::WriteOutcome::Sent, "Error-free startup-recipient send did not settle");
            ++cases;

            socket = install(true);
            client->attempt_->whois_.startup(IrcMessage("PRIVMSG", {"Peer,Fresh", "startup chat"}));
            send("Peer"); check(started == 1 && socket->last_.starts_with("@label="), "Exact labels blocked by startup feedback");
            const auto startupLabel = socket->last_.substr(7,socket->last_.find(' ')-7);
            const auto startupBarrier = completeSend(socket);
            wire("@label=" + startupLabel + " :local 401 Collector Peer :no peer\r\n");
            wire(":local PONG local :" + startupBarrier + "\r\n"); check(refused(), "Exact startup-overlap peer label lost attribution"); ++cases;

            socket = install(false); send("Peer"); const auto otherBarrier = completeSend(socket);
            lookup("Fresh"); check(socket->last_ == "WHOIS Fresh\r\n", "Unrelated WHOIS was unnecessarily serialized"); socket->complete();
            wire(":local 401 Collector Fresh :no lookup\r\n");
            check(lookups.size() == 1 && lookups.back().error_ == "whois_not_found" && outcomes.empty(), "Other nickname 401 changed peer outcome");
            wire(":local 401 Collector Peer :no peer\r\n"); wire(":local PONG local :" + otherBarrier + "\r\n");
            check(refused(), "Other nickname lookup swallowed peer refusal"); ++cases;

            socket = install(false); send("Peer"); completeSend(socket); client->finishResponseWindow(true);
            client->attempt_->whois_.startup(IrcMessage("WHOIS", {"Peer"}));
            client->attempt_->labelsEnabled_ = true; invite("Peer");
            check(socket->last_.starts_with("@label=control-"), "Exact INVITE label blocked by peer/WHOIS drains");
            const auto inviteLabel = socket->last_.substr(7,socket->last_.find(' ')-7); socket->complete();
            wire("@label=" + inviteLabel + " :local 401 Collector Peer :no invitee\r\n");
            check(controls == std::vector<std::string>{"refused"}, "Exact INVITE label lost ownership to peer/WHOIS"); ++cases;

            socket = install(false); send("Peer"); completeSend(socket); client->finishResponseWindow(true);
            invite("Fresh"); check(socket->last_ == "INVITE Fresh #send\r\n", "Different-nick INVITE was blocked by retired peer"); socket->complete();
            wire(":local 401 Collector Fresh :no invitee\r\n");
            check(controls == std::vector<std::string>{"refused"}, "Retired peer masked unrelated INVITE refusal"); ++cases;

            socket = install(false); send("Peer"); completeSend(socket); client->finishResponseWindow(true);
            client->attempt_->labelsEnabled_ = true; send("Peer");
            const auto retryLabel = socket->last_.substr(7,socket->last_.find(' ')-7);
            const auto labeledRetryBarrier = completeSend(socket);
            wire(":local 401 Collector Peer :ambiguous untagged label refusal\r\n"); check(unknown() && !refused(), "Plain 401 claimed a labeled retry");
            wire("@label=old-attempt :local 401 Collector Peer :old label\r\n"); check(!refused(), "Old label claimed a retry");
            wire("@label=" + retryLabel + " :local 401 Collector Peer :exact retry refusal\r\n");
            wire(":local PONG local :" + labeledRetryBarrier + "\r\n"); check(refused(), "Exact label did not settle its own retry independently"); ++cases;

            socket = install(false); send("Peer[");
            socket->complete(); socket->complete(); client->finishResponseWindow(true);
            client->serverOptions_["CASEMAPPING"] = "ascii";
            check(client->peerFeedback("Peer{",true), "Retired peer lost dispatch mapping aliases");
            client->attempt_->retiredPeers_.resize(32);
            check(client->peerFeedback("Unrelated",true), "Retired peer cap did not fail conservatively");
            client->refreshPeerAvailability();
            const auto cappedStarted = started; send("Fresh");
            check(started == cappedStarted + 1, "Saturated attribution suppressed an explicit send");
            socket->complete(); const auto cappedBarrier = client->awaitingResponse_->barrier_; socket->complete();
            wire(":local 401 Collector Fresh :ambiguous saturated refusal\r\n");
            wire(":local PONG local :" + cappedBarrier + "\r\n");
            check(unknown() && client->attempt_->retiredPeers_.size() == 32, "Saturated attribution invented certainty or grew beyond its bound"); ++cases;
            check(logged.find("private-send-marker") == std::string::npos && logged.find("private-refusal-marker") == std::string::npos &&
                logged.find("private-overlap-marker") == std::string::npos && logged.find("private-whois-marker") == std::string::npos,
                "Private peer/WHOIS feedback entered logs");
            client->quitReady_ = true; client->forceClose(); poll();
            std::cout << "PASS: " << cases << " controlled peer/WHOIS/INVITE 401 arbitration cases\n";
            return 0;
        }
    };
}

int main()
{
    try { return SudaGureum::IrcClientTestAccess::run(); }
    catch(const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
