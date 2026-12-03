#include "Common.h"

#include "Archive.h"
#include "SudaGureum.h"
#include "User.h"

// Include the implementation once here so the test accessor can install a controlled transport
// in the private connection attempt. IrcSend excludes its separate translation unit.
#include "IrcClient.cpp"

namespace SudaGureum
{
    namespace
    {
        void check(bool condition, const char *message)
        {
            if(!condition) throw std::runtime_error(message);
        }

        class ControlledSocket : public SocketBase
        {
        public:
            asio::mutable_buffer readBuffer_;
            std::function<void(const std::error_code &, size_t)> readCallback_;
            std::function<void(const std::error_code &, size_t)> writeCallback_;
            std::string write_;
            size_t reads_ = 0;
            size_t writes_ = 0;
            size_t messageWrites_ = 0;
            size_t connects_ = 0;

            void asyncHandshakeAsServer(std::function<void(const std::error_code &)>) override {}
            void asyncConnect(asio::ip::tcp::resolver::results_type,
                std::function<void(const std::error_code &, asio::ip::tcp::endpoint)>) override { ++connects_; }
            void asyncReadSome(const asio::mutable_buffer &buffer,
                std::function<void(const std::error_code &, size_t)> callback) override
            {
                check(!readCallback_, "Two socket reads are outstanding");
                readBuffer_ = buffer; readCallback_ = std::move(callback); ++reads_;
            }
            void asyncWrite(const asio::const_buffer &buffer,
                std::function<void(const std::error_code &, size_t)> callback) override
            {
                check(!writeCallback_, "Two socket writes are outstanding");
                write_.assign(static_cast<const char *>(buffer.data()), buffer.size());
                if(write_.starts_with("PRIVMSG ")) ++messageWrites_;
                writeCallback_ = std::move(callback); ++writes_;
            }
            void asyncWrite(const asio::mutable_buffer &buffer,
                std::function<void(const std::error_code &, size_t)> callback) override
            {
                asyncWrite(asio::const_buffer(buffer), std::move(callback));
            }
            std::error_code close() override { return {}; }

            void receive(const std::string &data)
            {
                check(readCallback_ && data.size() <= readBuffer_.size(), "No room for controlled socket read");
                memcpy(readBuffer_.data(), data.data(), data.size());
                auto callback = std::move(readCallback_);
                callback({}, data.size());
            }
            void complete(const std::error_code &error = {}, bool shortWrite = false)
            {
                check(static_cast<bool>(writeCallback_), "No controlled socket write to complete");
                const auto length = write_.size();
                auto callback = std::move(writeCallback_);
                callback(error, shortWrite ? length - 1 : length);
            }
            void barrier()
            {
                check(write_.starts_with("PING :"), "Missing response barrier");
                const auto token = write_.substr(6, write_.size() - 8);
                complete();
                receive(":local PONG local :" + token + "\r\n");
            }
        };
    }

    struct IrcClientTestAccess
    {
        static void stopDuringResolve(IrcClientPool &pool)
        {
            auto client = pool.connect("localhost", 6667, "UTF-8", {"Collector"}, false, {}, {}).lock();
            auto attempt = client->attempt_;
            auto socket = std::make_shared<ControlledSocket>();
            attempt->socket_ = socket;
            // No event-loop dispatch yet. Model a successful lookup already queued when the web Stop is handled.
            asio::ip::tcp::resolver resolver(client->ioc_);
            auto endpoints = resolver.resolve("127.0.0.1", "6667", asio::ip::tcp::resolver::numeric_host);
            pool.disconnect(client);
            client->handleResolve(attempt, {}, std::move(endpoints));
            client->ioc_.poll();
            check(socket->connects_ == 0 && !client->attempt_ &&
                client->connectionInfo().state_ == IrcClient::ConnectionInfo::Stopped,
                "A DNS completion opened a connection after Stop");
            std::cout << "PASS: Stop retires an outstanding DNS lookup before a late successful result\n";
        }

        static void startupNoticeProtection(IrcClientPool &pool)
        {
            auto client = std::shared_ptr<IrcClient>(new IrcClient(pool, 990));
            auto attempt = std::make_shared<IrcClient::Attempt>(client->ioc_, nullptr, "localhost");
            auto socket = std::make_shared<ControlledSocket>();
            client->attempt_ = attempt; attempt->socket_ = socket;
            attempt->registered_ = true; attempt->welcomeServer_ = "local";
            client->closed_ = false; client->connected_ = true; client->nickname_ = "Collector";
            std::string startup;
            constexpr int count = 36;
            for(int i = 0; i < count; ++i) startup += "NOTICE Alice :hello\n";
            attempt->startupCommands_ = StartupCommands(startup);
            std::vector<std::string> senders;
            client->onNotice += [&](const auto &receipt) { senders.push_back(receipt.sender_); };
            client->read();
            client->writeStartupOrJoin();
            socket->receive(":Collector!u@h NOTICE Collector :hello\r\n"); // Before write completion.
            for(int i = 0; i < count; ++i)
            {
                check(socket->write_ == "NOTICE Alice :hello\r\n", "Startup NOTICE wire changed");
                const auto next = "Collector" + std::to_string(i);
                socket->receive(":" + client->nickname_ + "!u@h NICK :" + next + "\r\n");
                socket->complete();
            }
            check(attempt->noticeAliases_.size() == 32 && attempt->conservativeNoticeReceipts_ &&
                attempt->startupWritten_ == count && client->connectionInfo().state_ == IrcClient::ConnectionInfo::Connected,
                "Startup did not complete safely when the notice sender record filled");
            socket->receive(":Collector!u@h NOTICE Collector35 :hello\r\n"
                ":Collector!u@h NOTICE Collector35 :hello\r\n"
                ":Collector33!u@h NOTICE Collector35 :hello\r\n"
                ":Collector33 NOTICE Collector35 :hello\r\n"
                ":Collector!different@host NOTICE Collector35 :hello\r\n"
                ":Alice!other@host NOTICE Collector35 :hello\r\n");
            check(senders == std::vector<std::string>{"Collector", "Alice"} && socket->writes_ == count,
                "Own or unresolved NOTICE reached history, other user was lost, or receipt generated a reply");
            std::vector<IrcClient::WriteOutcome> outcomes;
            attempt->labelsEnabled_ = true;
            auto armChat = [&](const std::string &barrier)
            {
                auto write = std::make_shared<IrcClient::PendingWrite>();
                write->target_ = "Alice"; write->barrier_ = barrier; write->labeled_ = true;
                write->callback_ = [&](auto outcome, const auto &, const auto &) { outcomes.push_back(outcome); };
                client->awaitingResponse_ = std::move(write);
            };
            armChat("chat-one");
            socket->receive(":local 401 Collector35 Alice\r\n"
                "@label=chat-one :local ACK\r\n");
            armChat("chat-two");
            socket->receive(":local 401 Collector35 Alice\r\n"
                ":local PONG local :chat-two\r\n");
            check(outcomes == std::vector{IrcClient::WriteOutcome::Sent, IrcClient::WriteOutcome::Unknown},
                "A shared numeric overrode a verified ACK, or an unlabelled barrier guessed reply ownership");

            socket->receive(":Collector35!u@h CHGHOST changed newhost\r\n"
                ":Collector35!changed@newhost NICK :AfterHostChange\r\n"
                ":Collector33!u@h nOtIcE AfterHostChange :late untracked echo\r\n"
                ":Else!other@host NOTICE AfterHostChange :no independent proof after host change\r\n");
            check(senders.size() == 2 && attempt->noticeFallbackUserhost_.empty(),
                "A host change forgot the identity of an unrecorded startup sender");
            socket->readCallback_ = {};
            client->forceClose();

            client = std::shared_ptr<IrcClient>(new IrcClient(pool, 989));
            attempt = std::make_shared<IrcClient::Attempt>(client->ioc_, nullptr, "localhost");
            socket = std::make_shared<ControlledSocket>();
            client->attempt_ = attempt; attempt->socket_ = socket;
            attempt->registered_ = true; client->closed_ = false; client->nickname_ = "Collector";
            startup.clear();
            for(int i = 0; i < 65; ++i) startup += "NOTICE Peer" + std::to_string(i) + " :hello\n";
            attempt->startupCommands_ = StartupCommands(startup);
            client->writeStartupOrJoin();
            for(int i = 0; i < 64; ++i) socket->complete();
            check(socket->writes_ == 64 && !socket->writeCallback_ && attempt->noticeDestinations_.size() == 64,
                "Untrackable startup target reached IRC");
            client->ioc_.poll();
            check(!client->attempt_, "Startup did not stop after exhausting target protection");
            std::cout << "PASS: NOTICE startup alias/target bounds, early and late own echoes, proven nickname reuse\n";
        }

