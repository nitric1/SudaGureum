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
            auto socket = std::make_shared<HeldSocket>();
            auto attempt = std::make_shared<IrcClient::Attempt>(client->ioc_, nullptr, "localhost");
            attempt->socket_ = socket; attempt->registered_ = false; attempt->labelsEnabled_ = true;
            client->attempt_ = attempt; client->closed_ = false; client->connected_ = true;
            client->quitReady_ = false; client->nickname_ = "Collector";
            std::vector<IrcClient::PersonalMessageArgs> direct;
            size_t channels = 0;
            client->onPersonalMessage += [&](const auto &args) { direct.push_back(args); };
            client->onChannelMessage += [&](const auto &) { ++channels; };
            auto wire = [&](const std::string &line)
            {
                check(IrcParser().parse(line, [&](const auto &message) { client->procMessage(message); }), "Malformed fixture line");
            };
            wire(":local 001 Collector :welcome\r\n");
            check(attempt->welcomeServer_ == "local", "Plain registration did not capture its server origin");
            size_t excludedCase = 0;
            auto none = [&](const std::string &line)
            {
                ++excludedCase;
                const auto before = direct.size(), beforeChannels = channels;
                wire(line);
                if(direct.size() != before || channels != beforeChannels)
                    throw std::runtime_error("Ineligible direct case " + std::to_string(excludedCase) + " escaped classification");
            };
            wire(":Peer!u@host PRIVMSG Collector :incoming-private-marker\r\n");
            check(direct.size() == 1 && direct.back().peer_ == "Peer" && direct.back().nickname_ == "Peer" &&
                !direct.back().ownIdentity_ && direct.back().attempt_ == attempt->echoScope_ && direct.back().caseMapping_ == "rfc1459",
                "Incoming peer/direction/attempt/mapping metadata incorrect");
            wire("@label=untrusted-remote :Peer!u@host PRIVMSG Collector :\x01" "ACTION private-action-marker\x01\r\n");
            check(direct.size() == 2 && direct.back().label_.empty() && direct.back().message_ == "\x01" "ACTION private-action-marker\x01",
                "Incoming ACTION or remote-label isolation changed");
            wire("@label=own-label :Collector!u@host PRIVMSG Peer :outgoing-private-marker\r\n");
            check(direct.size() == 3 && direct.back().peer_ == "Peer" && direct.back().ownIdentity_ && direct.back().label_ == "own-label",
                "Own echo did not use recipient as peer");
            wire("@label=batch-label :local BATCH +dm labeled-response\r\n");
            wire("@batch=dm :Collector PRIVMSG Other :\x01" "ACTION batch-private-marker\r\n");
            wire(":local BATCH -dm\r\n");
            check(direct.size() == 4 && direct.back().peer_ == "Other" && direct.back().ownIdentity_ && direct.back().label_ == "batch-label",
                "Bare own prefix, truncated ACTION or BATCH metadata incorrect");
            wire(":Peer!u@host PRIVMSG collector :folded-private-marker\r\n");
            check(direct.size() == 5, "Current CASEMAPPING was ignored for the local nickname");
            client->serverOptions_.insert_or_assign("CASEMAPPING", "unsupported-map");
            wire(":Distinct!u@host PRIVMSG Collector :mapping-private-marker\r\n");
            check(direct.back().caseMapping_ == "unknown", "Existing unknown-mapping marker was replaced or lost");
            client->serverOptions_.erase("CASEMAPPING");
            for(const auto &line : {
                ":Peer!u@host NOTICE Collector :notice-private-marker\r\n",
                ":server.example PRIVMSG Collector :server-private-marker\r\n",
                ":Peer!u PRIVMSG Collector :missing-host-marker\r\n",
                ":Bad*!u@h PRIVMSG Collector :mask-private-marker\r\n",
                ":Peer!u@h PRIVMSG Collector,Other :list-private-marker\r\n",
                ":Collector!u@h PRIVMSG Peer,Other :own-list-marker\r\n",
                ":Collector!u@h PRIVMSG Collector :self-private-marker\r\n",
                ":Peer!u@h PRIVMSG Third :not-ours-private-marker\r\n",
                ":nIcKsErV!service@local PRIVMSG Collector :nickserv-private-marker\r\n",
                ":Collector!u@h PRIVMSG NiCkSeRv :nickserv-own-marker\r\n",
                ":Peer!u@h PRIVMSG Collector :\x01VERSION\x01\r\n",
                ":Peer!u@h PRIVMSG Collector :\x01PING 123\x01\r\n",
                ":Peer!u@h PRIVMSG Collector :ordinary\x01" "embedded\r\n",
                ":Peer!u@h PRIVMSG Collector :\x01" "ACTION nested\x01" "extra\x01\r\n",
                ":Peer!u@h PRIVMSG Collector :\r\n"}) none(line);
            auto before = direct.size();
            client->procMessage(IrcMessage("Peer!u@host", "PRIVMSG", {"Collector", std::string("bad\0body", 8)}));
            client->procMessage(IrcMessage("Peer!u@host", "PRIVMSG", {"Collector", std::string(1, char(0xff))}));
            check(direct.size() == before, "Invalid UTF-8/NUL body became peer chat");
            wire(":Peer!u@host PRIVMSG #send :public-channel-marker\r\n");
            check(channels == 1 && direct.size() == before && logged.find("public-channel-marker") != std::string::npos,
                "Channel route or ordinary channel logging changed");
            for(const auto *target : {"", "Collector", "NiCkSeRv", "#room", "a,b", "a*", "a@host", "a!u"})
                check(!client->validPeerTarget(target), "Invalid outbound peer target accepted");
            check(client->validPeerTarget("FreshPeer"), "Ordinary outbound peer rejected");
            client->serverOptions_.insert_or_assign("CHANTYPES", "X"); client->channelTypes_ = "X";
            check(!client->validPeerTarget("Xroom"), "Advertised channel type became peer");
            wire(":Peer!u@host PRIVMSG Xroom :custom-channel-marker\r\n");
            check(channels == 2, "Custom channel type lost channel routing");
            client->serverOptions_.erase("CHANTYPES"); client->channelTypes_.clear();
            attempt->registered_ = false;
            none(":Peer!u@host PRIVMSG Collector :unconfirmed-identity-marker\r\n");
            attempt->registered_ = true;
            attempt->serverPassword_ = "only-server-secret"; attempt->nickServ_.password.clear();
            none(":Peer!u@host PRIVMSG Collector :reflected only-server-secret\r\n");
            none(":Peer!u@host PRIVMSG #send :channel-reflects-only-server-secret\r\n");
            wire("@ref=only-server-secret :Peer!u@host PRIVMSG Collector :credential-tag-marker\r\n");
            check(client->reflectsCredential(IrcMessage("Peer!only-server-secret@h", "PRIVMSG", {"Collector", "safe"})),
                "Server password reflection required a NickServ password");
            wire(":Genuine!u@host PRIVMSG Collector :genuine-after-secret-marker\r\n");
            check(direct.size() == before + 2, "Private metadata or empty NickServ password suppressed ordinary chat");
            attempt->nickServ_.password = "nick-secret";
            none(":Other!u@host PRIVMSG Collector :reflected nick-secret\r\n");
            for(bool nickServ : {false, true})
            {
                attempt->serverPassword_ = nickServ ? "" : "cat";
                attempt->nickServ_.password = nickServ ? "cat" : "";
                const auto projectedBefore = direct.size();
                for(const auto *line : {
                    ":Bob!cathy@host PRIVMSG Collector :hello\r\n",
                    ":Bob!u@cat.host PRIVMSG Collector :hello\r\n",
                    "@cat-key=ordinary :Bob!u@host PRIVMSG Collector :hello\r\n",
                    "@meta=cat :Bob!u@host PRIVMSG Collector :hello\r\n"}) wire(line);
                check(direct.size() == projectedBefore + 4 && direct.back().nickname_ == "Bob" && direct.back().message_ == "hello",
                    "Unarchived private prefix/tag data suppressed a valid DM");
                none(":Bob!u@host PRIVMSG Collector :reflected cat\r\n");
                none(":cat!u@host PRIVMSG Collector :hello\r\n");
                none(":Collector!u@host PRIVMSG cat :hello\r\n");
                none(":Bob!u@cat.host PRIVMSG #send :public metadata credential\r\n");
                check(client->messageForLog(IrcMessage("Bob!cathy@host", "PRIVMSG", {"Collector", "hello"})).find("cat") == std::string::npos,
                    "Private raw metadata reached the wire log");
            }
            attempt->nickServ_.password.clear(); attempt->serverPassword_.clear();
            attempt->startupCommands_ = StartupCommands("PRIVMSG Peer,Other :startup-private-marker\nNOTICE Bot :startup-notice-marker");
            client->writeStartupOrJoin(); socket->complete(); socket->complete();
            none(":Collector!u@host PRIVMSG Peer :startup-private-marker\r\n");
            none(":Collector!u@host PRIVMSG Peer :startup-private-marker\r\n");
            const auto startupBefore = direct.size();
            wire(":Peer!u@host PRIVMSG Collector :delayed-startup-reply-marker\r\n");
            wire(":Other!u@host PRIVMSG Collector :multi-recipient-reply-marker\r\n");
            wire(":Bot!u@host PRIVMSG Collector :delayed-notice-reply-marker\r\n");
            wire(":Peer!u@host PRIVMSG Collector :startup-private-marker\r\n");
            check(direct.size() == startupBefore + 4 && direct.back().peer_ == "Peer",
                "Startup recipient or ordinary equal-body DM was suppressed");
            wire(":Peer!u@host PRIVMSG Collector :reflected PRIVMSG Peer,Other :startup-private-marker\r\n");
            check(direct.size() == startupBefore + 5, "Quoted generic startup text was mistaken for protocol provenance");
            const auto beforeAuthService = direct.size();
            wire(":AuthBot!u@host PRIVMSG Collector :ordinary-before-auth-marker\r\n");
            check(direct.size() == beforeAuthService + 1 && direct.back().peer_ == "AuthBot",
                "An ordinary user was treated as a service before credential configuration");
            attempt->startupCommands_ = StartupCommands("PRIVMSG AuthBot :IDENTIFY startup-sensitive-marker");
            none(":AuthBot!u@host PRIVMSG Collector :reflected startup-sensitive-marker\r\n");
            none(":AuthBot!u@host PRIVMSG Collector :ordinary-after-auth-marker\r\n");
            attempt->startupCommands_ = StartupCommands("PRIVMSG AuthBot,SecondAuth :LOGIN account cat");
            const auto unrelatedBefore = direct.size();
            wire(":Unrelated!u@host PRIVMSG Collector :back from vacation\r\n");
            wire(":Unrelated!u@host PRIVMSG Collector :cat\r\n");
            check(direct.size() == unrelatedBefore + 2 && direct.back().peer_ == "Unrelated",
                "An unrelated user's credential substring became service provenance");
            none(":AuthBot!u@host PRIVMSG Collector :You are now logged in\r\n");
            none(":SecondAuth!u@host PRIVMSG Collector :Authentication accepted\r\n");
            none(":AuthBot!u@host PRIVMSG Collector :password cat accepted\r\n");
            attempt->startupCommands_ = StartupCommands("PRIVMSG AuthBot :IDENTIFY    \nAUTHENTICATE +");
            const auto authBefore = direct.size();
            wire(":AuthBot!u@host PRIVMSG Collector :IDENTIFY is ordinary-empty-credential-marker\r\n");
            wire(":AuthBot!u@host PRIVMSG Collector :ordinary-plus+marker\r\n");
            check(direct.size() == authBefore + 2, "Empty credentials or SASL challenge marker became a secret filter");
            wire(":Unrelated!u@host PRIVMSG Collector :eligible-after-startup-marker\r\n");
            check(direct.back().peer_ == "Unrelated", "Unrelated DM was swallowed by startup filters");
            client->privmsg("FreshPeer", "outbound-private-wire-marker");
            check(socket->last_ == "PRIVMSG FreshPeer :outbound-private-wire-marker\r\n", "Private outbound wire changed"); socket->complete();
            check(client->messageForLog(IrcMessage("NOTICE", {"FreshPeer", "outbound-notice-marker"})).find("outbound-notice-marker") == std::string::npos,
                "Outgoing private NOTICE leaked");
            for(const auto *marker : {"folded-private-marker", "mapping-private-marker", "incoming-private-marker", "private-action-marker", "outgoing-private-marker", "batch-private-marker",
                "notice-private-marker", "server-private-marker", "bare-foreign-marker", "missing-host-marker", "mask-private-marker",
                "list-private-marker", "own-list-marker", "self-private-marker", "not-ours-private-marker", "nickserv-private-marker",
                "nickserv-own-marker", "unconfirmed-identity-marker", "only-server-secret", "credential-tag-marker", "nick-secret",
                "genuine-after-secret-marker", "startup-private-marker", "startup-notice-marker", "delayed-startup-reply-marker",
                "multi-recipient-reply-marker", "delayed-notice-reply-marker", "eligible-after-startup-marker", "outbound-private-wire-marker", "startup-sensitive-marker", "ordinary-before-auth-marker", "ordinary-after-auth-marker", "ordinary-empty-credential-marker", "ordinary-plus+marker", "back from vacation", "You are now logged in", "Authentication accepted", "password cat accepted"})
                check(logged.find(marker) == std::string::npos, "Private body/credential/startup data reached wire log");
            const auto shortBefore = direct.size();
            wire(":BriefNick PRIVMSG Collector :bare-foreign-marker\r\n");
            check(direct.size() == shortBefore + 1 && direct.back().peer_ == "BriefNick",
                "Valid short nickname prefix was dropped");
            none(":local PRIVMSG Collector :bare-server-marker\r\n");
            check(logged.find("bare-foreign-marker") == std::string::npos &&
                logged.find("bare-server-marker") == std::string::npos, "Short-prefix private text entered logs");
            client->quitReady_ = true; client->forceClose();
            std::cout << "PASS: peer classification, direction/attempt/labels, direct wire redaction and service/credential reflections with ordinary startup-recipient DMs\n";
            return 0;
        }
    };
}

int main()
{
    try { return SudaGureum::IrcClientTestAccess::run(); }
    catch(const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