        static void startupNoticeAttribution(IrcClientPool &pool)
        {
            auto client = std::shared_ptr<IrcClient>(new IrcClient(pool, 985));
            auto attempt = std::make_shared<IrcClient::Attempt>(client->ioc_, nullptr, "localhost");
            auto socket = std::make_shared<ControlledSocket>();
            client->attempt_ = attempt; attempt->socket_ = socket;
            attempt->registered_ = true; attempt->labelsEnabled_ = true;
            client->closed_ = false; client->connected_ = true; client->nickname_ = "Collector[";
            attempt->startupCommands_ = StartupCommands("NOTICE Auth[ :AUTH startup-secret\nNOTICE #send :hello");
            std::vector<std::string> receipts;
            client->onNotice += [&](const auto &receipt) { receipts.push_back(receipt.text_); };
            client->read();
            client->writeStartupOrJoin();
            check(socket->write_ == "NOTICE Auth[ :AUTH startup-secret\r\n", "Missing credential-directed startup write");
            socket->complete();
            check(socket->write_ == "NOTICE #send :hello\r\n", "Missing channel startup write");
            socket->complete();
            socket->receive(":local 005 Collector[ CASEMAPPING=ascii :supported\r\n"
                ":Collector[!u@h CHGHOST user newhost\r\n"
                ":Collector[!user@newhost NICK :Renamed\r\n"
                ":Auth{!service@irc NOTICE Renamed :credential-service-ack\r\n"
                ":Collector{!u@h NOTICE Renamed :old identity\r\n"
                ":Collector{!user@newhost NOTICE Renamed :new identity before rename\r\n"
                ":Collector{!other@different NOTICE Renamed :proven reuse\r\n");
            check(receipts == std::vector<std::string>{"proven reuse"} && !attempt->conservativeNoticeReceipts_,
                "Service mapping or a verified self identity was lost below the protection cap");

            std::vector<IrcClient::WriteOutcome> outcomes;
            auto chat = std::make_shared<IrcClient::PendingWrite>();
            chat->target_ = "#send"; chat->barrier_ = "chat-label"; chat->labeled_ = true;
            chat->callback_ = [&](auto outcome, const auto &, const auto &) { outcomes.push_back(outcome); };
            client->awaitingResponse_ = chat;
            client->channels_["#send"].topicMembership_ = 1;
            check(client->part("#send", "leaving"), "Part did not enter the IRC write path");
            socket->complete();
            socket->receive("@label=chat-label :local 442 Renamed #send :chat refused\r\n");
            check(outcomes == std::vector{IrcClient::WriteOutcome::Failed} &&
                client->departingChannels_ == std::vector<std::string>{"#send"},
                "A labeled chat rejection also completed PART");
            socket->receive(":Renamed!user@newhost PART #send :confirmed\r\n");
            check(client->departingChannels_.empty(), "Self PART did not confirm departure");
            socket->readCallback_ = {};
            client->forceClose();
            std::cout << "PASS: NOTICE dispatch mapping, verified host changes, and labeled chat/PART ownership\n";
        }

        static void startupNoticeServiceCapacity(IrcClientPool &pool)
        {
            auto client = std::shared_ptr<IrcClient>(new IrcClient(pool, 983));
            auto attempt = std::make_shared<IrcClient::Attempt>(client->ioc_, nullptr, "localhost");
            auto socket = std::make_shared<ControlledSocket>();
            client->attempt_ = attempt; attempt->socket_ = socket;
            attempt->registered_ = true; client->closed_ = false;
            client->connected_ = true; client->nickname_ = "Collector";
            std::string startup;
            for(int i = 0; i < 65; ++i) startup += "PRIVMSG Auth[" + std::to_string(i) + " :AUTH startup-secret\n";
            attempt->startupCommands_ = StartupCommands(startup);
            client->read();
            client->writeStartupOrJoin();
            for(int i = 0; i < 65; ++i) socket->complete();
            check(socket->writes_ == 65 && attempt->noticeServicesSaturated_ &&
                client->connectionInfo().state_ == IrcClient::ConnectionInfo::Connected,
                "NOTICE receipt protection stopped a legacy PRIVMSG startup sequence");
            std::vector<std::string> receipts;
            client->onNotice += [&](const auto &receipt) { receipts.push_back(receipt.text_); };
            socket->receive(":local 005 Collector CASEMAPPING=ascii :supported\r\n"
                ":Auth{64!u@h NOTICE Collector :service acknowledgement without the token\r\n"
                ":Other!different@host NOTICE Collector :ordinary user\r\n");
            check(receipts == std::vector<std::string>{"ordinary user"},
                "Service capacity leaked a credential service acknowledgement or lost unrelated notices");
            socket->readCallback_ = {};
            client->forceClose();
            std::cout << "PASS: NOTICE service protection preserves legacy startup beyond capacity\n";
        }

        static void queuedControl(IrcClientPool &pool)
        {
            auto client = std::shared_ptr<IrcClient>(new IrcClient(pool, 998));
            client->attempt_ = std::make_shared<IrcClient::Attempt>(client->ioc_, nullptr, "localhost");
            auto socket = std::make_shared<ControlledSocket>(); client->attempt_->socket_ = socket;
            client->attempt_->registered_ = true; client->closed_ = false; client->nickname_ = "Collector";
            client->sendMessage(IrcMessage("PING", {"hold-control"}));
            auto scope = std::make_shared<IrcClient::ControlScope>();
            scope->attempt_ = client->attempt_->echoScope_; scope->command_ = "NICK"; scope->argument_ = "Queued";
            scope->accepted_ = Whois::Clock::now(); scope->valid_ = [] { return true; };
            std::string state;
            client->requestControl(scope, [&](std::string result) { state = result; });
            scope->current_ = false; socket->complete();
            check(state == "stale" && socket->writes_ == 1, "Retired queued control reached IRC");
            scope = std::make_shared<IrcClient::ControlScope>();
            scope->attempt_ = client->attempt_->echoScope_; scope->command_ = "NICK"; scope->argument_ = "OldAttempt";
            scope->accepted_ = Whois::Clock::now(); scope->valid_ = [] { return true; };
            client->requestControl(scope, [&](std::string result) { state = result; });
            check(socket->write_ == "NICK :OldAttempt\r\n" && state == "stale", "Control write unexpectedly confirmed");
            client->forceClose();
            check(state == "unavailable", "Attempt loss did not settle interactive control");
            std::cout << "PASS: queued interactive control scope revalidation and IRC-only attempt loss\n";
        }

        static void controlBarrier(IrcClientPool &pool)
        {
            auto client = std::shared_ptr<IrcClient>(new IrcClient(pool, 997));
            client->attempt_ = std::make_shared<IrcClient::Attempt>(client->ioc_, nullptr, "localhost");
            auto socket = std::make_shared<ControlledSocket>(); client->attempt_->socket_ = socket;
            client->attempt_->registered_ = true; client->closed_ = false; client->nickname_ = "Collector";
            client->sendMessage(IrcMessage("PING", {"held"}));
            auto stale = std::make_shared<IrcClient::PendingWrite>();
            stale->whois_ = std::make_shared<IrcClient::WhoisScope>();
            stale->whois_->current_ = false; client->bufferToWrite_.push_back(stale);
            auto scope = std::make_shared<IrcClient::ControlScope>();
            scope->attempt_ = client->attempt_->echoScope_; scope->command_ = "NICK"; scope->argument_ = "AfterBarrier";
            scope->accepted_ = Whois::Clock::now(); scope->valid_ = [] { return true; };
            client->requestControl(scope, [](const auto &) {});
            client->awaitingResponse_ = std::make_shared<IrcClient::PendingWrite>();
            client->awaitingResponse_->callback_ = [](auto, const auto &, const auto &) {};
            socket->complete();
            check(socket->writes_ == 1 && client->bufferToWrite_.size() == 1,
                "Rescan dispatched control past stale WHOIS inside a send response barrier");
            client->finishResponseWindow(false);
            check(socket->writes_ == 2 && socket->write_ == "NICK :AfterBarrier\r\n", "Response barrier did not release control");
            client->forceClose();
            std::cout << "PASS: stale WHOIS rescan retains the interactive control response barrier\n";
        }

        static void controlAttribution(IrcClientPool &pool)
        {
            auto client = std::shared_ptr<IrcClient>(new IrcClient(pool, 996));
            client->attempt_ = std::make_shared<IrcClient::Attempt>(client->ioc_, nullptr, "localhost");
            auto socket = std::make_shared<ControlledSocket>(); client->attempt_->socket_ = socket;
            auto attempt = client->attempt_;
            attempt->registered_ = true; client->closed_ = false; client->nickname_ = "Collector";
            std::string state;
            auto request = [&](std::string command, std::string argument)
            {
                auto scope = std::make_shared<IrcClient::ControlScope>();
                scope->attempt_ = attempt->echoScope_; scope->command_ = command; scope->argument_ = argument;
                scope->accepted_ = Whois::Clock::now(); scope->valid_ = [] { return true; }; state.clear();
                client->requestControl(scope, [&](std::string result) { state = result; });
            };
            attempt->startupCommands_ = StartupCommands("NICK Startup"); attempt->startupWritten_ = 1;
            request("NICK", "Fresh"); socket->complete();
            client->procMessage(IrcMessage("Collector!u@h", "NICK", {"Fresh"}));
            check(state == "confirmed", "An unrelated startup NICK disabled live confirmation");
            request("NICK", "Startup");
            check(state == "unconfirmed" && !socket->writeCallback_, "Ambiguous startup nickname reached IRC");
            attempt->startupCommands_ = StartupCommands(); attempt->startupWritten_ = 0;
            request("AWAY", "lunch"); socket->complete(); client->finishControl("unconfirmed");
            const auto writes = socket->writes_;
            request("AWAY", "dinner");
            check(state == "unconfirmed" && socket->writes_ == writes, "Indistinguishable away-set retry reached IRC");
            request("AWAY", ""); socket->complete();
            client->procMessage(IrcMessage("local", "301", {"Fresh", "Peer", "private-away-detail"}));
            client->procMessage(IrcMessage("local", "306", {"Fresh", "late set"}));
            client->procMessage(IrcMessage("local", "461", {"Fresh", "AWAY", "old shared error"}));
            client->procMessage(IrcMessage("local", "FAIL", {"AWAY", "REFUSED", "old shared refusal"}));
            check(state.empty(), "Private/late set/shared refusal completed the new away clear");
            client->procMessage(IrcMessage("local", "305", {"Fresh", "clear"}));
            check(state == "confirmed", "Timed-out away set disabled clear confirmation");
            client->procMessage(IrcMessage("Fresh!u@h", "NICK", {"Renamed"}));
            request("AWAY", "still ambiguous");
            check(state == "unconfirmed" && !socket->writeCallback_, "Own rename lost retired AWAY recipient evidence");
            attempt->retiredControls_.clear();
            request("AWAY", "again"); socket->complete();
            client->procMessage(IrcMessage("local", "FAIL", {"AWAY", "REFUSED", "explicit refusal"}));
            check(state == "refused", "Unique plain FAIL AWAY was not attributed");
            attempt->startupCommands_ = StartupCommands("AWAY startup"); attempt->startupWritten_ = 1;
            request("AWAY", ""); socket->complete();
            client->procMessage(IrcMessage("local", "305", {"Renamed", "clear"}));
            check(state == "confirmed", "Opposite startup AWAY disabled clear confirmation");
            attempt->startupCommands_ = StartupCommands("AWAY :"); attempt->startupWritten_ = 1;
            request("AWAY", "");
            check(state == "unconfirmed" && !socket->writeCallback_, "Explicit-empty startup AWAY was classified as set");
            attempt->startupCommands_ = StartupCommands(); attempt->startupWritten_ = 0;
            request("AWAY", "old clear"); socket->complete(); client->finishControl("unconfirmed");
            request("AWAY", ""); socket->complete();
            client->procMessage(IrcMessage("Renamed!u@h", "NICK", {"MovedDuringAway"}));
            client->procMessage(IrcMessage("local", "461", {"MovedDuringAway", "AWAY", "stale shared"}));
            client->procMessage(IrcMessage("local", "FAIL", {"AWAY", "REFUSED", "stale shared"}));
            check(state.empty(), "Mid-request rename detached active and retired AWAY recipients");
            client->procMessage(IrcMessage("local", "305", {"MovedDuringAway", "clear"}));
            check(state == "confirmed", "Mid-request rename disabled clear confirmation");
            attempt->retiredControls_.clear(); attempt->labelsEnabled_ = true;
            attempt->startupCommands_ = StartupCommands("NICK Startup"); attempt->startupWritten_ = 1;
            request("NICK", "Startup"); socket->complete();
            const auto label = attempt->controlLabel_;
            client->procMessage(IrcMessage("MovedDuringAway!u@h", "NICK", {"Startup"}));
            IrcMessage ack("local", "ACK", {}); ack.tags_["label"] = label; client->procMessage(ack);
            check(state.empty(), "Labeled ACK claimed an untagged delayed startup NICK");
            client->finishControl("unconfirmed"); attempt->retiredControls_.clear();
            request("NICK", "Startup"); socket->complete();
            IrcMessage confirmed("Startup!u@h", "NICK", {"Startup"});
            confirmed.tags_["label"] = attempt->controlLabel_; client->procMessage(confirmed);
            check(state == "confirmed", "Exact labeled own NICK was blocked by startup ambiguity");
            client->forceClose();
            std::cout << "PASS: targeted startup/retired controls, empty AWAY, mid-request nick and split label proof\n";
        }

        static void queuedChannelControl(IrcClientPool &pool)
        {
            auto client = std::shared_ptr<IrcClient>(new IrcClient(pool, 995));
            client->attempt_ = std::make_shared<IrcClient::Attempt>(client->ioc_, nullptr, "localhost");
            auto socket = std::make_shared<ControlledSocket>(); client->attempt_->socket_ = socket;
            client->attempt_->registered_ = true; client->closed_ = false; client->nickname_ = "Collector";
            auto &channel = client->channels_["#send"]; channel.topicMembership_ = 1;
            client->sendMessage(IrcMessage("PING", {"hold-channel"}));
            auto scope = std::make_shared<IrcClient::ControlScope>();
            scope->attempt_ = client->attempt_->echoScope_; scope->command_ = "TOPIC"; scope->argument_ = "old join";
            scope->channel_ = "#send"; scope->membership_ = 1;
            scope->accepted_ = Whois::Clock::now(); scope->valid_ = [] { return true; };
            std::string state;
            client->requestControl(scope, [&](std::string result) { state = result; });
            channel.topicMembership_ = 2; // A new join, even with no ready roster.
            socket->complete();
            check(state == "stale" && socket->writes_ == 1, "Old-join topic reached IRC");
            scope = std::make_shared<IrcClient::ControlScope>();
            scope->attempt_ = client->attempt_->echoScope_; scope->command_ = "TOPIC"; scope->argument_ = "";
            scope->channel_ = "#send"; scope->membership_ = 2;
            scope->accepted_ = Whois::Clock::now(); scope->valid_ = [] { return true; };
            client->requestControl(scope, [&](std::string result) { state = result; });
            check(socket->write_ == "TOPIC #send :\r\n", "Topic clear lost its empty trailing parameter");
            check(state == "stale", "A topic write fabricated confirmation");
            client->procMessage(IrcMessage("Collector!u@h", "TOPIC", {"#send", ""}));
            check(state == "confirmed", "A never-dispatched old scope blocked a fresh topic confirmation");
            client->forceClose();
        }

        static void channelControlFeedback(IrcClientPool &pool)
        {
            auto client = std::shared_ptr<IrcClient>(new IrcClient(pool, 996));
            client->attempt_ = std::make_shared<IrcClient::Attempt>(client->ioc_, nullptr, "localhost");
            auto socket = std::make_shared<ControlledSocket>(); client->attempt_->socket_ = socket;
            auto attempt = client->attempt_;
            attempt->registered_ = true; client->closed_ = false; client->nickname_ = "Collector";
            auto &channel = client->channels_["#send"]; channel.topicMembership_ = 1;
            attempt->startupCommands_ = StartupCommands("MODE #send +i");
            attempt->startupWritten_ = 1;
            auto scope = std::make_shared<IrcClient::ControlScope>();
            scope->attempt_ = attempt->echoScope_; scope->command_ = "TOPIC"; scope->argument_ = "new topic";
            scope->channel_ = "#send"; scope->membership_ = 1;
            scope->accepted_ = Whois::Clock::now(); scope->valid_ = [] { return true; };
            std::string state;
            client->requestControl(scope, [&](std::string result) { state = result; });
            client->procMessage(IrcMessage("local", "482", {"Collector", "#send", "startup or control"}));
            check(state.empty(), "Plain shared startup refusal was stolen by TOPIC");
            client->procMessage(IrcMessage("Collector!u@h", "TOPIC", {"#send", "new topic"}));
            check(state == "confirmed", "Unique TOPIC evidence did not complete the control");
            socket->complete();
            attempt->labelsEnabled_ = true;
            IrcMessage lateTopic("Collector!u@h", "TOPIC", {"#send", "late authoritative"});
            lateTopic.tags_["label"] = "control-retired";
            client->procMessage(lateTopic);
            check(channel.topic_ == "late authoritative", "Retired label swallowed an authoritative topic");

            channel.rosterState_ = "ready";
            IrcClient::Participant peer("Peer"); peer.token_ = "current-member";
            peer.roleModes_.set('v'); peer.roleModes_.set('o');
            channel.participants_.emplace(client->nicknameKey("Peer"), std::move(peer));
            scope = std::make_shared<IrcClient::ControlScope>();
            scope->attempt_ = attempt->echoScope_; scope->command_ = "MODE"; scope->argument_ = "-o";
            scope->channel_ = "#send"; scope->membership_ = 1; scope->nickname_ = "Peer"; scope->memberToken_ = "current-member";
            scope->mappingGeneration_ = client->mappingGeneration_;
            scope->accepted_ = Whois::Clock::now(); scope->valid_ = [] { return true; };
            state.clear();
            client->requestControl(scope, [&](std::string result) { state = result; });
            check(socket->write_.ends_with("MODE #send -o Peer\r\n"), "MODE argument order or framing changed");
            IrcMessage lateMode("Collector!u@h", "MODE", {"#send", "-v", "Peer"});
            lateMode.tags_["label"] = "control-retired";
            client->procMessage(lateMode);
            check(state.empty() && !channel.participants_.at(client->nicknameKey("Peer")).roleModes_.test('v'),
                "Retired MODE label settled the new request or lost authoritative state");
            IrcMessage ownMode("Collector!u@h", "MODE", {"#send", "-o", "Peer"});
            ownMode.tags_["label"] = attempt->controlLabel_;
            client->procMessage(ownMode);
            check(state == "confirmed", "Matching labelled MODE did not confirm");
            client->forceClose();
        }

        static void queuedRoleControl(IrcClientPool &pool)
        {
          for(const auto &command : {"MODE", "KICK"})
          {
            auto client = std::shared_ptr<IrcClient>(new IrcClient(pool, 994));
            client->attempt_ = std::make_shared<IrcClient::Attempt>(client->ioc_, nullptr, "localhost");
            auto socket = std::make_shared<ControlledSocket>(); client->attempt_->socket_ = socket;
            client->attempt_->registered_ = true; client->closed_ = false; client->nickname_ = "Collector";
            auto &channel = client->channels_["#send"]; channel.topicMembership_ = 1; channel.rosterState_ = "ready";
            IrcClient::Participant peer("Peer"); peer.token_ = "old-member";
            channel.participants_.emplace(client->nicknameKey("Peer"), std::move(peer));
            client->sendMessage(IrcMessage("PING", {"hold-role"}));
            auto scope = std::make_shared<IrcClient::ControlScope>();
            scope->attempt_ = client->attempt_->echoScope_; scope->command_ = command; scope->argument_ = std::string(command) == "MODE" ? "+o" : "reason";
            scope->channel_ = "#send"; scope->membership_ = 1; scope->nickname_ = "Peer"; scope->memberToken_ = "old-member";
            scope->mappingGeneration_ = client->mappingGeneration_; scope->accepted_ = Whois::Clock::now(); scope->valid_ = [] { return true; };
            std::string state;
            client->requestControl(scope, [&](std::string result) { state = result; });
            client->procMessage(IrcMessage("Peer!u@h", "NICK", {"Renamed"}));
            client->procMessage(IrcMessage("Peer!replacement@h", "JOIN", {"#send"}));
            socket->complete();
            check(state == "stale" && socket->writes_ == 1, "Queued member control reached a renamed or reused member");
            client->forceClose();
          }
        }

        static void memberControlReplyIdentity(IrcClientPool &pool)
        {
            size_t cases = 0;
            for(const std::string command : {"MODE", "KICK"})
            for(const std::string scenario : {"reused", "captured", "denied"})
            for(const std::string proof : {"plain", "label", "ack-before", "ack-after", "batch"})
            {
                if(scenario == "captured" && proof != "ack-after" && proof != "batch") continue;
                if(scenario == "denied" && proof != "plain" && proof != "label") continue;
                ++cases;
                auto client = std::shared_ptr<IrcClient>(new IrcClient(pool, 992));
                client->attempt_ = std::make_shared<IrcClient::Attempt>(client->ioc_, nullptr, "localhost");
                auto attempt = client->attempt_;
                auto socket = std::make_shared<ControlledSocket>(); attempt->socket_ = socket;
                attempt->registered_ = true; attempt->labelsEnabled_ = proof != "plain";
                client->closed_ = false; client->nickname_ = "Collector";
                auto &channel = client->channels_["#send"];
                channel.topicMembership_ = 1; channel.rosterState_ = "ready";
                IrcClient::Participant peer("Peer"); peer.token_ = "selected-member";
                client->changeParticipant("#send", channel, "Peer", std::move(peer));
                auto scope = std::make_shared<IrcClient::ControlScope>();
                scope->attempt_ = attempt->echoScope_; scope->command_ = command;
                scope->argument_ = command == "MODE" ? "+o" : "reason";
                scope->channel_ = "#send"; scope->membership_ = 1;
                scope->nickname_ = "Peer"; scope->memberToken_ = "selected-member";
                scope->mappingGeneration_ = client->mappingGeneration_; scope->accepted_ = Whois::Clock::now();
                scope->authorized_ = scope->valid_ = [] { return true; };
                std::string state;
                client->requestControl(scope, [&](std::string result) { state = result; });
                check(attempt->controlDispatched_ && socket->writes_ == 1 && state.empty(),
                    "Member reply test did not actually dispatch its control");
                socket->complete();
                const auto label = attempt->controlLabel_;
                auto labeled = [&](IrcMessage message)
                {
                    message.tags_["label"] = label; client->procMessage(message);
                };
                if(proof == "batch") labeled(IrcMessage("local", "BATCH", {"+member-proof", "labeled-response"}));
                if(proof == "ack-before") labeled(IrcMessage("local", "ACK", {}));
                check(state.empty(), "ACK without a member event completed the control");
                auto renameAndReuse = [&]
                {
                    client->procMessage(IrcMessage("Peer!old@host", "NICK", {"Renamed"}));
                    client->procMessage(IrcMessage("Peer!replacement@host", "JOIN", {"#send"}));
                    check(channel.participants_.at(client->nicknameKey("Peer")).token_ != scope->memberToken_,
                        "Replacement fixture retained the selected token");
                };
                auto fence = [&]
                {
                    client->procMessage(IrcMessage("PING", {"member-reply-fence"}));
                    check(socket->write_ == "PONG :member-reply-fence\r\n", "Native reply fence was not written");
                    socket->complete();
                };
                if(scenario == "reused") renameAndReuse();
                if(scenario == "denied") client->procMessage(IrcMessage("Peer!old@host", "PART", {"#send"}));
                fence();
                if(scenario == "denied")
                {
                    IrcMessage denial("local", "441", {"Collector", "Peer", "#send", "Target departed"});
                    if(proof == "label") labeled(denial); else client->procMessage(denial);
                    check(state == "refused", "Member departure hid an attributable denial after PING");
                }
                else
                {
                    IrcMessage event("Collector!u@h", command, command == "MODE" ?
                        std::vector<std::string>{"#send", "+o", "Peer"} : std::vector<std::string>{"#send", "Peer", "reason"});
                    if(proof == "label") labeled(event); else client->procMessage(event);
                    if(scenario == "reused")
                    {
                        check(state == "stale" && !attempt->controlOwnEvent_ && !scope->terminal_,
                            "A first positive event for a replacement member confirmed the original selection");
                        check(channel.participants_.contains(client->nicknameKey("Renamed")) &&
                            !channel.participants_.at(client->nicknameKey("Renamed")).roleModes_.test('o'),
                            "A replacement event changed the renamed member's roles");
                        if(command == "MODE")
                            check(channel.participants_.at(client->nicknameKey("Peer")).roleModes_.test('o'),
                                "Rejected correlation swallowed authoritative MODE for the replacement");
                        else check(!channel.participants_.contains(client->nicknameKey("Peer")),
                            "Rejected correlation swallowed authoritative KICK for the replacement");
                    }
                    else
                    {
                        check(state.empty() && attempt->controlOwnEvent_, "Original member event was not captured before proof");
                        if(command == "MODE") renameAndReuse();
                        else client->procMessage(IrcMessage("Peer!replacement@host", "JOIN", {"#send"}));
                        fence();
                    }
                    if(proof == "ack-after") labeled(IrcMessage("local", "ACK", {}));
                    if(proof == "batch") client->procMessage(IrcMessage("local", "BATCH", {"-member-proof"}));
                    check(state == (scenario == "reused" ? "stale" : "confirmed"),
                        "Delayed proof lost captured member evidence or confirmed replacement evidence");
                    if(scenario == "captured") check(channel.participants_.contains(client->nicknameKey("Peer")) &&
                        !channel.participants_.at(client->nicknameKey("Peer")).roleModes_.test('o'),
                        "Delayed proof applied the original action to a replacement member");
                }
                client->forceClose();
            }
            check(cases == 18, "Member reply identity coverage changed");
            std::cout << "PASS: first member evidence retains identity; captured proof and departed denials survive (18 cases)\n";
        }

        static void controlRoleKnowledge(IrcClientPool &pool)
        {
            auto client = std::shared_ptr<IrcClient>(new IrcClient(pool, 993));
            client->attempt_ = std::make_shared<IrcClient::Attempt>(client->ioc_, nullptr, "localhost");
            auto socket = std::make_shared<ControlledSocket>(); client->attempt_->socket_ = socket;
            client->attempt_->registered_ = true; client->closed_ = false; client->nickname_ = "Collector";
            auto member = client->parseParticipant("@Peer");
            check(member.roleModes_.test('o') && !member.knownRoles_.test('v'),
                "Highest prefix invented knowledge of a lower absent role");
            client->attempt_->multiPrefixEnabled_ = true;
            check(client->parseParticipant("@Peer").knownRoles_.test('v'), "Complete NAMES omitted negative role knowledge");
            client->attempt_->multiPrefixEnabled_ = false;
            auto &channel = client->channels_["#send"]; channel.topicMembership_ = 1; channel.rosterState_ = "ready";
            member.token_ = "role-knowledge"; channel.participants_.emplace(client->nicknameKey("Peer"), std::move(member));
            std::string state;
            auto request = [&](const std::string &mode)
            {
                auto scope = std::make_shared<IrcClient::ControlScope>();
                scope->attempt_ = client->attempt_->echoScope_; scope->command_ = "MODE"; scope->argument_ = mode;
                scope->channel_ = "#send"; scope->membership_ = 1; scope->nickname_ = "Peer"; scope->memberToken_ = "role-knowledge";
                scope->mappingGeneration_ = client->mappingGeneration_; scope->accepted_ = Whois::Clock::now(); scope->valid_ = [] { return true; };
                state.clear(); client->requestControl(scope, [&](std::string result) { state = result; });
            };
            request("+o");
            check(state == "unchanged" && socket->writes_ == 0 && client->attempt_->retiredControls_.empty(),
                "Known operator no-op wrote or retired a control");
            request("-v"); check(state.empty() && socket->writes_ == 1, "Unknown lower absence was treated as a no-op");
            socket->complete();
            auto chat = std::make_shared<IrcClient::PendingWrite>();
            chat->attempt_ = client->attempt_; chat->line_ = "PRIVMSG #send :queued\r\n"; chat->target_ = "#send";
            chat->callback_ = [](auto, const auto &, const auto &) {};
            chat->started_ = [](const auto &, auto, const auto &) { return true; };
            client->bufferToWrite_.push_back(chat); client->write();
            check(socket->writes_ == 1, "Plain chat crossed an unresolved channel control");
            client->procMessage(IrcMessage("Collector!u@h", "MODE", {"#send", "-v", "Peer"}));
            check(state == "confirmed", "Explicit MODE did not confirm negative role knowledge");
            client->ioc_.restart(); client->ioc_.poll();
            check(socket->writes_ == 2 && socket->write_ == "PRIVMSG #send :queued\r\n", "Completed control did not release queued chat");
            client->forceClose();
        }

        static int run()
        {
            check(validChannelTypes("") && validChannelTypes("#&!+~"), "Accept usable channel prefixes and the explicit empty set");
            check(!validChannelTypes("#,") && !validChannelTypes("#:") && !validChannelTypes("# ") &&
                !validChannelTypes("#\x7f") && !validChannelTypes("#\xc3\xa9"), "Reject unusable channel prefixes");
            for(unsigned int byte = 128; byte <= 255; ++byte)
            {
                const auto prefix = static_cast<char>(byte);
                check(!validChannelTypes({&prefix, 1}), "Only ASCII prefix bytes may reach channel type serialization");
            }
            std::cout << "PASS: channel type validation accepts only representable IRC prefixes\n";
            IrcClientPool pool;
            stopDuringResolve(pool);
            startupNoticeProtection(pool);
            startupNoticeAttribution(pool);
            startupNoticeServiceCapacity(pool);
            queuedControl(pool);
            controlBarrier(pool);
            controlAttribution(pool);
            queuedChannelControl(pool);
            channelControlFeedback(pool);
            queuedRoleControl(pool);
            memberControlReplyIdentity(pool);
            controlRoleKnowledge(pool);
            check(!Submission::validText("#send", "\x01" "ACTION body\x01") &&
                Submission::validAction("#send", std::string(486, 'a')) &&
                !Submission::validAction("#send", std::string(487, 'a')) &&
                !Submission::validAction("#send", "bad\x01"), "Typed ACTION validation or byte boundary changed");
            {
                auto client = std::shared_ptr<IrcClient>(new IrcClient(pool, 999));
                client->attempt_ = std::make_shared<IrcClient::Attempt>(client->ioc_, nullptr, "localhost");
                client->attempt_->socket_ = std::make_shared<ControlledSocket>();
                client->attempt_->registered_ = true;
                client->closed_ = false; client->nickname_ = "Collector";
                auto &channel = client->channels_["#deadline"];
                channel.topicMembership_ = 1;
                client->beginRoster("#deadline", channel);
                channel.rosterExpires_ = std::chrono::steady_clock::now() - std::chrono::seconds(1);
                client->procMessage(IrcMessage("local", "366", {"Collector", "#deadline", "end"}));
                check(channel.rosterState_ == "unavailable" && channel.participants_.empty(),
                    "A delayed timer allowed late NAMES completion");
                client->beginRoster("#deadline", channel);
                channel.rosterExpires_ = std::chrono::steady_clock::now() - std::chrono::seconds(1);
                client->procMessage(IrcMessage("local", "353", {"Collector", "=", "#deadline", "Late"}));
                check(channel.rosterState_ == "unavailable" && channel.participants_.empty(),
                    "A delayed timer allowed a late NAMES chunk");
                client->beginRoster("#deadline", channel);
                const auto assembly = channel.rosterAssembly_;
                client->procMessage(IrcMessage("local", "353", {"Collector", "=", "#deadline", "A C"}));
                client->procMessage(IrcMessage("A!u@h", "NICK", {"B"}));
                client->procMessage(IrcMessage("C!u@h", "NICK", {"A"}));
                client->procMessage(IrcMessage("local", "353", {"Collector", "=", "#deadline", "B A"}));
                client->procMessage(IrcMessage("local", "366", {"Collector", "#deadline", "end"}));
                check(channel.rosterState_ == "loading" && channel.rosterAssembly_ > assembly,
                    "Ambiguous nickname reuse did not start a fresh assembly");
                client->procMessage(IrcMessage("local", "353", {"Collector", "=", "#deadline", "B A"}));
                client->procMessage(IrcMessage("local", "366", {"Collector", "#deadline", "end"}));
                check(channel.participants_.size() == 3, "Resynchronization lost a reused nickname");
                size_t publications = 0;
                client->onChannelRoster += [&](const auto &) { ++publications; };
                client->procMessage(IrcMessage("Absent!u@h", "QUIT", {"bye"}));
                client->procMessage(IrcMessage("Absent!u@h", "NICK", {"Other"}));
                check(publications == 0, "Unrelated changes copied an unchanged roster");
                client->procMessage(IrcMessage("B!u@h", "NICK", {"Renamed"}));
                check(publications == 1 && channel.participants_.size() == 3,
                    "Rename published an intermediate count or duplicate snapshot");
                client->beginRoster("#deadline", channel);
                client->procMessage(IrcMessage("local", "353", {"Collector", "=", "#deadline", "A"}));
                client->procMessage(IrcMessage("A!u@h", "PART", {"#deadline"}));
                client->procMessage(IrcMessage("B!u@h", "NICK", {"A"}));
                client->procMessage(IrcMessage("local", "353", {"Collector", "=", "#deadline", "A"}));
                client->procMessage(IrcMessage("local", "366", {"Collector", "#deadline", "end"}));
                check(channel.rosterState_ == "loading", "PART followed by nickname reuse did not resynchronize");
                client->procMessage(IrcMessage("local", "353", {"Collector", "=", "#deadline", "A"}));
                client->procMessage(IrcMessage("local", "366", {"Collector", "#deadline", "end"}));
                check(channel.participants_.size() == 2, "PART followed by nickname reuse lost the current identity");
                client->beginRoster("#deadline", channel);
                client->leaveChannel("#deadline");
                for(size_t rejoin = 0; rejoin < 3; ++rejoin)
                {
                    auto &replacement = client->channels_["#deadline"];
                    replacement.topicMembership_ = rejoin + 2;
                    client->beginRoster("#deadline", replacement);
                    client->procMessage(IrcMessage("local", "366", {"Collector", "#deadline", "old end"}));
                    check(replacement.rosterState_ == "unavailable", "A retired overlapping stream became attributable");
                    client->leaveChannel("#deadline");
                }
                client->serverOptions_.insert_or_assign("CASEMAPPING", "ascii");
                for(const auto *name : {"#scope[", "#scope{"})
                {
                    auto &scope = client->channels_[name]; scope.topicMembership_ = ++client->nextTopicMembership_;
                    client->beginRoster(name, scope);
                }
                client->serverOptions_.insert_or_assign("CASEMAPPING", "rfc1459"); client->remapRosters();
                client->procMessage(IrcMessage("local", "366", {"Collector", "#scope{", "ambiguous end"}));
                check(client->channels_.at("#scope[").namesPending_ && client->channels_.at("#scope{").namesPending_,
                    "Ambiguous 366 ended another channel's NAMES stream");
                client->serverOptions_.insert_or_assign("CASEMAPPING", "ascii"); client->remapRosters();
                check(client->channels_.at("#scope[").rosterState_ == "unavailable" &&
                    client->channels_.at("#scope{").rosterState_ == "unavailable", "Mapping restoration overlapped an unretired stream");
                client->setNicknamePrefixes("(Yov)!@+");
                auto &atomicRoles = client->channels_["#atomic-roles"];
                atomicRoles.topicMembership_ = ++client->nextTopicMembership_;
                client->beginRoster("#atomic-roles", atomicRoles);
                client->procMessage(IrcMessage("local", "353", {"Collector", "=", "#atomic-roles", "@Role"}));
                client->procMessage(IrcMessage("local", "366", {"Collector", "#atomic-roles", "end"}));
                publications = 0;
                client->procMessage(IrcMessage("op!u@h", "MODE", {"#atomic-roles", "-o+Y", "Role", "Role"}));
                check(publications == 1 && atomicRoles.participants_.at("role").roleModes_.test('Y') &&
                    !atomicRoles.participants_.at("role").roleModes_.test('o'),
                    "One MODE exposed intermediate role snapshots");

                // Role deltas and membership overrides share the byte budget even
                // when almost all identities have not arrived in NAMES yet.
                client->setNicknamePrefixes("(Y)!");
                auto &roleBounds = client->channels_["#role-bounds"];
                roleBounds.topicMembership_ = ++client->nextTopicMembership_;
                client->beginRoster("#role-bounds", roleBounds);
                const std::string bufferedNick = "Buffered" + std::string(240, 'x');
                for(size_t i = 0; i < 20000; ++i)
                    if(i % 2)
                        client->changeParticipant("#role-bounds", roleBounds, bufferedNick, IrcClient::Participant(bufferedNick));
                    else
                        client->changeParticipantRole("#role-bounds", roleBounds, bufferedNick, 'Y', true);
                check(roleBounds.rosterState_ == "unavailable" && roleBounds.participants_.empty() &&
                    roleBounds.rosterChanges_.empty() && roleBounds.rosterBytes_ == 0,
                    "Buffered roles and membership changes exceeded the roster byte bound");
                auto &nickBounds = client->channels_["#nick-bounds"];
                nickBounds.topicMembership_ = ++client->nextTopicMembership_;
                client->beginRoster("#nick-bounds", nickBounds);
                for(size_t i = 0; i < 20000 && nickBounds.rosterState_ == "loading"; ++i)
                {
                    const auto nick = std::string(220, 'x') + std::to_string(i);
                    if(client->trackRosterNickname("#nick-bounds", nickBounds, nick, true))
                        client->trackRosterNickname("#nick-bounds", nickBounds, "new" + nick, true);
                }
                check(nickBounds.rosterState_ == "unavailable" && nickBounds.rosterRenames_.empty() &&
                    nickBounds.rosterIdentities_.empty() && nickBounds.rosterBytes_ == 0,
                    "Deferred rename indexes exceeded the roster budget or retained partial data");
                // Near the byte ceiling, discarded rename/evidence indexes no
                // longer consume budget while the still-live changes replay.
                auto &nickReplay = client->channels_["#nick-replay"];
                nickReplay.topicMembership_ = ++client->nextTopicMembership_;
                client->beginRoster("#nick-replay", nickReplay);
                const auto joinedNick = "Joined" + std::string(470, 'z');
                client->changeParticipant("#nick-replay", nickReplay, joinedNick, IrcClient::Participant(joinedNick));
                for(size_t i = 0; nickReplay.rosterBytes_ + 1024 < 8 * 1024 * 1024; ++i)
                {
                    const auto nick = std::string(220, 'x') + std::to_string(i);
                    if(client->trackRosterNickname("#nick-replay", nickReplay, nick, true))
                        client->trackRosterNickname("#nick-replay", nickReplay, "new" + nick, true);
                    check(nickReplay.rosterState_ == "loading", "Near-limit assembly exceeded its budget before replay");
                }
                check(!nickReplay.resyncRoster_, "Unrelated rename indexes affected the boundary fixture");
                client->procMessage(IrcMessage("local", "366", {"Collector", "#nick-replay", "end"}));
                check(nickReplay.rosterState_ == "ready" && nickReplay.participants_.size() == 2 &&
                    nickReplay.participants_.contains(client->nicknameKey(joinedNick)) && nickReplay.rosterRenames_.empty() &&
                    nickReplay.rosterIdentities_.empty(), "Freed assembly indexes incorrectly exhausted the JOIN replay budget");
                client->forceClose();
                client->ioc_.restart(); client->ioc_.poll();
                std::cout << "PASS: worker-delayed NAMES deadlines, nickname reuse resync, atomic rename, no-op changes and sticky stream retirement\n";
            }
            auto client = std::shared_ptr<IrcClient>(new IrcClient(pool, 1));
            UserServerInfo profile;
            profile.name_ = "server"; profile.displayName_ = "Fixture";
            profile.host_ = "127.0.0.1"; profile.port_ = 1; profile.encoding_ = "UTF-8";
            profile.nicknames_ = {"Collector"}; profile.channels_ = {"#send"};
            UserServerInfoSet profiles; profiles.insert(profile);
            User user("test", pool, profiles);
            const auto conversation = user.servers().begin()->catalog_.channels_.front().id_;
            auto &archive = user.archive();
            archive.recoverSubmissions();
            std::vector<std::string> events;
            client->onChannelMessage += [&](const IrcClient::ChannelMessageArgs &args)
            {
                events.push_back(args.message_);
                if(args.ownIdentity_ && archive.reconcileEcho("server", conversation, args.attempt_, args.message_, {args.labeled_, args.attempt_, args.echoChannelId_, args.echoSubmission_}).matched_)
                    return;
                archive.insert("server", conversation, {std::chrono::system_clock::now(), args.nickname_, LogLine::PRIVMSG, args.message_});
            };
            auto install = [&]()
            {
                auto socket = std::make_shared<ControlledSocket>();
                client->attempt_ = std::make_shared<IrcClient::Attempt>(client->ioc_, nullptr, "localhost");
                client->attempt_->socket_ = socket;
                client->attempt_->registered_ = true;
                client->closed_ = false; client->connected_ = true; client->inWrite_ = false;
                client->nickname_ = "Collector"; client->channels_.clear(); client->channels_.emplace("#send", IrcClient::Channel{});
                client->read();
                return socket;
            };
            // Deliver an already queued successful read after a replacement with the same nick and account.
            auto startIdentification = [&]()
            {
                auto socket = install();
                client->attempt_->registered_ = false;
                client->attempt_->nickServ_ = {"Account", "fixture-password"};
                socket->receive(":local 001 Collector :Welcome\r\n");
                check(socket->write_.starts_with("PRIVMSG NickServ :IDENTIFY "), "Missing identification request");
                socket->complete();
                return socket;
            };
            auto previousLogin = startIdentification();
            client->forceClose();
            auto nextLogin = startIdentification();
            const auto success = ":local 900 Collector Collector!u@host Account :Logged in\r\n";
            previousLogin->receive(success);
            client->ioc_.restart(); client->ioc_.poll();
            check(client->connectionInfo().state_ == IrcClient::ConnectionInfo::Connecting,
                "A late NickServ reply or canceled timeout affected the replacement");
            nextLogin->receive(success);
            check(client->connectionInfo().state_ == IrcClient::ConnectionInfo::Connected,
                "The replacement did not accept its own confirmation");
            client->forceClose();
            nextLogin->readCallback_ = {};
            std::cout << "PASS: only the current attempt can confirm NickServ identification\n";

            auto startCommands = [&]()
            {
                auto socket = install();
                client->attempt_->registered_ = false;
                client->attempt_->startupCommands_ = StartupCommands("MODE Collector +i\nAWAY :at lunch");
                socket->receive(":local 001 Collector :Welcome\r\n");
                check(socket->write_ == "MODE Collector +i\r\n", "First startup command was not alone on the wire");
                return socket;
            };
            for(bool stop : {false, true})
            {
                auto interrupted = startCommands();
                if(stop) pool.disconnect(client);
                else interrupted->receive("ERROR :fixture disconnect\r\n");
                check(client->closed_, "Startup connection is still open");
                client->quitReady_ = false;
                auto resumed = startCommands();
                interrupted->complete();
                check(interrupted->writes_ == 1 && resumed->writes_ == 1, "Stale completion advanced a startup list");
                resumed->complete();
                check(resumed->write_ == "AWAY :at lunch\r\n", "Replacement lost the second startup command");
                resumed->complete();
                client->forceClose();
                interrupted->readCallback_ = {}; resumed->readCallback_ = {};
            }
            std::cout << "PASS: Stop and disconnect discard outstanding startup commands across reconnects\n";

            int nextId = 0;
            auto submit = [&](const std::string &text)
            {
                const auto id = std::to_string(++nextId);
                archive.reserveSubmission("server", conversation, id, text);
                client->submitChannelMessage("#send", text,
                    [&, id](const std::string &attempt, int64_t order, const std::string &nickname)
                    {
                        archive.prepareSubmissionEcho("server", conversation, id, attempt, order, nickname); return true;
                    },
                    [&, id](IrcClient::WriteOutcome outcome, const std::string &nickname, const std::string &error)
                    {
                        if(outcome != IrcClient::WriteOutcome::Sent)
                            events.push_back(outcome == IrcClient::WriteOutcome::Written ? "sent" :
                                outcome == IrcClient::WriteOutcome::Unknown ? "unknown" : "failed");
                        archive.finishSubmission("server", conversation, id,
                            outcome == IrcClient::WriteOutcome::Written ? Submission::AwaitingFeedback :
                            outcome == IrcClient::WriteOutcome::Sent ? Submission::Sent :
                            outcome == IrcClient::WriteOutcome::Unknown ? Submission::Unknown : Submission::Failed, nickname, error);
                    });
                client->ioc_.restart(); client->ioc_.poll();
                return id;
            };
            auto socket = install();
            submit("A");
            socket->receive(":Collector!test@host PRIVMSG #send :A\r\n:Peer!test@host PRIVMSG #send :B\r\n");
            check(events.empty() && socket->reads_ == 1, "Incoming frames escaped an unfinished write or started another read");
            socket->complete();
            check(events == std::vector<std::string>{"sent", "A", "B"}, "Early echo/peer frames did not follow write completion");
            auto records = archive.readRecentMessages("server", conversation, 100);
            check(records.size() == 2 && records[0].message_ == "A" && records[1].message_ == "B", "Early echo duplicated or reordered A/B");
            socket->barrier();
            events.clear();
            submit("C");
            socket->receive(":Collector PRIVMSG #send :C\r\n:Peer PRIVMSG #send :D\r\nPING :received-before-failure\r\n");
            socket->complete({}, true);
            check(events == std::vector<std::string>{"unknown", "C", "D"}, "Short write discarded already-received frames");
            check(socket->messageWrites_ == 2 && client->closed_, "Failed socket started another write");
            records = archive.readRecentMessages("server", conversation, 100);
            check(records.size() == 4 && records[2].message_ == "C" && records[3].message_ == "D", "Echo did not resolve unknown before peer history");
            socket->readCallback_ = {}; socket->writeCallback_ = {};

            socket = install(); events.clear();
            auto obsolete = submit("E");
            auto staleCallback = std::move(socket->writeCallback_);
            const auto staleSize = socket->write_.size();
            client->forceClose();
            socket->readCallback_ = {};
            auto replacement = install();
            auto current = submit("F");
            const auto currentWrite = client->activeWrite_;
            staleCallback({}, staleSize);
            check(client->activeWrite_ == currentWrite && archive.submission("server", conversation, current)->state_ == Submission::Pending,
                "Old completion claimed the new attempt");
            replacement->receive(":Collector NICK :Renamed\r\n:Renamed PRIVMSG #send :F\r\n:Collector PRIVMSG #send :F\r\n");
            replacement->complete();
            records = archive.readRecentMessages("server", conversation, 100);
            check(records.size() == 6 && records[4].nickname_ == "Collector" && records[4].message_ == "F" &&
                records[5].nickname_ == "Collector" && records[5].message_ == "F", "Early nickname change or old nickname reuse lost a message");
            check(archive.submission("server", conversation, obsolete)->state_ == Submission::Unknown, "Stale completion changed an unknown outcome");
            client->forceClose(); replacement->readCallback_ = {}; replacement->writeCallback_ = {};
            socket = install(); events.clear();
            submit("before membership loss");
            const auto queued = submit("queued before membership loss");
            socket->receive(":Collector!test@host PART #send :removed\r\n");
            socket->complete();
            socket->barrier();
            check(events == std::vector<std::string>{"sent", "failed"} && socket->messageWrites_ == 1 &&
                archive.submission("server", conversation, queued)->state_ == Submission::Failed,
                "A queued submission wrote after confirmed membership was lost");
            client->forceClose(); socket->readCallback_ = {}; socket->writeCallback_ = {};
            std::cout << "PASS: controlled early echo/read completion, ordered A/B, bounded read pause, short-write buffered frames, stale callbacks, nickname reuse and queued membership loss\n";
            return 0;
        }
    };
}

int NATIVE_MAIN_NAME(int argc, native_char_t **argv)
{
    if(argc != 1 || std::filesystem::exists("Data/Archive.db"))
    {
        std::cerr << "Run in a fresh temporary directory using stage1_transport.py\n";
        return 1;
    }
    try
    {
        return SudaGureum::IrcClientTestAccess::run();
    }
    catch(const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
