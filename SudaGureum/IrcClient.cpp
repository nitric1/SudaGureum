#include "Common.h"

#include "IrcClient.h"

#include "AsioHelper.h"
#include "Configure.h"
#include "Default.h"
#include "Log.h"
#include "Socket.h"
#include "Utility.h"

namespace SudaGureum
{
    namespace
    {
        bool joinRefusal(const IrcMessage &message)
        {
            const auto &command = message.command_;
            return command == "403" || command == "405" || command == "437" || command == "471" ||
                command == "473" || command == "474" || command == "475" || command == "476" ||
                command == "477" || command == "479" || command == "489" ||
                (command == "FAIL" && !message.params_.empty() && message.params_[0] == "JOIN");
        }

        constexpr size_t NoticeAliasLimit = 32;

        std::string_view noticeUserhost(std::string_view prefix)
        {
            const auto bang = prefix.find('!'), at = prefix.find('@');
            if(bang == prefix.npos || at == prefix.npos || at <= bang + 1 || at + 1 == prefix.size() ||
                prefix.find('!', bang + 1) != prefix.npos || prefix.find('@', at + 1) != prefix.npos ||
                std::ranges::any_of(prefix, [](unsigned char c) { return c <= ' ' || c == 127; })) return {};
            try { decodeUtf8(std::string(prefix)); } catch(const std::exception &) { return {}; }
            return prefix.substr(bang);
        }

        bool validNoticeText(const std::string &body)
        {
            if(body.empty() || body.find_first_of(std::string_view("\0\r\n\x01", 4)) != body.npos) return false;
            try { decodeUtf8(body); } catch(const std::exception &) { return false; }
            return true;
        }

        std::string_view startupNoticeCredential(std::string_view body)
        {
            const auto start = body.find_first_not_of(' ');
            if(start == body.npos) return {};
            body.remove_prefix(start);
            const auto separator = body.find(' ');
            if(separator == body.npos) return {};
            const auto verb = body.substr(0, separator);
            if(!boost::iequals(verb, "IDENTIFY") && !boost::iequals(verb, "AUTH") && !boost::iequals(verb, "LOGIN") &&
                !boost::iequals(verb, "PASS") && !boost::iequals(verb, "AUTHENTICATE")) return {};
            const auto last = body.find_last_not_of(' ');
            if(last <= separator) return {};
            const auto field = body.find_last_of(' ', last);
            const auto credential = body.substr(field + 1, last - field);
            return boost::iequals(verb, "AUTHENTICATE") && (credential == "+" || credential == "*") ?
                std::string_view{} : credential;
        }

        std::string feedbackTarget(const IrcMessage &message)
        {
            const bool numeric = (message.command_.size() == 3 && message.command_[0] >= '4' && message.command_[0] <= '5') ||
                message.command_ == "716";
            if(!numeric && message.command_ != "FAIL") return {};
            const size_t targetIndex = message.command_ == "FAIL" ? 2 : 1;
            // A final description is free-form text, even when it looks exactly like a channel name.
            return message.params_.size() > targetIndex + 1 ? message.params_[targetIndex] : std::string{};
        }

        std::string compactHex(const std::string &hex)
        {
            std::array<uint8_t, 16> bytes{};
            if(hex.size() != bytes.size() * 2) return {};
            for(size_t i = 0; i < bytes.size(); ++i)
            {
                unsigned int byte = 0;
                const auto parsed = std::from_chars(hex.data() + i * 2, hex.data() + i * 2 + 2, byte, 16);
                if(parsed.ec != std::errc{} || parsed.ptr != hex.data() + i * 2 + 2) return {};
                bytes[i] = static_cast<uint8_t>(byte);
            }
            auto result = encodeBase64(bytes).substr(0, 22);
            std::replace(result.begin(), result.end(), '+', '-');
            std::replace(result.begin(), result.end(), '/', '_');
            return result;
        }

        std::string expandHex(std::string compact)
        {
            if(compact.size() != 22 || !std::ranges::all_of(compact, [](unsigned char c)
                { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '-' || c == '_'; })) return {};
            const auto original = compact;
            std::replace(compact.begin(), compact.end(), '-', '+');
            std::replace(compact.begin(), compact.end(), '_', '/');
            const auto bytes = decodeBase64(compact + "==");
            std::string hex;
            for(auto byte : bytes) hex += std::format("{:02x}", byte);
            return compactHex(hex) == original ? hex : std::string{};
        }

        void print(const std::wstring &wstr)
        {
#ifdef _WIN32
            size_t len = static_cast<size_t>(WideCharToMultiByte(CP_ACP, 0, wstr.c_str(), -1, nullptr, 0, nullptr, nullptr));
            std::vector<char> buf(len);
            WideCharToMultiByte(CP_ACP, 0, wstr.c_str(), -1, buf.data(), static_cast<int>(len), nullptr, nullptr);
            std::cout << buf.data();
#else
            std::cout << boost::locale::conv::from_utf(wstr, std::locale());
#endif
        }

        std::string encodeMessage(const IrcMessage &message)
        {
            std::string line;

            if(!message.prefix_.empty())
            {
                line = ":";
                line += message.prefix_;
                line += " ";
            }

            line += message.command_;

            if(!message.params_.empty())
            {
                for(auto it = message.params_.begin(); it != message.params_.end() - 1; ++ it)
                {
                    line += " ";
                    line += *it;
                }

                line += " :";
                line += message.params_.back();
            }

            return line;
        }

        constexpr bool validChannelNameByte(unsigned char byte)
        {
            return byte > 32 && byte != 127 && byte != ',' && byte != ':';
        }

        constexpr bool validChannelTypes(std::string_view types)
        {
            return std::ranges::all_of(types, [](unsigned char prefix)
                { return prefix < 128 && validChannelNameByte(prefix); });
        }

        // Include tree links and spare replay-vector capacity in the assembly budget.
        constexpr size_t RosterParticipantBytes =
            sizeof(IrcClient::ChannelParticipantSet::value_type) + 32 + 4 * sizeof(void *);
        constexpr size_t RosterChangeBytes = 2 * sizeof(IrcClient::Channel::RosterChange);
        constexpr size_t RosterDepartureBytes = sizeof(std::string) + 4 * sizeof(void *);

    }

    const IrcClient::NicknamePrefixMap IrcClient::DefaultNicknamePrefixMap =
    {
        {'~', 'q'}, {'&', 'a'}, {'@', 'o'}, {'%', 'h'}, {'+', 'v'}
    };

    std::string IrcClient::NickServSettings::identifyText() const
    {
        return account.empty() ? "IDENTIFY " + password : "IDENTIFY " + account + " " + password;
    }

    void IrcClient::NickServSettings::validate() const
    {
        for(const auto *token : {&account, &password})
        {
            if(std::ranges::any_of(*token, [](unsigned char c) { return c <= ' ' || c == 127; }))
                throw std::invalid_argument("Use a single token per NickServ field");
            try { decodeUtf8(*token); }
            catch(const std::exception &) { throw std::invalid_argument("Invalid NickServ field encoding"); }
        }
        if(encodeMessage(IrcMessage("PRIVMSG", {"NickServ", identifyText()})).size() + 2 > 512)
            throw std::invalid_argument("NickServ IDENTIFY exceeds the IRC line limit");
    }

    struct IrcClient::Attempt
    {
        asio::ip::tcp::resolver resolver_;
        std::shared_ptr<SocketBase> socket_;
        asio::steady_timer registrationDeadline_;
        bool registered_ = false;
        std::string serverPassword_;
        NickServSettings nickServ_;
        StartupCommands startupCommands_;
        size_t startupWritten_ = 0;
        std::vector<IrcMessage> startupEchoes_;
        struct NoticeAlias { std::string nickname_, mapping_, userhost_; };
        struct NoticeTarget
        {
            std::string target_, mapping_;

            bool matches(std::string_view candidate, std::string_view currentMapping) const
            {
                return ircNicknameKey(target_, mapping_) == ircNicknameKey(candidate, mapping_) ||
                    ircNicknameKey(target_, currentMapping) == ircNicknameKey(candidate, currentMapping);
            }
        };
        std::vector<NoticeAlias> noticeAliases_;
        std::vector<NoticeTarget> noticeDestinations_, noticeServices_;

        bool reserveNoticeTargets(std::vector<NoticeTarget> &saved, const std::string &wireTarget,
            const std::string &mapping, bool includeList)
        {
            constexpr size_t limit = 64;
            std::vector<std::string> targets;
            boost::split(targets, wireTarget, boost::is_any_of(","));
            if(includeList && targets.size() > 1) targets.push_back(wireTarget);
            std::vector<NoticeTarget> additions;
            for(auto &target : targets)
            {
                const auto recorded = [&](const auto &old) { return old.target_ == target && old.mapping_ == mapping; };
                if(!target.empty() && std::ranges::none_of(saved, recorded) &&
                    std::ranges::none_of(additions, recorded)) additions.push_back({std::move(target), mapping});
            }
            if(saved.size() + additions.size() > limit) return false;
            for(auto &entry : additions) saved.push_back(std::move(entry));
            return true;
        }

        std::string noticeSelfUserhost_, noticeFallbackUserhost_;
        bool conservativeNoticeReceipts_ = false, noticeServicesSaturated_ = false;
        uint64_t noticeSequence_ = 0;
        std::string expectedAccount_, welcomeServer_;
        Whois whois_;
        asio::steady_timer whoisTimer_;
        uint64_t whoisSequence_ = 0;
        std::shared_ptr<WhoisScope> whoisScope_;
        std::function<void(Whois::Result)> whoisCallback_;
        asio::steady_timer controlTimer_;
        std::shared_ptr<ControlScope> control_;
        std::function<void(std::string)> controlCallback_;
        std::string controlLabel_, controlRecipient_;
        uint64_t controlSequence_ = 0;
        bool controlDispatched_ = false;
        struct RetiredControl { std::string command_, target_, recipient_, channel_; };
        std::vector<RetiredControl> retiredControls_;
        bool controlOwnEvent_ = false, controlAck_ = false;
        struct PeerFeedback
        {
            std::string nickname_;
            std::array<Whois::SameNick, 4> aliases_;
            void observe(const std::string &mapping)
            {
                const size_t index = mapping == "ascii" ? 0 :
                    (mapping == "rfc1459-strict" || mapping == "strict-rfc1459") ? 1 : mapping == "rfc1459" ? 2 : 3;
                aliases_[index] = [mapping](auto a, auto b) { return ircNicknameKey(a, mapping) == ircNicknameKey(b, mapping); };
            }
            bool matches(std::string_view nickname, const Whois::SameNick &same) const
            {
                return same(nickname_, nickname) || std::ranges::any_of(aliases_,
                    [&](const auto &alias) { return alias && alias(nickname_, nickname); });
            }
        };
        std::vector<PeerFeedback> retiredPeers_;
        IrcParser parser_;
        std::array<char, 65536> buffer_{};
        std::string echoScope_;
        int64_t sendOrder_ = 0;
        std::optional<size_t> deferredRead_;
        bool writeFailed_ = false;
        bool labelsEnabled_ = false, multiPrefixOffered_ = false, multiPrefixEnabled_ = false;
        enum class CapabilityRequest { None, Labels, MultiPrefix };
        CapabilityRequest capabilityRequest_ = CapabilityRequest::None;
        std::string capabilities_;
        std::map<std::string, std::string> responseBatches_;

        Attempt(asio::io_context &ioc, const std::shared_ptr<asio::ssl::context> &tlsContext, const std::string &host)
            : resolver_(ioc)
            , socket_(tlsContext ? std::shared_ptr<SocketBase>(std::make_shared<TcpSslSocket>(ioc, tlsContext, host)) :
                std::shared_ptr<SocketBase>(std::make_shared<TcpSocket>(ioc)))
            , registrationDeadline_(ioc)
            , whoisTimer_(ioc)
            , controlTimer_(ioc)
        {
            std::array<uint8_t, 16> random;
            if(!fillSecureRandomBytes(random)) throw std::runtime_error("Cannot identify the IRC connection attempt");
            for(auto byte : random) echoScope_ += std::format("{:02x}", byte);
        }
    };

    struct IrcClient::JoinRequest
    {
        std::string channel_;
        std::string key_;
        asio::steady_timer timer_;
        bool requested_ = false;
        bool retryPending_ = false;
        bool permanentlyRefused_ = false;
        bool canceled_ = false;
        uint64_t retryGeneration_ = 0;

        JoinRequest(asio::io_context &ioc, std::string channel, std::string key)
            : channel_(std::move(channel)), key_(std::move(key)), timer_(ioc)
        {
        }
    };

    struct IrcClient::PendingWrite
    {
        struct NoticeWrite
        {
            explicit NoticeWrite(asio::io_context &ioc) : timer_(ioc) {}
            asio::steady_timer timer_;
            Whois::Clock::time_point deadline_;
            IrcMessage command_;
            std::function<bool()> authorized_;
            std::function<std::optional<int64_t>(const std::string &)> resolveChannel_;
            std::function<void(NoticeWriteResult)> completed_;
            std::optional<int64_t> channel_;
            uint64_t membership_ = 0, mappingGeneration_ = 0;
            std::string caseMapping_;
        };
        std::optional<NoticeWrite> notice_;
        bool noticeFeedbackAmbiguous_ = false;
        std::string line_;
        bool startup_ = false;
        std::shared_ptr<WhoisScope> whois_;
        std::shared_ptr<ControlScope> control_;
        std::string target_;
        std::string nickname_;
        std::shared_ptr<Attempt> attempt_;
        SubmissionCallback callback_;
        SubmissionStartCallback started_;
        std::string barrier_;
        bool rejected_ = false;
        bool uncertain_ = false;
        bool echoConfirmed_ = false;
        bool labeled_ = false;
        Attempt::PeerFeedback peerFeedback_;
        std::string submissionId_;
        int64_t channelId_ = 0;
        std::shared_ptr<JoinRequest> joinRequest_;
        std::optional<PeerAvailability> peer_;
    };

    std::string IrcClient::getNicknameFromPrefix(std::string prefix)
    {
        size_t userPrefixPos = prefix.find("!");
        if(userPrefixPos != std::string::npos)
        {
            return std::move(prefix.erase(userPrefixPos, std::string::npos));
        }

        size_t hostPrefixPos = prefix.find("@");
        if(hostPrefixPos != std::string::npos)
        {
            return std::move(prefix.erase(hostPrefixPos, std::string::npos));
        }

        return prefix;
    }

    IrcClient::IrcClient(IrcClientPool &pool, size_t connectionId)
        : pool_(pool)
        , connectionId_(connectionId)
        , ioc_(pool.ioc_)
        , inWrite_(false)
        , nicknamePrefixMap_(DefaultNicknamePrefixMap)
        , connectBeginning_(false)
        , currentNicknameIndex_(0)
        , quitReady_(false)
        , connected_(false)
        , closed_(true)
        , closeTimer_(ioc_)
        , retryTimer_(ioc_)
        , responseTimer_(ioc_)
    {
    }

    size_t IrcClient::connectionId() const
    {
        return connectionId_;
    }

    IrcClient::ConnectionInfo IrcClient::connectionInfo() const
    {
        std::lock_guard<std::mutex> lock(connectionInfoLock_);
        auto info = connectionInfo_;
        if(info.state_ == ConnectionInfo::Connected && peerAvailability_.ready_ && peerAvailability_.attempt_ == info.attempt_)
            info.channelTypes_ = peerAvailability_.channelTypes_;
        return info;
    }

    IrcClient::PeerAvailability IrcClient::peerAvailability() const
    {
        std::lock_guard<std::mutex> lock(connectionInfoLock_);
        return peerAvailability_;
    }

    void IrcClient::refreshPeerAvailability()
    {
        {
            std::lock_guard<std::mutex> lock(connectionInfoLock_);
            PeerAvailability next;
            next.ready_ = connectionInfo_.state_ == ConnectionInfo::Connected && attempt_ && attempt_->registered_ &&
                !closed_ && !quitReady_;
            next.attempt_ = next.ready_ ? attempt_->echoScope_ : std::string{};
            next.caseMapping_ = caseMapping(); next.nickname_ = nickname_;
            next.channelTypes_ = serverOptions_.contains("CHANTYPES") ? channelTypes_ : "#&+!";
            next.mappingGeneration_ = mappingGeneration_; next.generation_ = peerAvailability_.generation_;
            if(next == peerAvailability_) return;
            if(++next.generation_ == 0) next.ready_ = false;
            peerAvailability_ = std::move(next);
        }
        onConnectionChanged();
    }

    bool IrcClient::currentPeerScope(const PeerAvailability &scope, const std::string &target) const
    {
        return scope.ready_ && scope.generation_ && scope == peerAvailability() && attempt_ && !closed_ && !quitReady_ &&
            attempt_->registered_ && scope.attempt_ == attempt_->echoScope_ && scope.caseMapping_ == caseMapping() &&
            scope.mappingGeneration_ == mappingGeneration_ && validPeerTarget(target);
    }

    void IrcClient::updateConnection(ConnectionInfo::State state, std::string diagnostic, std::string retryToken)
    {
        {
            std::lock_guard<std::mutex> lock(connectionInfoLock_);
            if(connectionInfo_.state_ == state && connectionInfo_.diagnostic_ == diagnostic && connectionInfo_.retryToken_ == retryToken) return;
            connectionInfo_ = {state, std::move(diagnostic), std::move(retryToken),
                state == ConnectionInfo::Connected && attempt_ ? attempt_->echoScope_ : std::string{}};
        }
        refreshPeerAvailability();
        onConnectionChanged();
    }

    void IrcClient::failConnection(bool attention, std::string diagnostic)
    {
        if(!quitReady_) publishConnectionFailure(attention, std::move(diagnostic));
        forceClose();
    }

    void IrcClient::publishConnectionFailure(bool attention, std::string diagnostic)
    {
        needsAttention_ = attention;
        ++retryGeneration_;
        retryTimer_.cancel();
        std::array<uint8_t, 16> bytes;
        std::string token = std::format("{}-{}-", connectionId_, retryGeneration_);
        if(fillSecureRandomBytes(bytes))
            for(const auto byte : bytes) token += std::format("{:02x}", byte);
        else
            token += std::to_string(std::chrono::system_clock::now().time_since_epoch().count());
        Log::instance().warn("IrcClient[{}]: {}", connectionId_, diagnostic);
        updateConnection(attention ? ConnectionInfo::NeedsAttention : ConnectionInfo::WaitingToRetry,
            std::move(diagnostic), std::move(token));
    }

    void IrcClient::retryConnection(const std::string &token)
    {
        if(quitReady_ || !closed_ || token.empty()) return;
        const auto info = connectionInfo();
        if((info.state_ != ConnectionInfo::WaitingToRetry && info.state_ != ConnectionInfo::NeedsAttention) ||
            info.retryToken_ != token) return;
        ++retryGeneration_;
        retryTimer_.cancel();
        // An explicit retry also picks up corrected CA contents and system trust roots.
        tlsContext_.reset();
        startAttempt();
    }

    bool IrcClient::sameChannel(std::string_view lhs, std::string_view rhs) const
    {
        return nicknameKey(lhs) == nicknameKey(rhs);
    }

    std::string IrcClient::caseMapping() const
    {
        const auto option = serverOptions_.find("CASEMAPPING");
        const auto mapping = option == serverOptions_.end() ? "rfc1459" : option->second;
        if(mapping == "ascii" || mapping == "rfc1459" || mapping == "rfc1459-strict" || mapping == "strict-rfc1459") return mapping;
        return "unknown";
    }

    std::string IrcClient::nicknameKey(std::string_view nickname) const
    {
        return ircNicknameKey(nickname, caseMapping());
    }

    void IrcClient::publishRoster(const std::string &channel, Channel &state)
    {
        auto roster = std::make_shared<Roster>();
        roster->state_ = state.rosterState_; roster->caseMapping_ = caseMapping();
        for(char mode : std::string_view("vo"))
            if(nicknamePrefixMap_.get<1>().find(mode) != nicknamePrefixMap_.get<1>().end()) roster->roleModes_ += mode;
        roster->membership_ = state.topicMembership_; roster->mappingGeneration_ = mappingGeneration_;
        if(roster->state_ == "ready")
            for(const auto &[key, member] : state.participants_)
            {
                auto projected = member;
                projected.prefix_ = 0;
                for(char prefix : nicknamePrefixOrder_)
                    if(member.roleModes_.test(static_cast<unsigned char>(nicknamePrefixMap_.find(prefix)->second)))
                    { projected.prefix_ = prefix; break; }
                roster->members_.push_back(std::move(projected));
            }
        onChannelRoster(ChannelRosterArgs{shared_from_this(), channel, attempt_->echoScope_, std::move(roster)});
    }

    void IrcClient::unavailableRoster(const std::string &channel, Channel &state)
    {
        state.rosterState_ = "unavailable";
        state.participants_.clear(); state.rosterChanges_.clear(); state.rosterDepartures_.clear();
        state.rosterRenames_.clear(); state.rosterIdentities_.clear(); state.rosterBytes_ = 0;
        if(state.rosterTimer_) state.rosterTimer_->cancel();
        publishRoster(channel, state);
    }

    void IrcClient::beginRoster(const std::string &channel, Channel &state, bool query)
    {
        state.participants_.clear(); state.rosterChanges_.clear(); state.rosterDepartures_.clear();
        state.rosterRenames_.clear(); state.rosterIdentities_.clear(); state.rosterBytes_ = 0;
        // An unlabelled retired stream cannot be attributed after a rejoin. Stay
        // unavailable until the next connection rather than mistake its end for ours.
        if(std::ranges::any_of(retiredNames_, [this, &channel](const auto &name) { return sameChannel(name, channel); }))
        { unavailableRoster(channel, state); return; }
        if(state.rosterTimer_) state.rosterTimer_->cancel();
        state.rosterState_ = "loading"; state.namesPending_ = true;
        ++state.rosterAssembly_;
        state.rosterTimer_ = std::make_shared<asio::steady_timer>(ioc_);
        state.rosterExpires_ = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        state.rosterTimer_->expires_at(state.rosterExpires_);
        state.rosterTimer_->async_wait([self = shared_from_this(), attempt = attempt_, channel,
            membership = state.topicMembership_, assembly = state.rosterAssembly_](const std::error_code &ec)
        {
            if(ec || self->attempt_ != attempt || self->closed_) return;
            auto found = self->findChannel(channel);
            if(found != self->channels_.end() && found->second.topicMembership_ == membership && found->second.rosterAssembly_ == assembly && found->second.namesPending_)
                self->unavailableRoster(found->first, found->second);
        });
        changeParticipant(channel, state, nickname_, Participant(nickname_), true);
        publishRoster(channel, state);
        if(query) sendMessage(IrcMessage("NAMES", {channel}));
    }

    bool IrcClient::trackRosterNickname(const std::string &channel, Channel &state, const std::string &key, bool renamed)
    {
        // A NICK is connection-wide; it proves no membership in a channel whose
        // list is unfinished. Match either endpoint against names already seen or
        // identities explicitly referenced by channel events, including later ones.
        auto &index = renamed ? state.rosterRenames_ : state.rosterIdentities_;
        if(index.insert(key).second) state.rosterBytes_ += RosterDepartureBytes + key.size();
        if(renamed ? (state.participants_.contains(key) || state.rosterIdentities_.contains(key)) : state.rosterRenames_.contains(key))
            state.resyncRoster_ = true;
        if(state.participants_.size() + state.rosterChanges_.size() + state.rosterRenames_.size() > 50000 ||
            state.rosterBytes_ > 8 * 1024 * 1024)
        { unavailableRoster(channel, state); return false; }
        return true;
    }

    void IrcClient::changeParticipant(const std::string &channel, Channel &state, const std::string &nickname,
        std::optional<Participant> participant, bool names, bool publish, bool scoped)
    {
        if(state.rosterState_ == "unavailable") return;
        if(nickname.empty() || nickname.size() > 512 || nickname.front() == ':' ||
            std::ranges::any_of(nickname, [](unsigned char c) { return c <= ' ' || c == 127 || c == ',' || c == '!' || c == '@'; })) return;
        try { decodeUtf8(nickname); } catch(...) { return; }
        const auto key = nicknameKey(nickname);
        if(names && state.namesPending_ && state.rosterRenames_.contains(key)) state.resyncRoster_ = true;
        if(!names && state.namesPending_)
        {
            if(scoped && !trackRosterNickname(channel, state, key, false)) return;
            if(participant && state.rosterDepartures_.contains(key))
            {
                // A JOIN can reuse a departed nickname; chunks cannot identify its owner.
                state.resyncRoster_ = true;
                unavailableRoster(channel, state);
                return;
            }
            if(!participant && state.rosterDepartures_.insert(key).second)
                state.rosterBytes_ += RosterDepartureBytes + key.size();
            state.rosterChanges_.push_back({nickname, std::move(participant)});
            state.rosterBytes_ += RosterChangeBytes + 2 * nickname.size();
            if(state.participants_.size() + state.rosterChanges_.size() + state.rosterRenames_.size() > 50000 || state.rosterBytes_ > 8 * 1024 * 1024)
                unavailableRoster(channel, state);
            return;
        }
        const auto previous = state.participants_.find(key);
        if(previous == state.participants_.end() && !participant) return;
        if(previous != state.participants_.end())
        {
            if(names)
            {
                // Duplicate chunks can contribute lower roles omitted by earlier replies.
                if(participant)
                {
                    previous->second.roleModes_ |= participant->roleModes_;
                    previous->second.knownRoles_ |= participant->knownRoles_;
                }
                return;
            }
            if(participant && previous->second.nickname_ == participant->nickname_ &&
                previous->second.roleModes_ == participant->roleModes_)
            { previous->second.knownRoles_ |= participant->knownRoles_; return; }
            if(participant && participant->nickname_ == previous->second.nickname_)
                participant->token_ = previous->second.token_;
            state.rosterBytes_ -= RosterParticipantBytes + key.size() + previous->second.nickname_.size();
            state.participants_.erase(previous);
        }
        if(participant)
        {
            if(participant->token_.empty())
            {
                std::array<uint8_t, 16> bytes;
                if(!fillSecureRandomBytes(bytes)) { unavailableRoster(channel, state); return; }
                for(auto byte : bytes) participant->token_ += std::format("{:02x}", byte);
            }
            state.rosterBytes_ += RosterParticipantBytes + key.size() + nickname.size();
            state.participants_.emplace(key, std::move(*participant));
        }
        if(state.participants_.size() + state.rosterChanges_.size() + state.rosterRenames_.size() > 50000 || state.rosterBytes_ > 8 * 1024 * 1024)
        { unavailableRoster(channel, state); return; }
        if(publish && state.rosterState_ == "ready") publishRoster(channel, state);
    }

    bool IrcClient::changeParticipantRole(const std::string &channel, Channel &state,
        const std::string &nickname, char mode, bool adding)
    {
        if(state.rosterState_ == "unavailable" || nickname.empty() || nickname.size() > 512) return false;
        if(state.namesPending_)
        {
            if(!trackRosterNickname(channel, state, nicknameKey(nickname), false)) return false;
            // Replay deltas after all chunks, including for members not seen yet.
            state.rosterChanges_.push_back({nickname, std::nullopt, mode, adding});
            state.rosterBytes_ += RosterChangeBytes + 2 * nickname.size();
            if(state.participants_.size() + state.rosterChanges_.size() + state.rosterRenames_.size() > 50000 || state.rosterBytes_ > 8 * 1024 * 1024)
                unavailableRoster(channel, state);
            return false;
        }
        const auto member = state.participants_.find(nicknameKey(nickname));
        if(member == state.participants_.end()) return false;
        member->second.knownRoles_.set(static_cast<unsigned char>(mode));
        if(member->second.roleModes_.test(static_cast<unsigned char>(mode)) == adding) return false;
        member->second.roleModes_.set(static_cast<unsigned char>(mode), adding);
        return true;
    }

    bool IrcClient::setNicknamePrefixes(const std::string &advertisement)
    {
        NicknamePrefixMap prefixes;
        std::string order;
        // An explicitly empty advertisement disables role prefixes.
        if(!advertisement.empty())
        {
            const auto close = advertisement.find(')');
            if(advertisement.front() != '(' || close == std::string::npos) return false;
            const auto modes = advertisement.substr(1, close - 1);
            order = advertisement.substr(close + 1);
            if(modes.size() != order.size()) return false;
            for(size_t i = 0; i < modes.size(); ++i)
            {
                const auto mode = static_cast<unsigned char>(modes[i]);
                const auto prefix = static_cast<unsigned char>(order[i]);
                if(!((mode >= 'A' && mode <= 'Z') || (mode >= 'a' && mode <= 'z')) ||
                    prefix <= ' ' || prefix >= 127 || (prefix >= 'A' && prefix <= 'Z') ||
                    (prefix >= 'a' && prefix <= 'z') || (prefix >= '0' && prefix <= '9') ||
                    std::string_view(",:()[]\\`_^{}|-").find(prefix) != std::string_view::npos ||
                    !prefixes.insert(CcPair(order[i], modes[i])).second) return false;
            }
        }
        const bool mappingChanged = prefixes != nicknamePrefixMap_;
        if(order == nicknamePrefixOrder_ && !mappingChanged) return false;
        nicknamePrefixMap_ = std::move(prefixes);
        nicknamePrefixOrder_ = std::move(order);
        // Rank-only changes preserve parsed modes. A new symbol/mode mapping
        // cannot interpret an unfinished stream, so drain it before querying again.
        for(auto &[channel, state] : channels_)
        {
            if(mappingChanged && state.namesPending_)
            {
                state.resyncRoster_ = true;
                unavailableRoster(channel, state);
                continue;
            }
            // Roles no longer advertised must not reappear if the mode is reused.
            for(auto &[key, member] : state.participants_)
                for(size_t mode = 0; mode < member.roleModes_.size(); ++mode)
                    if((member.roleModes_.test(mode) || member.knownRoles_.test(mode)) &&
                        nicknamePrefixMap_.get<1>().find(static_cast<char>(mode)) == nicknamePrefixMap_.get<1>().end())
                    { member.roleModes_.reset(mode); member.knownRoles_.reset(mode); }
            for(auto &change : state.rosterChanges_)
            {
                if(change.role_ && nicknamePrefixMap_.get<1>().find(change.role_) == nicknamePrefixMap_.get<1>().end())
                    change.nickname_.clear();
            }
        }
        return true;
    }

    void IrcClient::remapRosters()
    {
        ++mappingGeneration_;
        if(attempt_)
        {
            attempt_->whois_.mappingChanged(caseMapping());
            for(auto &old : attempt_->retiredPeers_) old.observe(caseMapping());
            if(awaitingResponse_ && awaitingResponse_->peer_) awaitingResponse_->peerFeedback_.observe(caseMapping());
            if(activeWrite_ && activeWrite_->peer_) activeWrite_->peerFeedback_.observe(caseMapping());
        }
        if(attempt_ && attempt_->whoisScope_) cancelWhois(attempt_->whoisScope_);
        for(auto &[channel, state] : channels_)
        {
            const bool collision = std::ranges::any_of(channels_, [this, &channel](const auto &entry)
                { return entry.first != channel && sameChannel(entry.first, channel); });
            if(collision)
            {
                state.ambiguousRosterScope_ = true;
                if(state.namesPending_) retiredNames_.insert(channel);
                unavailableRoster(channel, state);
                continue;
            }
            if(state.ambiguousRosterScope_)
            {
                state.ambiguousRosterScope_ = false;
                if(state.namesPending_) { state.resyncRoster_ = true; unavailableRoster(channel, state); }
                else beginRoster(channel, state, true);
                continue;
            }
            auto previous = std::move(state.participants_);
            bool ambiguous = state.namesPending_ || !state.rosterChanges_.empty();
            for(auto &[key, member] : previous)
                if(!state.participants_.emplace(nicknameKey(member.nickname_), member).second) ambiguous = true;
            if(state.rosterState_ == "unavailable") { publishRoster(channel, state); continue; }
            if(ambiguous)
            {
                if(state.namesPending_) { state.resyncRoster_ = true; unavailableRoster(channel, state); continue; }
                beginRoster(channel, state, true);
            }
            else publishRoster(channel, state);
        }
    }

    bool IrcClient::mentionsNickname(std::string_view message) const
    {
        if(!attempt_ || !attempt_->registered_ || nickname_.empty()) return false;
        if(const auto action = ircActionText(message)) message = *action;
        auto nicknameCharacter = [](UChar32 c)
        {
            if(c < 0) return false;
            if(c < 128 && std::string_view("-[]\\`_^{}|~").find(static_cast<char>(c)) != std::string_view::npos)
                return true;
            return (U_GET_GC_MASK(c) & (U_GC_L_MASK | U_GC_M_MASK | U_GC_N_MASK | U_GC_PC_MASK)) != 0;
        };
        bool atBoundary = true;
        for(size_t offset = 0; offset < message.size();)
        {
            if(atBoundary && sameChannel(message.substr(offset, nickname_.size()), nickname_))
            {
                auto end = offset + nickname_.size();
                if(end == message.size()) return true;
                UChar32 next;
                U8_NEXT(message.data(), end, message.size(), next);
                if(!nicknameCharacter(next)) return true;
            }
            UChar32 current;
            U8_NEXT(message.data(), offset, message.size(), current);
            atBoundary = !nicknameCharacter(current);
        }
        return false;
    }

    // self
    bool IrcClient::validJoinTarget(const std::string &channel, const std::string &key, bool restoring) const
    {
        const std::string_view types = serverOptions_.contains("CHANTYPES") ? std::string_view(channelTypes_) : std::string_view("#&+!");
        // A saved target was validated under an earlier connection's channel types. Registration may precede 005.
        const bool savedPrefix = restoring && !serverOptions_.contains("CHANTYPES");
        if(channel.size() < 2 || (!savedPrefix && types.find(channel.front()) == std::string_view::npos) ||
            !std::ranges::all_of(channel, validChannelNameByte)) return false;
        if(std::ranges::any_of(key, [](unsigned char c) { return c <= 32 || c == 127 || c == ','; })) return false;
        try { decodeUtf8(channel); decodeUtf8(key); } catch(const std::exception &) { return false; }
        const auto message = key.empty() ? IrcMessage("JOIN", {channel}) : IrcMessage("JOIN", {channel, key});
        return encodeMessage(message).size() + 2 <= 512;
    }

    void IrcClient::dispatch(std::function<void(IrcClient &)> operation)
    {
        asio::post(ioc_, [self = shared_from_this(), operation = std::move(operation)] { operation(*self); });
    }

    void IrcClient::nickname(const std::string &nickname)
    {
        // Registration candidates are provisional until the server confirms its nickname.
        if(connectBeginning_) nickname_ = nickname;
        sendMessage(IrcMessage("NICK", {nickname}));
    }

    void IrcClient::mode(const std::string &modifier)
    {
        sendMessage(IrcMessage("MODE", {nickname_, modifier}));
    }

    // channel-specific
    void IrcClient::join(const std::string &channel)
    {
        join(channel, {});
    }

    void IrcClient::join(const std::string &channel, const std::string &key)
    {
        if(closed_ || quitReady_) return;
        auto request = findJoinRequest(channel);
        if(request && request->canceled_) return;
        if(!request)
        {
            request = std::make_shared<JoinRequest>(ioc_, channel, key);
            joinRequests_.push_back(request);
        }
        else if(request->permanentlyRefused_)
        {
            request->key_ = key;
            request->permanentlyRefused_ = false;
        }
        if(!request->retryPending_) sendJoin(request);
    }

    bool IrcClient::part(const std::string &channel, const std::string &message)
    {
        auto request = findJoinRequest(channel);
        const bool joined = findChannel(channel) != channels_.end();
        bool pendingJoin = request && request->requested_;
        if(request)
        {
            ++ request->retryGeneration_;
            request->retryPending_ = false;
            request->timer_.cancel();
            request->canceled_ = true;
            request->key_.clear();
        }
        if(auto joined = findChannel(channel); joined != channels_.end()) joined->second.key_.clear();
        std::vector<std::shared_ptr<PendingWrite>> canceled;
        {
            std::lock_guard<std::mutex> lock(bufferWriteLock_);
            std::erase_if(bufferToWrite_, [this, &channel, &canceled, &request, &pendingJoin](const auto &write)
            {
                if(request && write->joinRequest_ == request)
                {
                    pendingJoin = false;
                    return true;
                }
                if(!write->callback_ || !sameChannel(write->target_, channel)) return false;
                canceled.push_back(write);
                return true;
            });
        }
        for(const auto &write : canceled)
            write->callback_(WriteOutcome::Failed, {}, "Channel departure was requested before sending.");
        if(!joined && pendingJoin && !closed_ && attempt_ && attempt_->registered_)
        {
            // Keep the canceled request until the server confirms or refuses this exact JOIN.
            // Sending PART now could receive 442 before the late own JOIN arrives.
            return true;
        }
        if(request) std::erase(joinRequests_, request);
        if(!joined || closed_ || !attempt_ || !attempt_->registered_) return false;
        if(std::ranges::none_of(departingChannels_, [this, &channel](const auto &entry) { return sameChannel(entry, channel); }))
            departingChannels_.push_back(channel);
        sendMessage(IrcMessage("PART", {channel, message}));
        return true;
    }

    IrcClient::ChannelMap::iterator IrcClient::findChannel(std::string_view channel)
    {
        return std::ranges::find_if(channels_, [this, channel](const auto &entry)
        {
            return sameChannel(entry.first, channel);
        });
    }

    std::shared_ptr<IrcClient::JoinRequest> IrcClient::findJoinRequest(std::string_view channel) const
    {
        auto request = std::ranges::find_if(joinRequests_, [this, channel](const auto &entry)
        {
            return sameChannel(entry->channel_, channel);
        });
        return request == joinRequests_.end() ? nullptr : *request;
    }

    void IrcClient::sendJoin(const std::shared_ptr<JoinRequest> &request)
    {
        if(closed_ || quitReady_ || !attempt_ || !attempt_->registered_ || !attempt_->expectedAccount_.empty() ||
            attempt_->startupWritten_ < attempt_->startupCommands_.lines().size() || request->requested_ ||
            request->permanentlyRefused_ || request->canceled_ || findChannel(request->channel_) != channels_.end()) return;
        request->requested_ = true;
        if(request->key_.empty()) sendMessage(IrcMessage("JOIN", {request->channel_}), request);
        else sendMessage(IrcMessage("JOIN", {request->channel_, request->key_}), request);
    }

    void IrcClient::scheduleJoinRetry(const std::shared_ptr<JoinRequest> &request)
    {
        if(closed_ || quitReady_ || request->requested_ || request->retryPending_ || request->permanentlyRefused_ || request->canceled_) return;
        request->retryPending_ = true;
        auto generation = ++ request->retryGeneration_;
        request->timer_.expires_after(std::chrono::seconds(3));
        request->timer_.async_wait([self = shared_from_this(), attempt = attempt_, request, generation](const std::error_code &ec)
        {
            if(ec || request->retryGeneration_ != generation || !request->retryPending_ ||
                request->permanentlyRefused_ || request->canceled_ || self->closed_ || self->quitReady_ || self->attempt_ != attempt ||
                self->findJoinRequest(request->channel_) != request) return;
            request->retryPending_ = false;
            self->sendJoin(request);
        });
    }

    void IrcClient::cancelJoinRequests()
    {
        for(const auto &request : joinRequests_)
        {
            ++ request->retryGeneration_;
            request->retryPending_ = false;
            request->timer_.cancel();
        }
        joinRequests_.clear();
    }

    void IrcClient::leaveChannel(const std::string &channel)
    {
        auto joined = findChannel(channel);
        const auto departing = std::erase_if(departingChannels_, [this, &channel](const auto &entry) { return sameChannel(entry, channel); });
        if(joined == channels_.end() && !departing) return;
        if(joined != channels_.end())
        {
            if(joined->second.namesPending_) retiredNames_.insert(joined->first);
            if(joined->second.rosterTimer_) joined->second.rosterTimer_->cancel();
            channels_.erase(joined);
        }
        onPartChannel(PartChannelArgs{shared_from_this(), channel, {}});
        auto request = findJoinRequest(channel);
        if(request)
        {
            request->requested_ = false;
            scheduleJoinRetry(request);
        }
    }

    void IrcClient::receiveTopic(const std::string &channel, const std::string &topic, const std::string &setter)
    {
        auto joined = findChannel(channel);
        if(joined == channels_.end() || !attempt_ || closed_ ||
            std::ranges::any_of(departingChannels_, [this, &channel](const auto &entry) { return sameChannel(entry, channel); })) return;
        joined->second.topic_ = topic;
        joined->second.topicReceived_ = true;
        joined->second.topicSetter_ = topic.empty() ? std::string{} : setter;
        joined->second.topicSetTime_ = {};
        if(topic.empty() || !setter.empty()) joined->second.topicSetTime_ = std::chrono::system_clock::now();
        onChannelTopic(ChannelTopicArgs{shared_from_this(), joined->first, topic,
            attempt_->echoScope_, joined->second.topicMembership_});
    }

    void IrcClient::refuseJoin(const std::string &channel, bool transient, std::string reason)
    {
        auto request = findJoinRequest(channel);
        if(!request || findChannel(channel) != channels_.end()) return;
        request->requested_ = false;
        if(request->canceled_)
        {
            std::erase(joinRequests_, request);
            onPartChannel(PartChannelArgs{shared_from_this(), request->channel_, {}});
            return;
        }
        onJoinRefusal(JoinRefusalArgs{shared_from_this(), request->channel_, transient, std::move(reason)});
        if(transient) scheduleJoinRetry(request);
        else
        {
            request->permanentlyRefused_ = true;
            ++ request->retryGeneration_;
            request->timer_.cancel();
            request->retryPending_ = false;
        }
    }

    void IrcClient::mode(const std::string &channel, const std::string &modifier, const std::string &nickname)
    {
        queueLine("MODE " + channel + " " + modifier + " " + nickname, {}, false);
    }

    void IrcClient::privmsg(const std::string &target, const std::string &message)
    {
        sendMessage(IrcMessage("PRIVMSG", {target, message}));
    }

    bool IrcClient::validControl(const std::string &command, const std::string &argument)
    {
        if(command == "NICK" || command == "INVITE") return Whois::validNickname(argument);
        if(command == "MODE") return argument == "+v" || argument == "-v" || argument == "+o" || argument == "-o";
        if((command != "AWAY" && command != "TOPIC" && command != "KICK") || argument.find_first_of(std::string("\0\r\n\x01", 4)) != std::string::npos) return false;
        try { decodeUtf8(argument); } catch(const std::exception &) { return false; }
        return encodeMessage(IrcMessage(command, command == "AWAY" && argument.empty() ? std::vector<std::string>{} : std::vector<std::string>{argument})).size() + 2 <= 512;
    }

    bool IrcClient::validControlReplyScope(const std::shared_ptr<ControlScope> &scope)
    {
        if(!scope || !scope->current_ || closed_ || quitReady_ || !attempt_ ||
            attempt_->echoScope_ != scope->attempt_ || !attempt_->registered_ || !attempt_->expectedAccount_.empty() ||
            attempt_->startupWritten_ != attempt_->startupCommands_.lines().size()) return false;
        try { return scope->authorized_ ? scope->authorized_() : scope->valid_ && scope->valid_(); }
        catch(const std::exception &) { return false; }
    }

    bool IrcClient::inviteFeedback(std::string_view nickname) const
    {
        const auto &scope = attempt_->control_;
        return (scope && scope->command_ == "INVITE" && sameChannel(scope->argument_, nickname)) ||
            attempt_->retiredControls_.size() >= 32 ||
            std::ranges::any_of(attempt_->retiredControls_, [&](const auto &old)
            { return old.command_ == "INVITE" && sameChannel(old.target_, nickname) && sameChannel(old.recipient_, nickname_); });
    }

    bool IrcClient::peerFeedback(std::string_view nickname, bool retiredOnly) const
    {
        if(!attempt_) return false;
        const auto same = [this](auto a, auto b) { return sameChannel(a, b); };
        const auto active = [&](const auto &write)
        {
            return write && write->peer_ && !write->labeled_ && !write->rejected_ &&
                write->peerFeedback_.matches(nickname, same);
        };
        return (!retiredOnly && (active(awaitingResponse_) || active(activeWrite_))) ||
            attempt_->retiredPeers_.size() >= 32 || std::ranges::any_of(attempt_->retiredPeers_,
                [&](const auto &old) { return old.matches(nickname, same); });
    }

    bool IrcClient::validControlScope(const std::shared_ptr<ControlScope> &scope)
    {
        if(!validControlReplyScope(scope)) return false;
        if(!scope->channel_.empty())
        {
            const auto channel = findChannel(scope->channel_);
            if(channel == channels_.end() || !scope->membership_ || channel->second.topicMembership_ != scope->membership_ ||
                std::ranges::any_of(departingChannels_, [this, &scope](const auto &name) { return sameChannel(name, scope->channel_); }))
                return false;
            if(!scope->memberToken_.empty())
            {
                if(channel->second.rosterState_ != "ready" || scope->mappingGeneration_ != mappingGeneration_) return false;
                const auto member = channel->second.participants_.find(nicknameKey(scope->nickname_));
                if(member == channel->second.participants_.end() || member->second.token_ != scope->memberToken_ ||
                    member->second.nickname_ != scope->nickname_) return false;
            }
            if(scope->command_ == "MODE" && (scope->argument_.size() != 2 ||
                nicknamePrefixMap_.get<1>().find(scope->argument_[1]) == nicknamePrefixMap_.get<1>().end())) return false;
        }
        try { return scope->valid_ && scope->valid_(); }
        catch(const std::exception &) { return false; }
    }

    void IrcClient::finishControl(const std::string &state)
    {
        if(!attempt_ || !attempt_->control_) return;
        if((state == "unconfirmed" || state == "stale" || state == "unavailable") &&
            attempt_->controlDispatched_ && attempt_->retiredControls_.size() < 32)
        {
            const auto &scope = *attempt_->control_;
            const auto target = controlTarget(scope);
            attempt_->retiredControls_.push_back({scope.command_, target, attempt_->controlRecipient_, scope.channel_});
        }
        const auto retired = attempt_->control_;
        retired->terminal_ = attempt_->controlDispatched_ && (state == "confirmed" || state == "refused");
        {
            std::lock_guard<std::mutex> lock(bufferWriteLock_);
            std::erase_if(bufferToWrite_, [&](const auto &entry) { return entry->control_ == retired; });
        }
        auto callback = std::move(attempt_->controlCallback_);
        attempt_->control_.reset(); attempt_->controlTimer_.cancel();
        if(callback) callback(state);
        asio::post(ioc_, [self = shared_from_this()] { self->write(); });
    }

    std::string IrcClient::controlTarget(const ControlScope &scope) const
    {
        if(scope.command_ == "AWAY") return scope.argument_.empty() ? "clear" : "set";
        if(scope.command_ == "MODE") return scope.argument_ + " " + scope.nickname_;
        if(scope.command_ == "KICK") return scope.nickname_;
        return scope.argument_;
    }

    bool IrcClient::ambiguousControl(const ControlScope &scope, const std::string &recipient, bool untagged) const
    {
        if(!scope.channel_.empty())
        {
            const auto target = controlTarget(scope);
            if(attempt_->retiredControls_.size() >= 32) return true;
            if(attempt_->labelsEnabled_ && !untagged) return false;
            if(std::ranges::any_of(attempt_->retiredControls_, [&](const auto &old)
                { return old.command_ == scope.command_ && sameChannel(old.channel_, scope.channel_) &&
                    (scope.command_ == "TOPIC" ? old.target_ == target : sameChannel(old.target_, target)) && sameChannel(old.recipient_, recipient); })) return true;
            return std::ranges::any_of(attempt_->startupCommands_.lines(), [&](const auto &line)
            {
                const auto &message = line.message;
                const auto &p = message.params_;
                if(!boost::iequals(message.command_, scope.command_)) return false;
                if(scope.command_ == "INVITE")
                    return p.size() == 2 && sameChannel(p[0], scope.argument_) && sameChannel(p[1], scope.channel_);
                if(p.size() < 2 || !sameChannel(p[0], scope.channel_)) return false;
                if(scope.command_ == "TOPIC") return p[1] == scope.argument_;
                if(scope.command_ == "MODE") return p.size() == 3 && p[1] == scope.argument_ && sameChannel(p[2], scope.nickname_);
                return scope.command_ == "KICK" && sameChannel(p[1], scope.nickname_);
            });
        }
        const auto target = controlTarget(scope);
        // Retired evidence is bounded and attempt-local. A different nickname target
        // remains usable; an indistinguishable retry is refused before writing.
        if(attempt_->retiredControls_.size() >= 32) return true;
        if(std::ranges::any_of(attempt_->retiredControls_, [&](const auto &old)
            { return old.command_ == scope.command_ && sameChannel(old.target_, target) && sameChannel(old.recipient_, recipient); })) return true;
        if(attempt_->labelsEnabled_ && !untagged) return false;
        return std::ranges::any_of(attempt_->startupCommands_.lines(), [&](const auto &line)
        {
            if(!boost::iequals(line.message.command_, scope.command_)) return false;
            if(scope.command_ == "NICK") return line.message.params_.size() != 1 || sameChannel(line.message.params_[0], scope.argument_);
            if(line.message.params_.size() > 1) return true;
            const bool clear = line.message.params_.empty() || line.message.params_[0].empty();
            return clear == scope.argument_.empty();
        });
    }

    void IrcClient::requestControl(std::shared_ptr<ControlScope> scope, std::function<void(std::string)> callback)
    {
        if(!validControlScope(scope)) { callback("unavailable"); return; }
        if(!validControl(scope->command_, scope->argument_) ||
            ((scope->command_ == "MODE" || scope->command_ == "KICK") && !Whois::validNickname(scope->nickname_)))
        { callback("refused"); return; }
        if(attempt_->control_) { callback("busy"); return; }
        if(scope->command_ == "INVITE" && !attempt_->labelsEnabled_ &&
            (attempt_->whois_.mayOwn401(scope->argument_, [this](auto a, auto b) { return sameChannel(a, b); }) ||
                peerFeedback(scope->argument_)))
        { callback(attempt_->whois_.pending() || (awaitingResponse_ && awaitingResponse_->peer_) ? "busy" : "unconfirmed"); return; }
        if(Whois::Clock::now() >= scope->accepted_ + std::chrono::seconds(8)) { callback("unconfirmed"); return; }
        if(scope->command_ == "TOPIC")
        {
            const auto channel = findChannel(scope->channel_);
            if(channel != channels_.end() && channel->second.topicReceived_ && channel->second.topic_ == scope->argument_)
            { callback("unchanged"); return; }
            if(auto advertised = attempt_ ? serverOptions_.find("TOPICLEN") : serverOptions_.end(); advertised != serverOptions_.end())
            {
                size_t maximum = 0;
                const auto &value = advertised->second;
                const auto parsed = std::from_chars(value.data(), value.data() + value.size(), maximum);
                if(parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size() && maximum && scope->argument_.size() > maximum)
                { scope->detail_ = std::format("The server allows topics of at most {} UTF-8 bytes.", maximum); callback("refused"); return; }
            }
        }

        if(scope->command_ == "MODE")
        {
            const auto channel = findChannel(scope->channel_);
            if(channel != channels_.end())
            {
                const auto member = channel->second.participants_.find(nicknameKey(scope->nickname_));
                const auto mode = static_cast<unsigned char>(scope->argument_[1]);
                const bool adding = scope->argument_[0] == '+';
                if(member != channel->second.participants_.end() && member->second.roleModes_.test(mode) == adding &&
                    (adding || member->second.knownRoles_.test(mode)))
                { callback("unchanged"); return; }
            }
        }
        if(ambiguousControl(*scope, nickname_)) { callback("unconfirmed"); return; }
        auto attempt = attempt_;
        attempt->control_ = scope; attempt->controlCallback_ = std::move(callback);
        attempt->controlDispatched_ = false; attempt->controlOwnEvent_ = false; attempt->controlAck_ = false;
        attempt->controlLabel_ = attempt->labelsEnabled_ ?
            "control-" + attempt->echoScope_ + "-" + std::format("{:016x}", ++attempt->controlSequence_) : "";
        attempt->controlTimer_.expires_at(scope->accepted_ + std::chrono::seconds(8));
        attempt->controlTimer_.async_wait([self = shared_from_this(), attempt, scope](const auto &ec)
        {
            if(!ec && self->attempt_ == attempt && attempt->control_ == scope) self->finishControl("unconfirmed");
        });
        auto write = std::make_shared<PendingWrite>();
        write->attempt_ = attempt; write->control_ = scope;
        std::string native;
        if(scope->command_ == "MODE") native = "MODE " + scope->channel_ + " " + scope->argument_ + " " + scope->nickname_;
        else if(scope->command_ == "INVITE") native = "INVITE " + scope->argument_ + " " + scope->channel_;
        else if(scope->command_ == "KICK") native = "KICK " + scope->channel_ + " " + scope->nickname_ +
            (scope->argument_.empty() ? "" : " :" + scope->argument_);
        else
        {
            const auto arguments = scope->command_ == "TOPIC" ? std::vector<std::string>{scope->channel_, scope->argument_} :
                scope->command_ == "AWAY" && scope->argument_.empty() ? std::vector<std::string>{} : std::vector<std::string>{scope->argument_};
            native = encodeMessage(IrcMessage(scope->command_, arguments));
        }
        write->line_ = (attempt->controlLabel_.empty() ? "" : "@label=" + attempt->controlLabel_ + " ") + native + "\r\n";
        const auto tagBytes = attempt->controlLabel_.empty() ? size_t{0} : size_t{8} + attempt->controlLabel_.size();
        if(tagBytes > 4096 || write->line_.size() - tagBytes > 512) { finishControl("refused"); return; }
        {
            std::lock_guard<std::mutex> lock(bufferWriteLock_);
            bufferToWrite_.push_back(std::move(write));
        }
        this->write();
    }

    bool IrcClient::controlReply(const IrcMessage &message, const std::string &label)
    {
        auto scope = attempt_->control_;
        const bool privateLabel = label.starts_with("control-");
        const bool authoritativeEvent = message.command_ == "NICK" || message.command_ == "TOPIC" ||
            message.command_ == "MODE" || message.command_ == "KICK";
        if(!scope || !attempt_->controlDispatched_)
            return privateLabel && !authoritativeEvent;
        const auto &reply = message.params_;
        const bool memberMissing = message.command_ == "441" && (scope->command_ == "MODE" || scope->command_ == "KICK") &&
            scope->current_ && scope->attempt_ == attempt_->echoScope_ && reply.size() >= 4 &&
            Whois::Clock::now() < scope->accepted_ + std::chrono::seconds(8) &&
            sameChannel(reply[0], nickname_) && sameChannel(reply[1], scope->nickname_) && sameChannel(reply[2], scope->channel_);
        if(memberMissing)
        {
            const bool labeled = !label.empty() && label == attempt_->controlLabel_;
            const bool competing = attempt_->retiredControls_.size() >= 32 ||
                std::ranges::any_of(attempt_->retiredControls_, [&](const auto &old) { return (old.command_ == "MODE" || old.command_ == "KICK") && sameChannel(old.channel_, scope->channel_) &&
                    sameChannel(old.recipient_, nickname_) && sameChannel(old.command_ == "MODE" ? old.target_.substr(3) : old.target_, scope->nickname_); }) ||
                std::ranges::any_of(attempt_->startupCommands_.lines(), [&](const auto &line)
                {
                    const auto &p = line.message.params_;
                    return ((boost::iequals(line.message.command_, "MODE") && p.size() == 3 && sameChannel(p[2], scope->nickname_)) ||
                        (boost::iequals(line.message.command_, "KICK") && p.size() >= 2 && sameChannel(p[1], scope->nickname_))) &&
                        sameChannel(p[0], scope->channel_);
                });
            // The server can report the departure before its denial. A matching
            // terminal reply does not need a still-present dispatch member.
            if(labeled || (!attempt_->labelsEnabled_ && label.empty() && !competing))
            { finishControl("refused"); return true; }
        }
        if(!validControlReplyScope(scope)) { finishControl("stale"); return privateLabel && !authoritativeEvent; }
        if(Whois::Clock::now() >= scope->accepted_ + std::chrono::seconds(8))
        { finishControl("unconfirmed"); return privateLabel && !authoritativeEvent; }
        const auto &args = message.params_;
        const bool labeled = !label.empty() && label == attempt_->controlLabel_;
        const bool unique = !ambiguousControl(*scope, attempt_->controlRecipient_, true);
        const bool plain = !attempt_->labelsEnabled_ && label.empty() && unique;
        if(labeled && message.command_ == "ACK")
        {
            attempt_->controlAck_ = true;
            if(attempt_->controlOwnEvent_) finishControl("confirmed");
            return true;
        }
        const bool ownNick = scope->command_ == "NICK" && message.command_ == "NICK" && args.size() == 1 &&
            isMyPrefix(message.prefix_) && args[0] == scope->argument_ &&
            sameChannel(getNicknameFromPrefix(message.prefix_), attempt_->controlRecipient_);
        const bool ownTopic = scope->command_ == "TOPIC" && message.command_ == "TOPIC" && args.size() == 2 &&
            isMyPrefix(message.prefix_) && sameChannel(args[0], scope->channel_) && args[1] == scope->argument_;
        const bool ownMode = scope->command_ == "MODE" && message.command_ == "MODE" && args.size() == 3 &&
            isMyPrefix(message.prefix_) && sameChannel(args[0], scope->channel_) && args[1] == scope->argument_ && sameChannel(args[2], scope->nickname_);
        const bool ownKick = scope->command_ == "KICK" && message.command_ == "KICK" && args.size() >= 2 &&
            isMyPrefix(message.prefix_) && sameChannel(args[0], scope->channel_) && sameChannel(args[1], scope->nickname_);
        if((ownNick || ownTopic || ownMode || ownKick) && (labeled || (label.empty() && unique)))
        {
            // Bind the first positive member event to the dispatched selection.
            // Captured evidence can still finish on ACK/batch after removal.
            if((ownMode || ownKick) && !attempt_->controlOwnEvent_ && !validControlScope(scope))
            { finishControl("stale"); return false; }
            attempt_->controlOwnEvent_ = true;
            if(labeled || plain || attempt_->controlAck_) finishControl("confirmed");
            return false; // Always retain the authoritative identity/roster event.
        }
        if(!labeled && !plain) return privateLabel && !authoritativeEvent;
        const bool recipient = !args.empty() && sameChannel(args[0], nickname_);
        const bool sharedAwayErrorUnique = !std::ranges::any_of(attempt_->retiredControls_, [&](const auto &old)
            { return old.command_ == "AWAY" && sameChannel(old.recipient_, attempt_->controlRecipient_); }) &&
            !std::ranges::any_of(attempt_->startupCommands_.lines(), [](const auto &line)
                { return boost::iequals(line.message.command_, "AWAY"); });
        if(scope->command_ == "NICK")
        {
            if((message.command_ == "432" || message.command_ == "433" || message.command_ == "436" || message.command_ == "437") &&
                args.size() >= 3 && recipient && args[1] == scope->argument_)
            { finishControl("refused"); return true; }
        }
        if(scope->command_ == "AWAY" && recipient)
        {
            if(message.command_ == (scope->argument_.empty() ? "305" : "306"))
            { finishControl("confirmed"); return true; }
            if(message.command_ == "461" && args.size() >= 3 && args[1] == "AWAY" && (labeled || sharedAwayErrorUnique))
            { finishControl("refused"); return true; }
        }
        if(scope->command_ == "INVITE" && message.command_ == "341" && args.size() >= 3 && recipient &&
            sameChannel(args[1], scope->argument_) && sameChannel(args[2], scope->channel_))
        { finishControl("confirmed"); return true; }
        if(!scope->channel_.empty())
        {
            if(scope->command_ == "TOPIC" && message.command_ == "TOPIC" && args.size() == 2 && isMyPrefix(message.prefix_) &&
                sameChannel(args[0], scope->channel_) && args[1] == scope->argument_)
            { finishControl("confirmed"); return false; }
            // Channel-only numerics also answer startup commands and chat. A
            // label establishes ownership; plain evidence needs a unique owner.
            const auto listsTarget = [this](std::string_view value, std::string_view target)
            {
                do
                {
                    const auto comma = value.find(',');
                    if(sameChannel(value.substr(0, comma), target)) return true;
                    if(comma == value.npos) break;
                    value.remove_prefix(comma + 1);
                } while(!value.empty());
                return false;
            };
            const auto startupTargets = [&](const std::string &target)
            {
                return std::ranges::any_of(attempt_->startupCommands_.lines(), [&](const auto &line)
                    { return std::ranges::any_of(line.message.params_, [&](const auto &value) { return listsTarget(value, target); }); });
            };
            const bool startupTarget = startupTargets(scope->channel_);
            const bool ambiguousInviteNick = scope->command_ == "INVITE" && message.command_ == "401" &&
                (startupTargets(scope->argument_) || std::ranges::any_of(attempt_->retiredControls_, [&](const auto &old)
                    { return (old.command_ == "INVITE" || old.command_ == "KICK") && sameChannel(old.target_, scope->argument_); }));
            const bool sendOverlap = (awaitingResponse_ && sameChannel(awaitingResponse_->target_, scope->channel_)) ||
                (activeWrite_ && activeWrite_->callback_ && sameChannel(activeWrite_->target_, scope->channel_));
            const bool retiredTarget = attempt_->retiredControls_.size() >= 32 ||
                std::ranges::any_of(attempt_->retiredControls_, [&](const auto &old) { return sameChannel(old.channel_, scope->channel_); });
            const bool sharedRefusal = args.size() >= 3 && sameChannel(args[1], scope->channel_) &&
                (message.command_ == "403" || message.command_ == "442" || message.command_ == "482");
            const bool inviteRefusal = scope->command_ == "INVITE" && args.size() >= 3 &&
                sameChannel(args[1], scope->argument_) && (message.command_ == "401" ||
                    (message.command_ == "443" && args.size() >= 4 && sameChannel(args[2], scope->channel_)));
            const bool kickRefusal = (scope->command_ == "KICK" || scope->command_ == "MODE") && message.command_ == "441" && args.size() >= 4 &&
                sameChannel(args[1], scope->nickname_) && sameChannel(args[2], scope->channel_);
            const bool inviteOnlyOverlap = std::ranges::any_of(attempt_->retiredControls_, [&](const auto &old)
                { return old.command_ == "INVITE" && sameChannel(old.recipient_, nickname_) &&
                    sameChannel(old.target_, scope->argument_) && sameChannel(old.channel_, scope->channel_); }) ||
                std::ranges::any_of(attempt_->startupCommands_.lines(), [&](const auto &line)
                { const auto &p = line.message.params_; return boost::iequals(line.message.command_, "INVITE") && p.size() == 2 &&
                    sameChannel(p[0], scope->argument_) && sameChannel(p[1], scope->channel_); });
            const bool whoisOverlap = scope->command_ == "INVITE" && message.command_ == "401" &&
                attempt_->whois_.mayOwn401(scope->argument_, [this](auto a, auto b) { return sameChannel(a, b); });
            const bool competing = message.command_ == "443" ? inviteOnlyOverlap || attempt_->retiredControls_.size() >= 32 :
                message.command_ == "401" ? ambiguousInviteNick || whoisOverlap || peerFeedback(scope->argument_) : startupTarget || retiredTarget;
            if(recipient && (sharedRefusal || inviteRefusal || kickRefusal) &&
                (labeled || (!competing && (message.command_ == "482" || !sendOverlap))))
            { finishControl("refused"); return true; }
        }
        const bool numericError = message.command_.size() == 3 && message.command_[0] >= '4' && message.command_[0] <= '5';
        bool numericTarget = scope->channel_.empty();
        if(!numericTarget && args.size() >= 3)
            numericTarget = sameChannel(args[1], scope->channel_) || args[1] == scope->command_ ||
                (scope->command_ == "INVITE" && sameChannel(args[1], scope->argument_)) ||
                ((scope->command_ == "KICK" || scope->command_ == "MODE") && sameChannel(args[1], scope->nickname_) && args.size() >= 4 &&
                    sameChannel(args[2], scope->channel_));
        // 443 has a complete invitee/channel match above; a label alone cannot replace it.
        if(labeled && recipient && numericError && numericTarget && message.command_ != "443")
        { finishControl("refused"); return true; }
        if(message.command_ == "FAIL" && args.size() >= 3 && args[0] == scope->command_ &&
            (labeled || (plain && scope->command_ == "AWAY" && sharedAwayErrorUnique)))
        { finishControl("refused"); return true; }
        return privateLabel && !authoritativeEvent;
    }

    void IrcClient::submitChannelMessage(std::string target, std::string message, SubmissionStartCallback started,
        SubmissionCallback callback, std::string submissionId, int64_t channelId)
    {
        submitMessage(std::move(target), std::move(message), std::nullopt, std::move(started),
            std::move(callback), std::move(submissionId), channelId);
    }

    void IrcClient::submitPeerMessage(std::string target, std::string message, PeerAvailability scope,
        SubmissionStartCallback started, SubmissionCallback callback, std::string submissionId, int64_t conversationId)
    {
        submitMessage(std::move(target), std::move(message), std::move(scope), std::move(started),
            std::move(callback), std::move(submissionId), conversationId);
    }

    void IrcClient::submitMessage(std::string target, std::string message, std::optional<PeerAvailability> peer,
        SubmissionStartCallback started, SubmissionCallback callback, std::string submissionId, int64_t channelId)
    {
        asio::post(ioc_, [self = shared_from_this(), target = std::move(target), message = std::move(message),
            callback = std::move(callback), started = std::move(started), submissionId = std::move(submissionId), channelId, peer = std::move(peer)]() mutable
        {
            auto line = encodeMessage(IrcMessage("PRIVMSG", {target, message})) + "\r\n";
            if(line.size() > 512)
            {
                callback(WriteOutcome::Failed, {}, "The message exceeds the IRC byte limit.");
                return;
            }
            if(self->closed_ || self->quitReady_ || !self->attempt_ || !self->attempt_->registered_ ||
                (peer ? !self->currentPeerScope(*peer, target) : self->findChannel(target) == self->channels_.end()))
            {
                callback(WriteOutcome::Failed, {}, peer ? "The private destination is no longer available on this IRC attempt." :
                    "Not joined to the channel. Submit again after joining.");
                return;
            }
            // An IRC server may omit echoes. Give a new browser send ownership of matching future echoes.
            std::erase_if(self->attempt_->startupEchoes_, [&](const auto &sent) {
                return boost::iequals(sent.command_, "PRIVMSG") && sent.params_.size() == 2 &&
                    self->sameChannel(sent.params_[0], target) && sent.params_[1] == message;
            });
            auto write = std::make_shared<PendingWrite>();
            write->line_ = std::move(line);
            write->target_ = std::move(target);
            write->attempt_ = self->attempt_;
            write->callback_ = std::move(callback);
            write->started_ = std::move(started);
            write->submissionId_ = std::move(submissionId);
            write->channelId_ = channelId;
            write->peer_ = std::move(peer);
            {
                std::lock_guard<std::mutex> lock(self->bufferWriteLock_);
                self->bufferToWrite_.push_back(write);
            }
            self->write();
        });
    }

    void IrcClient::connect(const std::string &host, uint16_t port, std::string encoding,
        std::vector<std::string> nicknames, bool ssl, const ConnectionOptions &options)
    {
        encoding_ = std::move(encoding);
        configureNextConnection(host, port, std::move(nicknames), ssl, options);
        registrationTimeout_ = options.registrationTimeout_;
        startAttempt();
    }

    void IrcClient::configureNextConnection(std::string host, uint16_t port, std::vector<std::string> nicknames, bool ssl,
        ConnectionOptions options)
    {
        // Only the worker changes this pending configuration; the current attempt keeps its snapshot.
        nextHost_.swap(host); nextNicknames_.swap(nicknames);
        nextPort_ = port; nextSsl_ = ssl;
        connectionOptions_ = std::move(options);
    }

    void IrcClient::confirmSubmissionEcho(const std::string &attempt, const std::string &channel, const std::string &id)
    {
        // Called only from the IRC event path after the archive consumed the exact echo reservation.
        if(awaitingResponse_ && attempt_ && attempt_->echoScope_ == attempt && awaitingResponse_->submissionId_ == id &&
            sameChannel(awaitingResponse_->target_, channel))
        {
            awaitingResponse_->echoConfirmed_ = true;
            awaitingResponse_->uncertain_ = false;
        }
    }

    void IrcClient::startAttempt()
    {
        if(quitReady_ || !closed_) return;
        needsAttention_ = false;
        updateConnection(ConnectionInfo::Connecting);
        bool preparingTls = nextSsl_ && !tlsContext_;
        closed_ = false;
        try
        {
            host_ = nextHost_; port_ = nextPort_; nicknameCandidates_ = nextNicknames_;
            if(nicknameCandidates_.empty() || nicknameCandidates_.front().empty())
            {
                failConnection(true, "No preferred nickname is configured.");
                return;
            }
            // Trust settings are unchanged by profile edits, so keep a prepared TLS context across retries.
            if(nextSsl_ && !tlsContext_) tlsContext_ = TcpSslSocket::clientContext(connectionOptions_.caFile_);
            preparingTls = false;
            connected_ = false;
            connectBeginning_ = false;
            currentNicknameIndex_ = 0;
            nickname_.clear();
            serverOptions_.clear();
            channelModes_ = {};
            channelTypes_.clear();
            nicknamePrefixMap_ = DefaultNicknamePrefixMap;
            nicknamePrefixOrder_ = "~&@%+";
            ambiguousFeedbackChannels_.clear();
            channels_.clear();
            retiredNames_.clear();
            departingChannels_.clear();
            cancelJoinRequests();
            {
                std::lock_guard<std::mutex> lock(bufferWriteLock_);
                bufferToWrite_.clear();
            }
            inWrite_ = false;
            auto attempt = std::make_shared<Attempt>(ioc_, nextSsl_ ? tlsContext_ : nullptr, host_);
            attempt->serverPassword_ = connectionOptions_.serverPassword_;
            attempt->nickServ_ = connectionOptions_.nickServ_;
            attempt->startupCommands_ = connectionOptions_.startupCommands_;
            attempt_ = attempt;
            attempt->registrationDeadline_.expires_after(registrationTimeout_);
            attempt->registrationDeadline_.async_wait([self = shared_from_this(), attempt](const std::error_code &ec)
            {
                if(ec || self->attempt_ != attempt || self->quitReady_ || attempt->registered_) return;
                self->failConnection(false, "IRC registration timed out. Retrying automatically.");
            });

            attempt->resolver_.async_resolve(host_, fmt::format_int(port_).str(),
                [self = shared_from_this(), attempt](const std::error_code &ec, asio::ip::tcp::resolver::results_type endpoints)
                {
                    self->handleResolve(attempt, ec, std::move(endpoints));
                });
        }
        catch(const std::exception &)
        {
            failConnection(true, preparingTls ?
                "TLS trust settings could not be loaded. Check the configured certificate authority." :
                "The IRC connection could not be initialized. Check the saved connection settings.");
        }
    }

    void IrcClient::handleResolve(const std::shared_ptr<Attempt> &attempt, const std::error_code &ec,
        asio::ip::tcp::resolver::results_type endpoints)
    {
        if(attempt_ != attempt || closed_) return;
        if(ec)
        {
            failConnection(false, "The server address could not be resolved. Retrying automatically.");
            return;
        }
        attempt->socket_->asyncConnect(std::move(endpoints),
            [self = shared_from_this(), attempt](const std::error_code &connectError, asio::ip::tcp::endpoint)
            {
                if(self->attempt_ != attempt || self->closed_) return;
                if(connectError)
                {
                    const auto failure = attempt->socket_->connectFailure();
                    if(failure == SocketBase::ConnectFailure::Certificate)
                        self->failConnection(true, "TLS certificate verification failed. Check the server hostname and trusted certificate authority.");
                    else if(failure == SocketBase::ConnectFailure::TlsHandshake)
                        self->failConnection(false, "The TLS handshake could not be completed. Retrying automatically.");
                    else
                        self->failConnection(false, "The server connection could not be established. Retrying automatically.");
                    return;
                }
                self->connected_ = true;
                self->connectBeginning_ = true;
                if(!attempt->serverPassword_.empty())
                    self->sendMessage(IrcMessage("PASS", {attempt->serverPassword_}));
                self->sendMessage(IrcMessage("CAP", {"LS", "302"}));
                self->sendMessage(IrcMessage("USER", {self->nicknameCandidates_[0], "0", "*", self->nicknameCandidates_[0]}));
                self->nickname(self->nicknameCandidates_[0]);
                self->read();
            });
    }

    void IrcClient::tryNextNickname()
    {
        ++ currentNicknameIndex_;
        if(nicknameCandidates_.size() <= currentNicknameIndex_)
        {
            failConnection(true, "All configured nicknames were refused. Change the preferred nickname and retry.");
            return;
        }

        nickname(nicknameCandidates_[currentNicknameIndex_]);
    }

    void IrcClient::read()
    {
        auto attempt = attempt_;
        if(!attempt || closed_ || attempt->writeFailed_) return;
        attempt->socket_->asyncReadSome(asio::buffer(attempt->buffer_),
            [self = shared_from_this(), attempt](const std::error_code &ec, size_t count)
            {
                self->handleRead(attempt, ec, count);
            });
    }

    bool IrcClient::validPeerTarget(const std::string &nickname) const
    {
        const std::string_view types = serverOptions_.contains("CHANTYPES") ? std::string_view(channelTypes_) : std::string_view("#&+!");
        return Whois::validNickname(nickname) && types.find(nickname.front()) == std::string_view::npos &&
            !sameChannel(nickname, nickname_) && !boost::iequals(nickname, "NickServ");
    }

    bool IrcClient::currentPeerReceipt(const PersonalMessageArgs &args) const
    {
        return attempt_ && !closed_ && attempt_->registered_ && args.attempt_ == attempt_->echoScope_ &&
            args.caseMapping_ == caseMapping() && validPeerTarget(args.peer_);
    }

    void IrcClient::submitNotice(std::string target, std::string text, std::string attempt, Whois::Clock::time_point deadline,
        std::function<bool()> authorized, std::function<std::optional<int64_t>(const std::string &)> resolveChannel,
        std::function<void(NoticeWriteResult)> completed)
    {
        if(!attempt_ || closed_ || quitReady_ || attempt_->writeFailed_ || attempt_->echoScope_ != attempt ||
            connectionInfo().state_ != ConnectionInfo::Connected)
        {
            completed({NoticeOutcome::Rejected, "unavailable"});
            return;
        }
        const auto channel = validNoticeChannel(target);
        auto command = IrcMessage("NOTICE", {target, std::move(text)});
        auto line = encodeMessage(command) + "\r\n";
        command.prefix_ = nickname_;
        if((!channel && !validPeerTarget(target)) || !validNoticeText(command.params_[1]) ||
            protectedNotice(command, target) || line.size() > 512)
        {
            completed({NoticeOutcome::Rejected, "invalid_content"});
            return;
        }

        auto message = std::make_shared<PendingWrite>();
        message->line_ = std::move(line); message->attempt_ = attempt_; message->target_ = std::move(target);
        auto &notice = message->notice_.emplace(ioc_);
        notice.command_ = std::move(command); notice.authorized_ = std::move(authorized);
        notice.resolveChannel_ = std::move(resolveChannel);
        notice.mappingGeneration_ = mappingGeneration_;
        try
        {
            if(!notice.authorized_() || Whois::Clock::now() >= deadline)
            {
                completed({NoticeOutcome::Rejected, "stale_scope"});
                return;
            }
            if(channel)
            {
                notice.channel_ = notice.resolveChannel_(message->target_);
                notice.membership_ = noticeMembership(message->target_);
                if(!notice.channel_ || *notice.channel_ <= 0 || !notice.membership_)
                {
                    completed({NoticeOutcome::Rejected, "notice_destination_unavailable"});
                    return;
                }
            }
        }
        catch(const std::exception &)
        {
            completed({NoticeOutcome::Rejected, "unavailable"});
            return;
        }
        constexpr size_t maxPendingNotices = 16;
        {
            std::unique_lock<std::mutex> lock(bufferWriteLock_);
            const auto queued = std::ranges::count_if(bufferToWrite_, [](const auto &item) { return bool(item->notice_); });
            const auto active = activeWrite_ && activeWrite_->notice_ ? 1 : 0;
            if(static_cast<size_t>(queued + active) >= maxPendingNotices)
            {
                lock.unlock();
                completed({NoticeOutcome::Rejected, "notice_busy"});
                return;
            }
            notice.completed_ = std::move(completed);
            bufferToWrite_.push_back(message);
        }
        notice.deadline_ = deadline;
        notice.timer_.expires_at(deadline);
        notice.timer_.async_wait([self = weak_from_this(), queued = std::weak_ptr<PendingWrite>(message)](const auto &ec)
        {
            if(ec) return;
            const auto client = self.lock();
            const auto write = queued.lock();
            if(!client || !write) return;
            {
                std::lock_guard<std::mutex> lock(client->bufferWriteLock_);
                const auto found = std::ranges::find(client->bufferToWrite_, write);
                if(found == client->bufferToWrite_.end()) return;
                client->bufferToWrite_.erase(found);
            }
            client->completeNotice(*write, NoticeOutcome::Rejected, "notice_expired");
        });
        write();
    }

    uint64_t IrcClient::noticeMembership(const std::string &target) const
    {
        uint64_t membership = 0;
        for(const auto &[channel, state] : channels_)
        {
            if(!sameChannel(channel, target)) continue;
            if(membership) return 0;
            membership = state.topicMembership_;
        }
        if(std::ranges::any_of(departingChannels_, [&](const auto &name) { return sameChannel(name, target); })) return 0;
        return membership;
    }

    const char *IrcClient::prepareNotice(PendingWrite &message)
    {
        auto &notice = *message.notice_;
        if(Whois::Clock::now() >= notice.deadline_) return "notice_expired";
        if(message.attempt_ != attempt_ || !attempt_->registered_ || quitReady_ ||
            connectionInfo().state_ != ConnectionInfo::Connected || notice.mappingGeneration_ != mappingGeneration_)
            return "stale_scope";
        try
        {
            notice.command_.prefix_ = nickname_;
            if(notice.channel_ && (!validNoticeChannel(message.target_) ||
                noticeMembership(message.target_) != notice.membership_ ||
                notice.resolveChannel_(message.target_) != notice.channel_)) return "stale_scope";
            if((!notice.channel_ && !validPeerTarget(message.target_)) || protectedNotice(notice.command_, message.target_))
                return "invalid_content";
            if(!notice.authorized_()) return "stale_scope";
        }
        catch(const std::exception &) { return "unavailable"; }
        if(Whois::Clock::now() >= notice.deadline_) return "notice_expired";

        auto &sequence = attempt_->noticeSequence_;
        if((attempt_->labelsEnabled_ && sequence == std::numeric_limits<uint64_t>::max()) ||
            !reserveNoticeDispatch(message.target_, false)) return "notice_busy";
        notice.caseMapping_ = caseMapping();
        if(attempt_->labelsEnabled_)
            message.line_ = "@label=notice-" + compactHex(attempt_->echoScope_) + "-" + std::to_string(++sequence) + " " + message.line_;
        return nullptr;
    }

    void IrcClient::completeNotice(PendingWrite &message, NoticeOutcome outcome, const char *error)
    {
        auto &notice = *message.notice_;
        notice.timer_.cancel();
        auto completed = std::move(notice.completed_);
        if(completed)
            completed({outcome, error, std::move(message.nickname_), std::move(message.target_),
                std::move(notice.caseMapping_), notice.channel_});
    }

    bool IrcClient::reserveNoticeDispatch(const std::string &wireTarget, bool startup)
    {
        const auto mapping = caseMapping();
        const auto &userhost = attempt_->noticeSelfUserhost_;
        auto &aliases = attempt_->noticeAliases_;
        const bool newAlias = std::ranges::none_of(aliases, [&](const auto &old)
            { return old.nickname_ == nickname_ && old.mapping_ == mapping && old.userhost_ == userhost; });
        if(newAlias && aliases.size() >= NoticeAliasLimit && !startup) return false;
        if(!attempt_->reserveNoticeTargets(attempt_->noticeDestinations_, wireTarget, mapping, true)) return false;
        if(newAlias)
        {
            if(aliases.size() < NoticeAliasLimit) aliases.push_back({nickname_, mapping, userhost});
            else if(!attempt_->conservativeNoticeReceipts_)
            {
                attempt_->conservativeNoticeReceipts_ = true;
                attempt_->noticeFallbackUserhost_ = userhost;
            }
        }
        return true;
    }

    void IrcClient::observeNoticeIdentity(const std::string &prefix)
    {
        const auto userhost = noticeUserhost(prefix);
        if(userhost.empty()) return;
        attempt_->noticeSelfUserhost_ = userhost;
        if(attempt_->conservativeNoticeReceipts_ && attempt_->noticeFallbackUserhost_ != userhost)
            attempt_->noticeFallbackUserhost_.clear(); // Earlier unrecorded writers can no longer be ruled out by userhost.
        auto &aliases = attempt_->noticeAliases_;
        std::vector<Attempt::NoticeAlias> additions;
        for(auto &alias : aliases)
        {
            if(!sameChannel(alias.nickname_, nickname_) &&
                ircNicknameKey(alias.nickname_, alias.mapping_) != ircNicknameKey(nickname_, alias.mapping_)) continue;
            if(alias.userhost_.empty()) alias.userhost_ = userhost;
            const auto known = [&](const auto &entry)
                { return entry.nickname_ == alias.nickname_ && entry.mapping_ == alias.mapping_ && entry.userhost_ == userhost; };
            if(std::ranges::none_of(aliases, known) && std::ranges::none_of(additions, known))
                additions.push_back({alias.nickname_, alias.mapping_, std::string(userhost)});
        }
        if(aliases.size() + additions.size() <= NoticeAliasLimit)
            for(auto &entry : additions) aliases.push_back(std::move(entry));
        else
        {
            // Keep all known writers when a host change adds more identities than can be retained.
            attempt_->conservativeNoticeReceipts_ = true;
            attempt_->noticeFallbackUserhost_.clear();
        }
    }

    bool IrcClient::noticeFeedback(const IrcMessage &message, const std::string &label)
    {
        const auto &command = message.command_;
        const bool labeledResponse = boost::iequals(command, "NOTICE") || command == "ACK" ||
            command == "FAIL" || command == "WARN" || command == "NOTE" || command == "716" ||
            (command.size() == 3 && command[0] >= '4' && command[0] <= '5');
        if(labeledResponse && !label.empty() && attempt_->noticeSequence_)
        {
            const auto prefix = "notice-" + compactHex(attempt_->echoScope_) + "-";
            if(label.starts_with(prefix))
            {
                uint64_t sequence = 0;
                const auto parsed = std::from_chars(label.data() + prefix.size(), label.data() + label.size(), sequence);
                if(parsed.ec == std::errc{} && parsed.ptr == label.data() + label.size() &&
                    sequence && sequence <= attempt_->noticeSequence_) return true;
            }
        }
        if(boost::iequals(message.command_, "FAIL") && !message.params_.empty() && boost::iequals(message.params_.front(), "NOTICE"))
            return true;
        if(!label.empty()) return false;
        if(command != "401" && command != "403" && command != "404" && command != "407" &&
            command != "413" && command != "414" && command != "415" && command != "442" &&
            command != "716") return false;
        // The membership path also accepts numerics without trailing explanatory text.
        if(message.params_.size() < 2 || message.params_[1].empty()) return false;
        const auto &target = message.params_[1];
        const auto mapping = caseMapping();
        const auto owner = std::ranges::find_if(attempt_->noticeDestinations_, [&](const auto &entry)
            { return entry.matches(target, mapping); });
        if(owner == attempt_->noticeDestinations_.end()) return false;

        // A chat response barrier cannot attribute this error. Leave any membership,
        // WHOIS or control operation waiting for independently attributed evidence.
        for(const auto &chat : {activeWrite_, awaitingResponse_})
            if(chat && chat->callback_ && !chat->echoConfirmed_ && owner->matches(chat->target_, mapping))
                chat->noticeFeedbackAmbiguous_ = true;
        return true;
    }

    bool IrcClient::validNoticeChannel(const std::string &target) const
    {
        if(!validJoinTarget(target) || target.find_first_of("*?") != target.npos) return false;
        const auto status = serverOptions_.find("STATUSMSG");
        const std::string_view prefixes = status == serverOptions_.end() ? std::string_view("@+%&~") : status->second;
        const std::string_view types = serverOptions_.contains("CHANTYPES") ? std::string_view(channelTypes_) : std::string_view("#&+!");
        return prefixes.find(target.front()) == prefixes.npos || types.find(target[1]) == types.npos;
    }

    bool IrcClient::protectedNotice(const IrcMessage &message, const std::string &otherParty) const
    {
        if(reflectsCredential(message)) return true;
        const auto mapping = caseMapping();
        if(std::ranges::any_of(attempt_->noticeServices_, [&](const auto &entry) { return entry.matches(otherParty, mapping); }))
            return true;
        const auto contains = [&](std::string_view value)
        {
            return message.prefix_.find(value) != std::string::npos ||
                std::ranges::any_of(message.params_, [&](const auto &field) { return field.find(value) != field.npos; }) ||
                std::ranges::any_of(message.tags_, [&](const auto &tag) { return tag.second.find(value) != tag.second.npos; });
        };
        for(const auto &request : joinRequests_)
            if(!request->key_.empty() && contains(request->key_)) return true;

        for(const auto &line : attempt_->startupCommands_.lines())
        {
            const auto &args = line.message.params_;
            if(contains(line.wire)) return true;
            const bool chat = boost::iequals(line.message.command_, "PRIVMSG") || boost::iequals(line.message.command_, "NOTICE");
            if(chat && args.size() == 2)
            {
                const auto credential = startupNoticeCredential(args[1]);
                if(credential.empty()) continue;
                if(contains(credential)) return true;
                std::vector<std::string> targets;
                boost::split(targets, args[0], boost::is_any_of(","));
                if(std::ranges::any_of(targets, [&](const auto &target)
                {
                    // RFC1459 folding includes the equivalences of the narrower mappings.
                    return sameChannel(target, otherParty) || (attempt_->noticeServicesSaturated_ &&
                        ircNicknameKey(target, "rfc1459") == ircNicknameKey(otherParty, "rfc1459"));
                }))
                    return true;
            }
            else if(boost::iequals(line.message.command_, "JOIN") && args.size() >= 2)
            {
                std::vector<std::string> keys;
                boost::split(keys, args[1], boost::is_any_of(","));
                if(std::ranges::any_of(keys, [&](const auto &key) { return !key.empty() && contains(key); })) return true;
            }
            else if((boost::iequals(line.message.command_, "PASS") || boost::iequals(line.message.command_, "AUTHENTICATE")) &&
                !args.empty() && !args.back().empty() && args.back() != "+" && args.back() != "*" && contains(args.back()))
                return true;
            else if(boost::iequals(line.message.command_, "OPER") && args.size() >= 2 && !args[1].empty() && contains(args[1]))
                return true;
            else if(boost::iequals(line.message.command_, "WEBIRC") && !args.empty() && !args[0].empty() && contains(args[0]))
                return true;
        }
        return false;
    }

    void IrcClient::receiveNotice(const IrcMessage &message)
    {
        if(!attempt_->registered_ || !attempt_->expectedAccount_.empty() || message.params_.size() != 2 ||
            !validNoticeText(message.params_[1])) return;
        const auto &target = message.params_[0];
        const auto sender = getNicknameFromPrefix(message.prefix_);
        const auto userhost = noticeUserhost(message.prefix_);
        if(!validPeerTarget(sender) || userhost.empty() || sameChannel(sender, attempt_->welcomeServer_) ||
            protectedNotice(message, sender)) return;
        const auto possibleEcho = std::ranges::any_of(attempt_->noticeAliases_, [&](const auto &alias)
        {
            const bool sameNick = sameChannel(sender, alias.nickname_) ||
                ircNicknameKey(sender, alias.mapping_) == ircNicknameKey(alias.nickname_, alias.mapping_);
            return sameNick && (alias.userhost_.empty() || alias.userhost_ == userhost);
        });
        if(possibleEcho || (attempt_->conservativeNoticeReceipts_ &&
            (attempt_->noticeFallbackUserhost_.empty() || attempt_->noticeFallbackUserhost_ == userhost))) return;

        const auto &body = message.params_[1];
        if(sameChannel(target, nickname_) && Whois::validNickname(target))
            onNotice(NoticeArgs{shared_from_this(), sender, body, std::nullopt, caseMapping()});
        else if(validNoticeChannel(target) && findChannel(target) != channels_.end())
            onNotice(NoticeArgs{shared_from_this(), sender, body, target, caseMapping()});
    }

    bool IrcClient::privateChat(const IrcMessage &message) const
    {
        if(message.command_ != "PRIVMSG" && message.command_ != "NOTICE") return false;
        if(message.params_.empty() || message.params_[0].empty() || message.params_[0].find(',') != std::string::npos) return true;
        const std::string_view types = serverOptions_.contains("CHANTYPES") ? std::string_view(channelTypes_) : std::string_view("#&+!");
        return types.find(message.params_[0].front()) == std::string_view::npos;
    }

    std::optional<IrcClient::PersonalMessageArgs> IrcClient::classifyPersonalMessage(const IrcMessage &message, const std::string &label)
    {
        if(!attempt_ || !attempt_->registered_ || message.command_ != "PRIVMSG" || message.params_.size() != 2 || !privateChat(message))
            return std::nullopt;
        const auto &body = message.params_[1];
        if(body.empty() || body.find_first_of(std::string("\0\r\n", 3)) != body.npos ||
            (body.find('\x01') != body.npos && !ircActionText(body))) return std::nullopt;
        try { decodeUtf8(body); decodeUtf8(message.prefix_); } catch(const std::exception &) { return std::nullopt; }
        const auto sender = getNicknameFromPrefix(message.prefix_);
        if(!Whois::validNickname(sender) || boost::iequals(sender, "NickServ")) return std::nullopt;
        const bool own = isMyPrefix(message.prefix_);
        // A server may omit userhost. Nick syntax excludes hostnames; the welcome server
        // and service/startup claims remain server traffic even when its name is one label.
        if(message.prefix_ == sender && !own && sameChannel(sender, attempt_->welcomeServer_)) return std::nullopt;
        if(message.prefix_ != sender)
        {
            const auto bang = message.prefix_.find('!'), at = message.prefix_.find('@');
            if(bang != sender.size() || at == std::string::npos || at <= bang + 1 || at + 1 == message.prefix_.size() ||
                message.prefix_.find('!', bang + 1) != std::string::npos || message.prefix_.find('@', at + 1) != std::string::npos)
                return std::nullopt;
        }
        const auto &target = message.params_[0];
        const auto peer = own ? target : sender;
        if(!validPeerTarget(peer) || (!own && !sameChannel(target, nickname_))) return std::nullopt;
        PersonalMessageArgs args{shared_from_this(), sender, body, peer, attempt_->echoScope_, caseMapping(), own,
            own && attempt_->labelsEnabled_ ? label : std::string{}};
        args.labeled_ = !args.label_.empty();
        if(args.labeled_ && label.size() == 60 && label.starts_with(compactHex(attempt_->echoScope_)))
        {
            const auto parsed = std::from_chars(label.data() + 22, label.data() + 38, args.echoConversationId_, 16);
            if(parsed.ec == std::errc{} && parsed.ptr == label.data() + 38 && args.echoConversationId_ > 0)
                args.echoSubmission_ = expandHex(label.substr(38));
        }
        return args;
    }

    IrcMessage IrcClient::messageForDisplay(const IrcMessage &message) const
    {
        if(attempt_ && !attempt_->registered_)
            return IrcMessage(message.command_, {"IRC registration response details omitted."});
        const bool privateFailure = joinRefusal(message) || (message.command_ == "FAIL" &&
            (message.params_.empty() || message.params_[0] != "PRIVMSG"));
        const bool feedback = message.command_ == "FAIL" || message.command_ == "716" ||
            (message.command_.size() == 3 && message.command_.front() >= '4' && message.command_.front() <= '5');
        if(!privateFailure && !(feedback && (reflectsCredential(message) || reflectsStartupCommand(message)))) return message;
        // Copy only a recognized membership target; the server can reflect a key in any other field.
        std::string channel;
        const auto target = feedbackTarget(message);
        if(auto request = findJoinRequest(target)) channel = request->channel_;
        else
        {
            const auto joined = std::ranges::find_if(channels_, [this, &target](const auto &entry)
                { return sameChannel(entry.first, target); });
            if(joined != channels_.end()) channel = joined->first;
            else if(auto departing = std::ranges::find_if(departingChannels_, [this, &target](const auto &entry)
                { return sameChannel(entry, target); }); departing != departingChannels_.end()) channel = *departing;
        }
        if(!privateFailure)
        {
            if(message.command_ == "FAIL")
                return IrcMessage("FAIL", {"PRIVMSG", "REFUSED", channel, "Service response details omitted."});
            return IrcMessage(message.command_, {"", channel, "Service response details omitted."});
        }
        if(message.command_ == "FAIL")
        {
            if(!message.params_.empty() && message.params_[0] == "PART")
                return IrcMessage("FAIL", {"PART", "PART_REFUSED", channel, "The server refused the channel departure."});
            return IrcMessage("FAIL", {"JOIN", "JOIN_REFUSED", channel, "The server refused the channel join."});
        }
        return IrcMessage(message.command_, {"", channel, "The server refused the channel join."});
    }

    std::string IrcClient::messageForLog(const IrcMessage &message) const
    {
        if(privateChat(message)) return message.command_ + " :Private message details omitted.";
        if(boost::iequals(message.command_, "WHOIS")) return "WHOIS :[redacted]";
        if(Whois::detailNumeric(message.command_)) return message.command_ + " :WHOIS details omitted.";
        // Rejection text can quote private chat even after its labeled request has completed.
        if(message.command_ == "401") return "401 :IRC feedback details omitted.";
        if(message.command_ == "PRIVMSG" && !message.params_.empty() && sameChannel(message.params_.front(), "NickServ"))
            return "PRIVMSG NickServ :[redacted]";
        if(attempt_ && !attempt_->registered_)
            return message.command_ + " :IRC registration response details omitted.";
        if(message.command_ == "353") return "353 :NAMES details omitted.";
        if(message.command_ == "ERROR") return "ERROR :The IRC server closed the connection.";
        if(!message.command_.empty() && message.command_.front() >= '0' && message.command_.front() <= '9' && reflectsCredential(message))
            return message.command_ + " :Service response details omitted.";
        auto safe = messageForDisplay(message);
        if(joinRefusal(message) || message.command_ == "FAIL")
            return message.command_ + " :Server refusal details omitted.";
        else if(message.command_ == "324" || (message.command_ == "MODE" && message.params_.size() > 1 &&
            message.params_[1].find('k') != std::string::npos))
            return message.command_ + " :Channel mode details omitted.";
        else if(message.command_ == "PASS" || message.command_ == "AUTHENTICATE")
            return message.command_ + " :[redacted]";
        else if(message.command_ == "JOIN" && safe.params_.size() > 1)
        {
            safe.params_.resize(1);
            safe.params_.push_back("[redacted]");
        }
        return encodeMessage(safe);
    }

    void IrcClient::sendMessage(const IrcMessage &message, std::shared_ptr<JoinRequest> joinRequest)
    {
        if(closed_ || !attempt_) return;
        Log::instance().info("{}>>> {}", nickname_, messageForLog(message));
        queueLine(encodeMessage(message), std::move(joinRequest), false);
    }

    void IrcClient::queueLine(std::string line, std::shared_ptr<JoinRequest> joinRequest, bool startup)
    {
        {
            std::lock_guard<std::mutex> lock(bufferWriteLock_);
            auto write = std::make_shared<PendingWrite>();
            write->line_ = std::move(line) + "\r\n";
            write->startup_ = startup;
            write->attempt_ = attempt_;
            write->joinRequest_ = std::move(joinRequest);
            bufferToWrite_.push_back(std::move(write));
        }
        write();
    }

    bool IrcClient::currentMemberScope(const std::shared_ptr<WhoisScope> &scope)
    {
        return validWhoisScope(scope);
    }

    bool IrcClient::validWhoisScope(const std::shared_ptr<WhoisScope> &scope)
    {
        if(!scope || !scope->current_ || !attempt_ || closed_ || quitReady_ || !attempt_->registered_ ||
            scope->attempt_ != attempt_->echoScope_) return false;
        const auto channel = findChannel(scope->channel_);
        if(channel == channels_.end() || !scope->membership_ || channel->second.topicMembership_ != scope->membership_) return false;
        if(scope->mappingGeneration_ != mappingGeneration_ || channel->second.rosterState_ != "ready" ||
            std::ranges::any_of(departingChannels_, [this, &scope](const auto &name) { return sameChannel(name, scope->channel_); })) return false;
        const auto member = channel->second.participants_.find(nicknameKey(scope->nickname_));
        if(member == channel->second.participants_.end() || member->second.token_ != scope->memberToken_ ||
            member->second.nickname_ != scope->nickname_ || scope->memberToken_.empty()) return false;
        try { return scope->valid_ && scope->valid_(); }
        catch(const std::exception &) { return false; }
    }

    void IrcClient::cancelWhois(const std::shared_ptr<WhoisScope> &scope)
    {
        if(scope) scope->current_ = false;
        if(!attempt_ || attempt_->whoisScope_ != scope) return;
        attempt_->whois_.cancel();
        attempt_->whoisScope_.reset();
        attempt_->whoisCallback_ = {};
        attempt_->whoisTimer_.cancel();
        asio::post(ioc_, [self = shared_from_this()] { self->write(); });
    }

    void IrcClient::completeWhois(Whois::Result result)
    {
        if(!attempt_) return;
        const auto scope = std::move(attempt_->whoisScope_);
        const auto callback = std::move(attempt_->whoisCallback_);
        attempt_->whoisTimer_.cancel();
        if(callback && validWhoisScope(scope)) callback(std::move(result));
        asio::post(ioc_, [self = shared_from_this()] { self->write(); });
    }

    void IrcClient::requestWhois(std::shared_ptr<WhoisScope> scope, std::function<void(Whois::Result)> callback)
    {
        if(!validWhoisScope(scope)) { callback(Whois::Result{"whois_stale"}); return; }
        auto attempt = attempt_;
        if(!attempt->labelsEnabled_ && (inviteFeedback(scope->nickname_) || peerFeedback(scope->nickname_)))
        { callback(Whois::Result{"whois_draining"}); return; }
        std::string label;
        if(attempt->labelsEnabled_)
        {
            if(attempt->whoisSequence_ == std::numeric_limits<uint64_t>::max())
            { callback(Whois::Result{"whois_refused"}); return; }
            label = "whois-" + attempt->echoScope_ + "-" + std::to_string(++attempt->whoisSequence_);
        }
        const auto now = Whois::Clock::now();
        const auto error = attempt->whois_.begin(scope->nickname_, label, scope->accepted_, now,
            [this](auto a, auto b) { return sameChannel(a, b); }, caseMapping());
        if(error) { callback(Whois::Result{error}); return; }
        attempt->whoisScope_ = scope;
        attempt->whoisCallback_ = std::move(callback);
        attempt->whoisTimer_.expires_at(scope->accepted_ + std::chrono::seconds(8));
        attempt->whoisTimer_.async_wait([self = shared_from_this(), attempt, scope](const auto &ec)
        {
            if(ec || self->attempt_ != attempt || attempt->whoisScope_ != scope) return;
            if(auto result = attempt->whois_.expire(Whois::Clock::now())) self->completeWhois(std::move(*result));
        });
        // Revalidated again immediately before asyncWrite. This is the only accepted
        // query; normal protocol traffic can proceed while its replies are pending.
        auto message = std::make_shared<PendingWrite>();
        message->whois_ = scope; message->attempt_ = attempt;
        message->line_ = (label.empty() ? "" : "@label=" + label + " ") + "WHOIS " + scope->nickname_ + "\r\n";
        {
            std::lock_guard<std::mutex> lock(bufferWriteLock_);
            bufferToWrite_.push_back(std::move(message));
        }
        write();
    }

    void IrcClient::write()
    {
        std::lock_guard<std::mutex> lock(writeLock_);
        auto attempt = attempt_;
        if(closed_ || !attempt || attempt->writeFailed_) return;

        if(inWrite_.exchange(true))
        {
            return;
        }

        const auto eligible = [this](const auto &entry)
        {
            if(awaitingResponse_ && (entry->callback_ || entry->control_)) return false;
            if(!attempt_->labelsEnabled_)
            {
                // Reserve the nickname for the sole plain WHOIS/INVITE before
                // a queued peer write. Its own deadline bounds that reservation.
                if(entry->peer_ && ((attempt_->whois_.pending() &&
                    sameChannel(attempt_->whois_.nickname(), entry->target_)) ||
                    (attempt_->control_ && attempt_->control_->command_ == "INVITE" &&
                        sameChannel(attempt_->control_->argument_, entry->target_)))) return false;
                if(entry->whois_ && ((awaitingResponse_ && awaitingResponse_->peer_ &&
                    sameChannel(awaitingResponse_->target_, entry->whois_->nickname_)) ||
                    (activeWrite_ && activeWrite_->peer_ && sameChannel(activeWrite_->target_, entry->whois_->nickname_)))) return false;
            }
            // Plain channel controls and chat share absence numerics. Do not put
            // both on the wire for the same channel without label attribution.
            return !entry->callback_ || !attempt_->control_ || !attempt_->controlDispatched_ || attempt_->labelsEnabled_ ||
                attempt_->control_->channel_.empty() || !sameChannel(entry->target_, attempt_->control_->channel_);
        };
        std::shared_ptr<PendingWrite> message;
        {
            std::lock_guard<std::mutex> lock(bufferWriteLock_);
            auto next = std::ranges::find_if(bufferToWrite_, eligible);
            if(next != bufferToWrite_.end())
            {
                message = std::move(*next);
                bufferToWrite_.erase(next);
            }
        }

        while(message)
        {
            if(message->notice_)
            {
                if(const auto error = prepareNotice(*message)) completeNotice(*message, NoticeOutcome::Rejected, error);
                else
                {
                    message->notice_->timer_.cancel();
                    break;
                }
            }
            else if(message->control_)
            {
                if(attempt->control_ != message->control_) {} // Retired before reaching the wire.
                else if(!validControlScope(message->control_)) finishControl("stale");
                else if(Whois::Clock::now() >= message->control_->accepted_ + std::chrono::seconds(8)) finishControl("unconfirmed");
                else if(ambiguousControl(*message->control_, nickname_) ||
                    (!attempt->labelsEnabled_ && message->control_->command_ == "INVITE" &&
                        peerFeedback(message->control_->argument_))) finishControl("unconfirmed");
                else
                {
                    attempt->controlRecipient_ = nickname_; attempt->controlDispatched_ = true;
                    break;
                }
            }
            else if(message->whois_)
            {
                if(attempt->whoisScope_ != message->whois_ || !validWhoisScope(message->whois_))
                    cancelWhois(message->whois_);
                else if(!attempt->labelsEnabled_ && (inviteFeedback(message->whois_->nickname_) || peerFeedback(message->whois_->nickname_)))
                {
                    attempt->whois_.cancel(); completeWhois(Whois::Result{"whois_draining"});
                }
                else if(attempt->whois_.dispatch(Whois::Clock::now())) break;
                else if(auto result = attempt->whois_.expire(Whois::Clock::now())) completeWhois(std::move(*result));
            }
            else if(!message->callback_) break;
            else if(message->attempt_ != attempt || quitReady_ || !attempt->registered_ ||
                (message->peer_ ? !currentPeerScope(*message->peer_, message->target_) : findChannel(message->target_) == channels_.end()))
                message->callback_(WriteOutcome::Failed, {}, message->peer_ ?
                    "The private destination is no longer available on this IRC attempt." : "Not joined to the channel. Submit again after joining.");
            else if(attempt->sendOrder_ == std::numeric_limits<int64_t>::max() ||
                !message->started_(attempt->echoScope_, ++attempt->sendOrder_, nickname_))
                message->callback_(WriteOutcome::Failed, {}, "The submission could not be prepared. Keep the draft and try again.");
            else break;
            std::lock_guard<std::mutex> bufferLock(bufferWriteLock_);
            message.reset();
            const auto next = std::ranges::find_if(bufferToWrite_, eligible);
            if(next != bufferToWrite_.end())
            {
                message = std::move(*next);
                bufferToWrite_.erase(next);
            }
        }
        if(message)
        {
            message->nickname_ = nickname_;
            if(message->callback_)
            {
                // Fixed widths retain both random identities and the full channel identity within the 64-byte label limit.
                const auto submission = compactHex(message->submissionId_);
                message->barrier_ = message->channelId_ > 0 && !submission.empty() ?
                    compactHex(attempt->echoScope_) + std::format("{:016x}", message->channelId_) + submission :
                    attempt->echoScope_ + "-" + std::to_string(attempt->sendOrder_);
                message->labeled_ = attempt->labelsEnabled_;
                if(message->peer_)
                {
                    message->peerFeedback_.nickname_ = message->target_;
                    message->peerFeedback_.observe(caseMapping());
                }
                if(attempt->labelsEnabled_) message->line_ = "@label=" + message->barrier_ + " " + message->line_;
            }
            if(message->startup_)
            {
                const auto &lines = attempt->startupCommands_.lines();
                if(attempt->startupWritten_ < lines.size())
                {
                    const auto &command = lines[attempt->startupWritten_].message;
                    const auto &args = command.params_;
                    const bool notice = boost::iequals(command.command_, "NOTICE");
                    const bool service = (notice || boost::iequals(command.command_, "PRIVMSG")) &&
                        args.size() == 2 && !startupNoticeCredential(args[1]).empty();
                    if(service && !attempt->noticeServicesSaturated_ &&
                        !attempt->reserveNoticeTargets(attempt->noticeServices_, args[0], caseMapping(), false))
                        attempt->noticeServicesSaturated_ = true;
                    if(notice && !args.empty() && !reserveNoticeDispatch(args[0], true))
                    {
                        attempt->writeFailed_ = true;
                        inWrite_ = false;
                        asio::post(ioc_, [self = shared_from_this(), attempt]
                        {
                            if(self->attempt_ == attempt)
                                self->failConnection(true, "Startup command destinations exceed the notice protection limit.");
                        });
                        return;
                    }
                    attempt->whois_.startup(command, caseMapping());
                }
            }
            activeWrite_ = message;

            attempt->socket_->asyncWrite(
                asio::buffer(message->line_),
                [self = shared_from_this(), attempt, message](const std::error_code &ec, size_t count)
                {
                    self->handleWrite(attempt, ec, count);
                }
            );
        }
        else
        {
            inWrite_ = false;
        }
    }

    void IrcClient::close()
    {
        if(quitReady_)
            return;
        cancelWhois(attempt_ ? attempt_->whoisScope_ : nullptr);
        quitReady_ = true;
        ++retryGeneration_;
        updateConnection(ConnectionInfo::Stopped);
        retryTimer_.cancel();
        cancelJoinRequests();
        {
            std::lock_guard<std::mutex> lock(bufferWriteLock_);
            std::erase_if(bufferToWrite_, [](const auto &entry) { return entry->startup_; });
        }
        if(!connected_)
        {
            forceClose();
            return;
        }
        sendMessage(IrcMessage("QUIT", {"Bye!"}));
        closeTimer_.expires_after(std::chrono::seconds(
            Configure::instance().getAs("irc_client_close_timeout_sec", DefaultConfigureValue::IrcClientCloseTimeoutSec)
        ));
        closeTimer_.async_wait(std::bind(
            std::mem_fn(&IrcClient::handleCloseTimeout),
            shared_from_this(),
            StdAsioPlaceholders::error
        ));
    }

    void IrcClient::forceClose()
    {
        if(closed_)
            return;
        if(quitReady_) updateConnection(ConnectionInfo::Stopped);
        else if(const auto state = connectionInfo().state_; state == ConnectionInfo::Connecting || state == ConnectionInfo::Connected)
            publishConnectionFailure(false, "The IRC connection was interrupted. Retrying automatically.");
        cancelWhois(attempt_ ? attempt_->whoisScope_ : nullptr);
        finishControl("unavailable");
        closed_ = true;
        connected_ = false;
        responseTimer_.cancel();
        for(auto &[name, state] : channels_) if(state.rosterTimer_) state.rosterTimer_->cancel();
        if(awaitingResponse_)
        {
            if(!awaitingResponse_->rejected_ && !awaitingResponse_->echoConfirmed_)
                awaitingResponse_->callback_(WriteOutcome::Unknown, awaitingResponse_->nickname_, "Send outcome unknown");
            awaitingResponse_.reset();
        }
        if(activeWrite_ && activeWrite_->callback_)
            activeWrite_->callback_(WriteOutcome::Unknown, activeWrite_->nickname_, "Send outcome unknown");
        if(activeWrite_ && activeWrite_->notice_) completeNotice(*activeWrite_, NoticeOutcome::Unconfirmed);
        activeWrite_.reset();
        {
            std::lock_guard<std::mutex> lock(bufferWriteLock_);
            for(auto &write : bufferToWrite_)
            {
                if(write->notice_) completeNotice(*write, NoticeOutcome::Rejected, "unavailable");
                if(write->callback_) write->callback_(WriteOutcome::Failed, {}, "Connection closed before sending.");
            }
            bufferToWrite_.clear();
        }
        cancelJoinRequests();
        closeTimer_.cancel();
        departingChannels_.clear();
        if(attempt_)
        {
            attempt_->registrationDeadline_.cancel();
            attempt_->resolver_.cancel();
            attempt_->socket_->abort();
            attempt_.reset();
        }
        onDisconnect(shared_from_this());
        pool_.closed(shared_from_this());
    }

    bool IrcClient::isMyPrefix(const std::string &prefix) const
    {
        return sameChannel(nickname_, getNicknameFromPrefix(prefix));
    }

    bool IrcClient::isChannel(const std::string &str) const
    {
        if(str.empty())
            return false;
        return std::find(channelTypes_.begin(), channelTypes_.end(), str[0]) != channelTypes_.end();
    }

    IrcClient::Participant IrcClient::parseParticipant(const std::string &nicknameWithPrefix) const
    {
        Participant participant;
        if(nicknameWithPrefix.empty())
        {
            return participant;
        }

        size_t offset = 0;
        for(; offset < nicknameWithPrefix.size(); ++ offset)
        {
            auto it = nicknamePrefixMap_.find(nicknameWithPrefix[offset]);
            if(it == nicknamePrefixMap_.end()) break;
            participant.roleModes_.set(static_cast<unsigned char>(it->second));
        }
        bool lower = false;
        for(char prefix : nicknamePrefixOrder_)
        {
            const auto mode = static_cast<unsigned char>(nicknamePrefixMap_.find(prefix)->second);
            const bool present = participant.roleModes_.test(mode);
            if(present || !lower || (attempt_ && attempt_->multiPrefixEnabled_)) participant.knownRoles_.set(mode);
            lower |= present;
        }
        participant.nickname_ = nicknameWithPrefix.substr(offset);
        return participant;
    }

    void IrcClient::handleRead(const std::shared_ptr<Attempt> &attempt, const std::error_code &ec, size_t bytesTransferred)
    {
        if(attempt_ != attempt || closed_) return;
        if(ec)
        {
            if(!quitReady_)
            {
                Log::instance().warn("IrcClient[{}]: IRC connection read failed.", connectionId_);
            }
            forceClose();
            return;
        }

        if(activeWrite_ && activeWrite_->callback_)
        {
            // At most one socket buffer waits for completion; stop reading until it can be processed in order.
            attempt->deferredRead_ = bytesTransferred;
            return;
        }

        if(!attempt->parser_.parse(std::string(attempt->buffer_.begin(), attempt->buffer_.begin() + bytesTransferred),
            [this, &attempt](const IrcMessage &message)
            {
                if(attempt_ == attempt && !closed_) procMessage(message);
            }))
        {
            Log::instance().warn("IrcClient[{}]: invalid message received", static_cast<void *>(this));
            forceClose();
            return;
        }

        if(connected_)
        {
            read();
        }
    }

    void IrcClient::handleWrite(const std::shared_ptr<Attempt> &attempt, const std::error_code &ec, size_t bytesTransferred)
    {
        if(attempt_ != attempt || closed_) return;
        inWrite_ = false;

        auto message = std::move(activeWrite_);
        const bool complete = !ec && message && bytesTransferred == message->line_.size();
        if(message && message->notice_)
            completeNotice(*message, complete ? NoticeOutcome::Written : NoticeOutcome::Unconfirmed);
        if(message && message->callback_)
        {
            message->callback_(complete ? WriteOutcome::Written : WriteOutcome::Unknown,
                message->nickname_, complete ? "Awaiting IRC feedback." : "Send outcome unknown");
            if(complete)
            {
                awaitingResponse_ = message;
                responseTimer_.expires_after(std::chrono::seconds(3));
                responseTimer_.async_wait([self = shared_from_this(), attempt, message](const std::error_code &error)
                {
                    if(!error && self->attempt_ == attempt && self->awaitingResponse_ == message)
                        self->finishResponseWindow(true);
                });
                // Protocol traffic can pass the blocked submission queue, including this response barrier.
                sendMessage(IrcMessage("PING", {message->barrier_}));
            }
        }

        if(ec || (message && bytesTransferred != message->line_.size()))
        {
            attempt->writeFailed_ = true;
            if(!quitReady_)
            {
                if(ec) Log::instance().warn("IrcClient[{}]: IRC connection write failed.", connectionId_);
                else Log::instance().warn("IrcClient[{}]: incomplete write: {} of {} bytes", static_cast<void *>(this),
                    bytesTransferred, message ? message->line_.size() : 0);
            }
            if(attempt->deferredRead_)
            {
                const auto count = *attempt->deferredRead_;
                attempt->deferredRead_.reset();
                handleRead(attempt, {}, count);
            }
            forceClose();
            return;
        }

        if(message && message->startup_ && !quitReady_)
        {
            ++attempt->startupWritten_;
            writeStartupOrJoin();
        }
        if(attempt->deferredRead_)
        {
            const auto count = *attempt->deferredRead_;
            attempt->deferredRead_.reset();
            handleRead(attempt, {}, count);
        }
        write();
    }

    void IrcClient::handleCloseTimeout(const std::error_code &ec)
    {
        if(!ec)
        {
            // TODO: error message (close timeout)
            forceClose();
        }
    }

    void IrcClient::finishResponseWindow(bool timeout, bool attributed)
    {
        auto message = std::move(awaitingResponse_);
        if(!message) return;
        responseTimer_.cancel();
        if(!message->echoConfirmed_ && ((message->peer_ && timeout) || (message->noticeFeedbackAmbiguous_ && !attributed)))
            message->uncertain_ = true;
        if(message->peer_ && !message->labeled_ && !message->echoConfirmed_ &&
            (timeout || message->uncertain_) && attempt_->retiredPeers_.size() < 32 &&
            !peerFeedback(message->target_, true))
            attempt_->retiredPeers_.push_back(message->peerFeedback_);
        if(timeout && !message->peer_ && !std::ranges::any_of(ambiguousFeedbackChannels_, [this, &message](const auto &channel)
            { return sameChannel(channel, message->target_); }))
            ambiguousFeedbackChannels_.push_back(message->target_);
        if(!message->rejected_)
            message->callback_(message->uncertain_ ? WriteOutcome::Unknown : WriteOutcome::Sent,
                message->nickname_, message->uncertain_ ? "Send outcome unknown" : "");
        write();
    }

    bool IrcClient::handleSubmissionFeedback(const IrcMessage &message, const std::string &label, bool ambiguousDeparture)
    {
        const bool numericError = (message.command_.size() == 3 && message.command_[0] >= '4' && message.command_[0] <= '5') ||
            message.command_ == "716";
        if(!numericError && message.command_ != "FAIL") return false;
        auto current = awaitingResponse_;
        bool correlated = false;
        if(!label.empty())
        {
            if(!current || current->barrier_ != label) return false;
            correlated = true;
        }
        if(!current) return false;
        const auto destination = feedbackTarget(message);
        const bool target = !destination.empty() && sameChannel(destination, current->target_);
        if(current->peer_ && message.command_ == "401" &&
            (message.params_.size() < 3 || !sameChannel(message.params_[0], nickname_))) return false;
        if(message.command_ == "FAIL" && (message.params_.empty() || message.params_[0] != "PRIVMSG")) return false;
        if(!target && !correlated) return false;
        if(label.empty() && message.command_ == "401" && current->peer_ &&
            (current->labeled_ || peerFeedback(destination, true) || inviteFeedback(destination) ||
                attempt_->whois_.mayOwn401(destination, [this](auto a, auto b) { return sameChannel(a, b); })))
        {
            if(!current->echoConfirmed_)
            {
                current->uncertain_ = true;
                current->callback_(WriteOutcome::Unknown, current->nickname_, "Send outcome unknown; nickname feedback is ambiguous.");
            }
            return false;
        }
        // A channel-only refusal may answer an interactive control rather than
        // this chat. Preserve the chat outcome until its own evidence arrives.
        if(label.empty() && (message.command_ == "403" || message.command_ == "442" || message.command_ == "482") &&
            ((attempt_->control_ && attempt_->controlDispatched_ && !attempt_->control_->channel_.empty() &&
                sameChannel(attempt_->control_->channel_, destination)) ||
                std::ranges::any_of(attempt_->retiredControls_, [&](const auto &old) { return sameChannel(old.channel_, destination); })))
        {
            // 482 is a control/permission reply, not a PRIVMSG rejection.
            // 403/442 can answer either command; a PONG cannot resolve that loss.
            if(message.command_ != "482" && !current->echoConfirmed_)
            {
                current->uncertain_ = true;
                current->callback_(WriteOutcome::Unknown, current->nickname_, "Send outcome unknown; channel control feedback is ambiguous.");
            }
            return false;
        }
        // Only explicit send rejections inside an uninterrupted plain-IRC window can be attributed.
        const bool explicitRejection = message.command_ == "404" || message.command_ == "442" ||
            message.command_ == "401" || message.command_ == "407" || message.command_ == "411" ||
            message.command_ == "412" || message.command_ == "413" || message.command_ == "414" ||
            message.command_ == "415" || message.command_ == "716" || message.command_ == "FAIL";
        const bool plainAttributionSafe = !ambiguousDeparture && !std::ranges::any_of(ambiguousFeedbackChannels_, [this, &current](const auto &channel)
            { return sameChannel(channel, current->target_); });
        if(correlated || (label.empty() && plainAttributionSafe && target && explicitRejection))
        {
            current->rejected_ = true;
            current->callback_(WriteOutcome::Failed, current->nickname_, "IRC rejected the message: " +
                (message.params_.empty() ? message.command_ : message.params_.back()));
            return true;
        }
        if(!current->echoConfirmed_)
        {
            current->uncertain_ = true;
            current->callback_(WriteOutcome::Unknown, current->nickname_, "Send outcome unknown; IRC reported channel feedback.");
        }
        return false;
    }

    void IrcClient::readyForChannels()
    {
        attempt_->expectedAccount_.clear();
        attempt_->registrationDeadline_.cancel();
        if(!attempt_->startupCommands_.lines().empty())
            updateConnection(ConnectionInfo::Connecting, "Sending startup commands.");
        writeStartupOrJoin();
    }

    void IrcClient::writeStartupOrJoin()
    {
        const auto &lines = attempt_->startupCommands_.lines();
        if(attempt_->startupWritten_ < lines.size())
        {
            const auto &line = lines[attempt_->startupWritten_];
            if(line.message.params_.size() == 2 &&
                boost::iequals(line.message.command_, "PRIVMSG"))
            {
                // Servers can echo a multi-target message as one message per recipient.
                std::vector<std::string> targets;
                boost::split(targets, line.message.params_[0], boost::is_any_of(","));
                if(targets.size() > 1) targets.push_back(line.message.params_[0]);
                for(auto &target : targets)
                    attempt_->startupEchoes_.emplace_back(line.message.command_,
                        std::vector<std::string>{std::move(target), line.message.params_[1]});
            }
            queueLine(line.wire, {}, true);
            return;
        }
        updateConnection(ConnectionInfo::Connected);
        onConnect(shared_from_this());
    }

    bool IrcClient::reflectsStartupCommand(const IrcMessage &message) const
    {
        if(!attempt_ || attempt_->startupCommands_.lines().empty() || message.params_.empty()) return false;
        const bool privateReply = (message.command_ == "NOTICE" || message.command_ == "PRIVMSG") &&
            sameChannel(message.params_.front(), nickname_);
        const bool serverReply = message.command_.size() == 3 && message.command_.front() >= '0' && message.command_.front() <= '9';
        if(!privateReply && !serverReply && !isMyPrefix(message.prefix_) && message.command_ != "FAIL" &&
            message.command_ != "WARN" && message.command_ != "NOTE" && message.command_ != "PONG" &&
            message.command_ != "NOTICE") return false;
        for(const auto &line : attempt_->startupCommands_.lines())
        {
            const bool chat = boost::iequals(line.message.command_, "PRIVMSG") || boost::iequals(line.message.command_, "NOTICE");
            // Credential-bearing chat deliberately designates its recipients as
            // services for this attempt. Their acknowledgements need not repeat a
            // secret; another user's words do not establish service provenance.
            if(privateReply && !isMyPrefix(message.prefix_) && message.prefix_ != attempt_->welcomeServer_ &&
                !sameChannel(getNicknameFromPrefix(message.prefix_), "NickServ"))
            {
                if(!chat || line.message.params_.size() != 2) continue;
                const auto &payload = line.message.params_[1];
                const auto first = payload.find_first_not_of(' ');
                if(first == payload.npos) continue;
                const auto separator = payload.find(' ', first);
                const auto verb = payload.substr(first, separator - first);
                if(separator == payload.npos || !(boost::iequals(verb, "IDENTIFY") || boost::iequals(verb, "AUTH") ||
                    boost::iequals(verb, "LOGIN") || boost::iequals(verb, "PASS") || boost::iequals(verb, "AUTHENTICATE"))) continue;
                const auto last = payload.find_last_not_of(' ');
                if(last <= separator) continue;
                const auto start = payload.find_last_of(' ', last);
                const auto credential = payload.substr(start + 1, last - start);
                if(boost::iequals(verb, "AUTHENTICATE") && (credential == "+" || credential == "*")) continue;
                std::vector<std::string> targets;
                boost::split(targets, line.message.params_[0], boost::is_any_of(","));
                if(std::ranges::any_of(targets, [&](const auto &target)
                    { return sameChannel(target, getNicknameFromPrefix(message.prefix_)); })) return true;
                continue;
            }
            if(boost::iequals(message.command_, line.message.command_) && message.params_ == line.message.params_) return true;
            for(const auto &field : message.params_)
            {
                if(field.find(line.wire) != field.npos) return true;
                if(sameChannel(field, nickname_)) continue;
                for(const auto &param : line.message.params_)
                {
                    if(chat && &param == &line.message.params_.front()) continue;
                    if(!param.empty() && field.find(param) != field.npos) return true;
                }
            }
        }
        return false;
    }

    bool IrcClient::reflectsCredential(const IrcMessage &message, bool privateFieldsOnly) const
    {
        if(!attempt_ || (attempt_->nickServ_.password.empty() && attempt_->serverPassword_.empty())) return false;
        const auto containsSecret = [&](const std::string &value) {
            return (!attempt_->nickServ_.password.empty() && value.find(attempt_->nickServ_.password) != std::string::npos) ||
                (!attempt_->serverPassword_.empty() && value.find(attempt_->serverPassword_) != std::string::npos);
        };
        if(privateFieldsOnly && privateChat(message))
        {
            // Private wire logs omit userhost, tags and recipients. The archive
            // stores sender/body, plus the peer recipient for an own echo.
            return containsSecret(getNicknameFromPrefix(message.prefix_)) ||
                (message.params_.size() > 1 && containsSecret(message.params_[1])) ||
                (isMyPrefix(message.prefix_) && !message.params_.empty() && containsSecret(message.params_[0]));
        }
        return containsSecret(message.prefix_) || std::ranges::any_of(message.params_, containsSecret) ||
            std::ranges::any_of(message.tags_, [&](const auto &tag) { return containsSecret(tag.first) || containsSecret(tag.second); });
    }

    bool IrcClient::handleNickServReply(const IrcMessage &message)
    {
        if(attempt_->nickServ_.password.empty()) return false;
        const auto &args = message.params_;
        const auto &expected = attempt_->expectedAccount_;
        const bool waiting = !expected.empty() && !quitReady_;
        const bool ours = !args.empty() && sameChannel(args.front(), nickname_);
        const bool service = sameChannel(getNicknameFromPrefix(message.prefix_), "NickServ");
        if(message.command_ == "900" && ours && message.prefix_ == attempt_->welcomeServer_)
        {
            if(waiting && args.size() >= 3 && sameChannel(getNicknameFromPrefix(args[1]), nickname_) &&
                sameChannel(args[2], expected)) readyForChannels();
            return true;
        }
        if(message.command_ == "401" && ours && args.size() >= 2 && sameChannel(args[1], "NickServ") &&
            message.prefix_ == attempt_->welcomeServer_)
        {
            if(waiting) failConnection(true, "NickServ is unavailable. Check the server settings and retry.");
            return true;
        }
        if((message.command_ == "NOTICE" || message.command_ == "PRIVMSG") &&
            ((ours && service) || (!args.empty() && sameChannel(args.front(), "NickServ"))))
        {
            if(waiting && ours && service && message.command_ == "NOTICE" && args.size() == 2)
            {
                auto text = args.back();
                std::erase(text, '\x02'); // Atheme highlights the account in its English replies.
                auto namesAccount = [&](std::string_view prefix) {
                    return text.starts_with(prefix) && text.ends_with('.') && text.size() > prefix.size() + 1 &&
                        sameChannel(std::string_view(text).substr(prefix.size(), text.size() - prefix.size() - 1), expected);
                };
                if(namesAccount("You are now identified for ") || namesAccount("You are now logged in as "))
                    readyForChannels();
                else if(namesAccount("Invalid password for ") || text == "Password incorrect." ||
                    text == "Password authentication is disabled for this account.")
                    failConnection(true, "NickServ refused identification. Check the account and password and retry.");
            }
            return true; // Private service traffic, including late replies and echoed IDENTIFY, stays off the log and archive.
        }
        // Services can also reflect a submitted line to a different target or via a server numeric.
        const bool serviceFeedback = ((service || ours) && message.command_ == "PRIVMSG") || message.command_ == "NOTICE" ||
            (waiting && message.command_ != "005" && message.command_.size() == 3 &&
                message.command_.front() >= '0' && message.command_.front() <= '9');
        return serviceFeedback && reflectsCredential(message, true);
    }

    void IrcClient::procMessage(const IrcMessage &message)
    {
        if(closed_) return;
        std::string label;
        if(attempt_->labelsEnabled_)
        {
            if(auto tag = message.tags_.find("label"); tag != message.tags_.end()) label = tag->second;
            else if(auto batch = message.tags_.find("batch"); batch != message.tags_.end())
                if(auto found = attempt_->responseBatches_.find(batch->second); found != attempt_->responseBatches_.end()) label = found->second;
        }
        if(message.command_ == "BATCH" && !message.params_.empty())
        {
            const auto &id = message.params_[0];
            if(id.starts_with('+') && !label.empty() && attempt_->responseBatches_.size() < 32)
                attempt_->responseBatches_[id.substr(1)] = label;
            else if(id.starts_with('-'))
            {
                if(auto found = attempt_->responseBatches_.find(id.substr(1)); found != attempt_->responseBatches_.end())
                {
                    if(awaitingResponse_ && awaitingResponse_->barrier_ == found->second) finishResponseWindow(false, true);
                    if(attempt_->control_ && attempt_->controlLabel_ == found->second && attempt_->controlOwnEvent_)
                        finishControl(!validControlReplyScope(attempt_->control_) ? "stale" :
                            Whois::Clock::now() >= attempt_->control_->accepted_ + std::chrono::seconds(8) ? "unconfirmed" : "confirmed");
                    attempt_->responseBatches_.erase(found);
                }
            }
            return;
        }
        if(noticeFeedback(message, label)) return;
        if(boost::iequals(message.command_, "NOTICE"))
        {
            auto notice = message;
            notice.command_ = "NOTICE";
            if(!handleNickServReply(notice)) receiveNotice(notice);
            return;
        }
        if(attempt_->whoisScope_ && !validWhoisScope(attempt_->whoisScope_)) cancelWhois(attempt_->whoisScope_);
        auto privateReply = attempt_->whois_.receive(message, label, nickname_, Whois::Clock::now(),
            [this](auto a, auto b) { return sameChannel(a, b); },
            label.empty() && message.command_ == "401" && message.params_.size() >= 3 &&
                sameChannel(message.params_[0], nickname_) &&
                (inviteFeedback(message.params_[1]) || peerFeedback(message.params_[1])));
        if(privateReply.result_) completeWhois(std::move(*privateReply.result_));
        // 301 is also a WHOIS detail. Expose it only as evidence for the current peer send,
        // after WHOIS has retained any pending, startup or drain claim. It never changes the outcome.
        if(message.command_ == "301" && message.params_.size() == 3 && awaitingResponse_ && awaitingResponse_->peer_ &&
            sameChannel(message.params_[0], nickname_) && sameChannel(message.params_[1], awaitingResponse_->target_) &&
            (label.empty() || label == awaitingResponse_->barrier_) &&
            !attempt_->whois_.ownsDetail(message.params_[1], label, [this](auto a, auto b) { return sameChannel(a, b); }))
            onServerMessage(ServerMessageArgs{shared_from_this(), message.command_, message.params_[2],
                message.params_, {}, false, {}, 0, message.params_[1]});
        if(privateReply.private_) return;
        const bool peerRefusal = label.empty() && message.command_ == "401" && message.params_.size() >= 3 &&
            sameChannel(message.params_[0], nickname_) &&
            (peerFeedback(message.params_[1]) || inviteFeedback(message.params_[1]));
        const auto safeFeedback = privateReply.redact_ || peerRefusal ?
            IrcMessage(message.command_, {message.params_[0], message.params_[1], "IRC feedback details omitted."}) : message;
        if(handleNickServReply(message)) return;
        if(message.command_ == "PRIVMSG" && reflectsCredential(message, true)) return;
        if(controlReply(message, label)) return;
        // Use the same negotiated own/attempt/conversation/submission identity as
        // archive reconciliation. The archive still verifies the reservation;
        // matching startup text cannot pre-empt a runtime label before that check.
        const auto personalEcho = classifyPersonalMessage(message, label);
        const bool runtimeEcho = personalEcho && personalEcho->ownIdentity_ &&
            personalEcho->echoConversationId_ > 0 && !personalEcho->echoSubmission_.empty();
        if(!runtimeEcho && message.command_ == "PRIVMSG" && message.params_.size() == 2 && isMyPrefix(message.prefix_))
        {
            const auto echo = std::ranges::find_if(attempt_->startupEchoes_, [&](const auto &sent) {
                return sent.params_.size() == 2 && boost::iequals(sent.command_, message.command_) &&
                    sameChannel(sent.params_[0], message.params_[0]) && sent.params_[1] == message.params_[1];
            });
            if(echo != attempt_->startupEchoes_.end())
            {
                attempt_->startupEchoes_.erase(echo);
                return;
            }
        }
        // TODO: assertions (error and close) or fail-safe process

        //print(decodeUtf8(nickname_ + "<<< " + encodeMessage(message)) + L"\r\n");
        const bool reflected = !runtimeEcho && reflectsStartupCommand(message);
        if(!reflected) Log::instance().info("{}<<< {}", nickname_, messageForLog(safeFeedback));
        if(reflected && message.command_ == "PRIVMSG" &&
            (sameChannel(message.params_.front(), nickname_) || (isMyPrefix(message.prefix_) && privateChat(message)))) return;
        const auto display = messageForDisplay(safeFeedback);

        if(message.command_ == "ERROR")
        {
            failConnection(false, "The IRC server closed the connection. Retrying automatically.");
            return;
        }
        if(!attempt_->registered_ && (message.command_ == "464" ||
            (message.command_ == "FAIL" && !message.params_.empty() && message.params_.front() == "PASS")))
        {
            failConnection(true, "The server refused the IRC server password. Check the password and retry.");
            return;
        }
        if(!attempt_->registered_ && (message.command_ == "431" || message.command_ == "463" ||
            message.command_ == "465" ||
            (message.command_ == "461" && message.params_.size() >= 2 &&
                (message.params_[1] == "NICK" || message.params_[1] == "USER")) ||
            (message.command_ == "FAIL" && !message.params_.empty() &&
                (message.params_[0] == "REGISTER" || message.params_[0] == "NICK" || message.params_[0] == "USER"))))
        {
            failConnection(true, "The server refused IRC registration. Check the connection settings and server access requirements.");
            return;
        }

        const auto destination = feedbackTarget(message);
        const bool pendingDeparture = std::ranges::any_of(departingChannels_, [this, &destination](const auto &entry)
            { return sameChannel(entry, destination); });
        const bool absenceNumeric = message.command_ == "442" || message.command_ == "403";
        // JOIN and PART have no response label. On a protected target a label may
        // settle its own operation, but cannot also answer a membership request.
        const bool labeledNoticeTarget = absenceNumeric && !label.empty() && message.params_.size() >= 2 &&
            std::ranges::any_of(attempt_->noticeDestinations_, [&](const auto &entry)
                { return entry.matches(message.params_[1], caseMapping()); });
        const bool absenceFailure = message.command_ == "FAIL" && message.params_.size() >= 4 &&
            message.params_[0] == "PART" && (message.params_[1] == "NOT_ON_CHANNEL" || message.params_[1] == "NO_SUCH_CHANNEL");
        // An unlabelled not-on-channel numeric may answer PART or the preceding PRIVMSG.
        // Preserve the existing uncertainty rule instead of inventing a send rejection.
        const bool attributed = handleSubmissionFeedback(display, label, pendingDeparture && absenceNumeric && label.empty());
        if(pendingDeparture && ((absenceNumeric && !labeledNoticeTarget) || absenceFailure)) leaveChannel(destination);
        if((message.command_.size() == 3 && message.command_[0] >= '4' && message.command_[0] <= '5') ||
            message.command_ == "716" || message.command_ == "FAIL")
        {
            std::string rejected;
            int64_t rejectedChannel = 0;
            const auto prefix = compactHex(attempt_->echoScope_);
            if(attempt_->labelsEnabled_ && label.starts_with(prefix) && label.size() == 60 &&
                (message.command_ != "FAIL" || (!message.params_.empty() && message.params_[0] == "PRIVMSG")))
            {
                const auto parsed = std::from_chars(label.data() + 22, label.data() + 38, rejectedChannel, 16);
                if(parsed.ec == std::errc{} && parsed.ptr == label.data() + 38 && rejectedChannel > 0)
                    rejected = expandHex(label.substr(38));
            }
            onServerMessage(ServerMessageArgs{shared_from_this(), message.command_,
                display.params_.empty() ? "" : display.params_.back(), display.params_, display.tags_.empty() ? std::string{} : label, attributed, rejected, rejectedChannel,
                feedbackTarget(display)});
        }

        if(message.command_ == "CAP" && message.params_.size() >= 3)
        {
            if(message.params_[1] == "LS")
            {
                attempt_->capabilities_ += " " + message.params_.back();
                if(attempt_->capabilities_.size() > 16384)
                {
                    attempt_->capabilities_.clear();
                    sendMessage(IrcMessage("CAP", {"END"}));
                    return;
                }
                if(message.params_.size() > 3 && message.params_[2] == "*") return;
                std::vector<std::string> caps;
                boost::split(caps, attempt_->capabilities_, boost::is_any_of(" "));
                auto has = [&caps](const char *cap) { return std::ranges::find(caps, cap) != caps.end(); };
                attempt_->multiPrefixOffered_ = has("multi-prefix");
                if(has("labeled-response") && has("batch"))
                {
                    attempt_->capabilityRequest_ = Attempt::CapabilityRequest::Labels;
                    sendMessage(IrcMessage("CAP", {"REQ", "batch labeled-response"}));
                }
                else if(attempt_->multiPrefixOffered_)
                {
                    attempt_->capabilityRequest_ = Attempt::CapabilityRequest::MultiPrefix;
                    sendMessage(IrcMessage("CAP", {"REQ", "multi-prefix"}));
                }
                else sendMessage(IrcMessage("CAP", {"END"}));
            }
            else if(message.params_[1] == "ACK" || message.params_[1] == "NAK")
            {
                std::vector<std::string> caps;
                boost::split(caps, message.params_.back(), boost::is_any_of(" "));
                auto has = [&caps](const char *cap) { return std::ranges::find(caps, cap) != caps.end(); };
                if(attempt_->capabilityRequest_ == Attempt::CapabilityRequest::Labels && has("batch") && has("labeled-response"))
                {
                    attempt_->labelsEnabled_ = message.params_[1] == "ACK";
                    if(attempt_->multiPrefixOffered_)
                    {
                        attempt_->capabilityRequest_ = Attempt::CapabilityRequest::MultiPrefix;
                        sendMessage(IrcMessage("CAP", {"REQ", "multi-prefix"}));
                    }
                    else
                    {
                        attempt_->capabilityRequest_ = Attempt::CapabilityRequest::None;
                        sendMessage(IrcMessage("CAP", {"END"}));
                    }
                }
                else if(attempt_->capabilityRequest_ == Attempt::CapabilityRequest::MultiPrefix && has("multi-prefix"))
                {
                    attempt_->multiPrefixEnabled_ = message.params_[1] == "ACK";
                    attempt_->capabilityRequest_ = Attempt::CapabilityRequest::None;
                    sendMessage(IrcMessage("CAP", {"END"}));
                }
            }
            return;
        }
        if(message.command_ == "PONG")
        {
            if(awaitingResponse_ && !message.params_.empty() && message.params_.back() == awaitingResponse_->barrier_)
                finishResponseWindow(false);
            return;
        }
        if(!label.empty() && awaitingResponse_ && awaitingResponse_->barrier_ == label &&
            (message.command_ == "ACK" || message.command_ == "PRIVMSG" || attributed))
            finishResponseWindow(false, true);

        // Dictionary order; letters first.

        if(message.command_ == "CHGHOST" && attempt_->registered_ && isMyPrefix(message.prefix_) &&
            !noticeUserhost(message.prefix_).empty() && message.params_.size() == 2)
        {
            observeNoticeIdentity(message.prefix_);
            observeNoticeIdentity(nickname_ + "!" + message.params_[0] + "@" + message.params_[1]);
        }
        if(message.command_ == "JOIN")
        {
            if(message.params_.empty()) return;
            const std::string &channel = message.params_[0];
            if(isMyPrefix(message.prefix_))
            {
                observeNoticeIdentity(message.prefix_);
                auto request = findJoinRequest(channel);
                if(request)
                {
                    ++ request->retryGeneration_;
                    request->timer_.cancel();
                    request->retryPending_ = false;
                    request->requested_ = false;
                    request->permanentlyRefused_ = false;
                }
                if(findChannel(channel) == channels_.end())
                {
                    auto joined = channels_.emplace(channel, Channel()).first;
                    joined->second.topicMembership_ = ++nextTopicMembership_;
                    onJoinChannel(JoinChannelArgs{shared_from_this(), channel, {},
                        attempt_->echoScope_, joined->second.topicMembership_});
                    beginRoster(joined->first, joined->second);
                }
            }
            else
            {
                auto it = findChannel(channel);
                if(it != channels_.end())
                {
                    std::string nickname = getNicknameFromPrefix(message.prefix_);
                    changeParticipant(it->first, it->second, nickname, Participant(nickname));
                    onJoinChannel(JoinChannelArgs{shared_from_this(), channel, nickname});
                }
            }
        }
        else if(message.command_ == "KICK")
        {
            if(message.params_.size() < 2) return;
            if(sameChannel(nickname_, message.params_[1])) leaveChannel(message.params_[0]);
            else
            {
                auto channel = findChannel(message.params_[0]);
                if(channel != channels_.end()) changeParticipant(channel->first, channel->second, message.params_[1], std::nullopt);
            }
        }
        else if(message.command_ == "MODE")
        {
            if(message.params_.size() < 2) return;
            auto channel = findChannel(message.params_[0]);
            if(channel == channels_.end()) return;

            size_t nextParam = 2;
            bool rolesChanged = false;
            std::optional<bool> adding;
            for(char mode : message.params_[1])
            {
                if(mode == '+' || mode == '-')
                {
                    adding = mode == '+';
                    continue;
                }
                if(!adding.has_value()) continue;

                bool prefix = nicknamePrefixMap_.get<1>().find(mode) != nicknamePrefixMap_.get<1>().end();
                auto inGroup = [this, mode](size_t index)
                {
                    return channelModes_[index].find(mode) != std::string::npos;
                };
                bool needsParameter = prefix || inGroup(0) || inGroup(1) || (*adding && inGroup(2));
                // The usual channel modes also work before CHANMODES is advertised.
                if(!serverOptions_.contains("CHANMODES"))
                    needsParameter = needsParameter || std::string_view("beIk").find(mode) != std::string_view::npos ||
                        (*adding && mode == 'l');
                if(!needsParameter) continue;
                // An incomplete mode update cannot be interpreted without shifting later arguments.
                if(nextParam == message.params_.size()) break;
                const auto &parameter = message.params_[nextParam ++];
                if(prefix) rolesChanged |= changeParticipantRole(channel->first, channel->second, parameter, mode, *adding);
            }
            if(rolesChanged && channel->second.rosterState_ == "ready") publishRoster(channel->first, channel->second);
        }
        else if(message.command_ == "NICK")
        {
            if(message.params_.empty()) return;
            const auto previous = getNicknameFromPrefix(message.prefix_);
            if(isMyPrefix(message.prefix_))
            {
                observeNoticeIdentity(message.prefix_);
                // Late numeric replies may address the newly confirmed local nick.
                for(auto &old : attempt_->retiredControls_)
                    if(sameChannel(old.recipient_, previous)) old.recipient_ = message.params_[0];
                if(attempt_->control_ && attempt_->control_->command_ == "AWAY" && sameChannel(attempt_->controlRecipient_, previous))
                    attempt_->controlRecipient_ = message.params_[0];
                nickname_ = message.params_[0];
                refreshPeerAvailability();
            }
            for(auto &channel : channels_)
            {
                if(channel.second.namesPending_ && channel.second.rosterState_ == "loading")
                {
                    auto &state = channel.second;
                    if(trackRosterNickname(channel.first, state, nicknameKey(previous), true))
                        trackRosterNickname(channel.first, state, nicknameKey(message.params_[0]), true);
                    continue;
                }
                const auto participant = channel.second.participants_.find(nicknameKey(previous));
                auto renamed = participant == channel.second.participants_.end() ? Participant(message.params_[0]) : participant->second;
                renamed.nickname_ = message.params_[0]; renamed.token_.clear();
                if(participant == channel.second.participants_.end()) continue;
                changeParticipant(channel.first, channel.second, previous, std::nullopt, false, false);
                changeParticipant(channel.first, channel.second, renamed.nickname_, renamed, false, false);
                publishRoster(channel.first, channel.second);
            }
        }
        else if(message.command_ == "PART")
        {
            if(message.params_.empty()) return;
            const std::string &channel = message.params_[0];
            if(isMyPrefix(message.prefix_)) leaveChannel(channel);
            else
            {
                auto it = findChannel(channel);
                if(it != channels_.end())
                    changeParticipant(it->first, it->second, getNicknameFromPrefix(message.prefix_), std::nullopt);
            }
        }
        else if(message.command_ == "PING")
        {
            sendMessage(IrcMessage("PONG", message.params_));
        }
        else if(message.command_ == "PRIVMSG")
        {
            if(message.params_.size() < 2) return;
            if(auto personal = classifyPersonalMessage(message, label))
            {
                onPersonalMessage(*personal);
                return;
            }
            if(privateChat(message)) return; // Rejected direct traffic cannot enter channel/conversation lookup.
            { // Keep the existing channel dispatch and verified label metadata intact.
                const bool own = isMyPrefix(message.prefix_);
                std::string echoSubmission;
                int64_t echoChannel = 0;
                if(own && attempt_->labelsEnabled_ && label.size() == 60 && label.starts_with(compactHex(attempt_->echoScope_)))
                {
                    const auto parsed = std::from_chars(label.data() + 22, label.data() + 38, echoChannel, 16);
                    if(parsed.ec == std::errc{} && parsed.ptr == label.data() + 38 && echoChannel > 0)
                        echoSubmission = expandHex(label.substr(38));
                }
                onChannelMessage(ChannelMessageArgs{shared_from_this(),
                    message.params_[0], getNicknameFromPrefix(message.prefix_), message.params_[1], attempt_->echoScope_, own,
                    !own && mentionsNickname(message.params_[1]), !label.empty(), echoSubmission, echoChannel});
            }
        }
        else if(message.command_ == "QUIT")
        {
            const auto nick = getNicknameFromPrefix(message.prefix_);
            // Like NICK, QUIT is connection-wide and does not itself prove that
            // an unseen nickname belongs to every channel being assembled.
            for(auto &[name, state] : channels_) changeParticipant(name, state, nick, std::nullopt, false, true, false);
        }
        else if(message.command_ == "TOPIC")
        {
            if(message.params_.size() < 2) return;
            receiveTopic(message.params_[0], message.params_[1], getNicknameFromPrefix(message.prefix_));
        }
        else if(message.command_ == "001") // RPL_WELCOME
        {
            if(message.params_.empty() || message.params_.front().empty() || attempt_->registered_ || quitReady_) return;
            nickname_ = message.params_[0];
            attempt_->welcomeServer_ = message.prefix_;
            attempt_->registered_ = true;
            connectBeginning_ = false;
            if(attempt_->nickServ_.password.empty()) readyForChannels();
            else
            {
                attempt_->expectedAccount_ = attempt_->nickServ_.account.empty() ? nickname_ : attempt_->nickServ_.account;
                updateConnection(ConnectionInfo::Connecting, "Waiting for NickServ identification.");
                attempt_->registrationDeadline_.expires_after(registrationTimeout_);
                attempt_->registrationDeadline_.async_wait([self = shared_from_this(), attempt = attempt_](const std::error_code &ec) {
                    if(!ec && self->attempt_ == attempt && !self->quitReady_ && !attempt->expectedAccount_.empty())
                        self->failConnection(true, "NickServ identification timed out. Check the account and password and retry.");
                });
                sendMessage(IrcMessage("PRIVMSG", {"NickServ", attempt_->nickServ_.identifyText()}));
            }
            onServerMessage(ServerMessageArgs{shared_from_this(), message.command_, message.params_[0]});
        }
        else if(message.command_ == "005") // RPL_ISUPPORT
        {
            if(message.params_.size() < 2) return;
            const auto previousOption = serverOptions_.find("CASEMAPPING");
            const auto previousMapping = previousOption == serverOptions_.end() ? std::string("rfc1459") : previousOption->second;
            bool prefixesChanged = false;
            std::string name, value;
            for(auto it = ++ message.params_.begin(), end = -- message.params_.end(); it != end; ++ it)
            {
                size_t equalPos = it->find("=");
                name = it->substr(0, equalPos);
                if(name.starts_with('-'))
                {
                    serverOptions_.erase(name.substr(1));
                    if(name == "-PREFIX") prefixesChanged |= setNicknamePrefixes("(qaohv)~&@%+");
                    continue;
                }
                if(equalPos != std::string::npos)
                {
                    value = it->substr(equalPos + 1);
                }
                else
                {
                    value.clear();
                }
                // Keep the effective prefixes for this connection when an advertisement is unusable.
                // The empty set is valid when explicitly supplied with CHANTYPES=.
                if(name == "CHANTYPES" && (equalPos == std::string::npos || !validChannelTypes(value))) continue;
                serverOptions_.insert_or_assign(name, value);

                if(name == "CHANTYPES")
                {
                    channelTypes_ = std::move(value);
                    std::sort(channelTypes_.begin(), channelTypes_.end());
                }
                else if(name == "CHANMODES")
                {
                    std::vector<std::string> supportedModes;
                    boost::algorithm::split(supportedModes, value, boost::algorithm::is_any_of(","));
                    if(supportedModes.size() == 4)
                    {
                        for(size_t i = 0; i < 4; ++ i)
                        {
                            channelModes_[i] = std::move(supportedModes[i]);
                            std::sort(channelModes_[i].begin(), channelModes_[i].end());
                        }
                    }
                }
                else if(name == "PREFIX")
                {
                    prefixesChanged |= setNicknamePrefixes(value);
                }
            }
            const auto currentOption = serverOptions_.find("CASEMAPPING");
            if(previousMapping != (currentOption == serverOptions_.end() ? "rfc1459" : currentOption->second)) remapRosters();
            else if(prefixesChanged)
                for(auto &[channel, state] : channels_)
                    if(state.rosterState_ == "ready") publishRoster(channel, state);
            refreshPeerAvailability();
        }
        else if(message.command_ == "331") // RPL_NOTOPIC
        {
            if(message.params_.size() < 2) return;
            receiveTopic(message.params_[1], "");
        }
        else if(message.command_ == "332") // RPL_TOPIC
        {
            if(message.params_.size() < 3) return;
            receiveTopic(message.params_[1], message.params_[2]);
        }
        else if(message.command_ == "333") // RPL_TOPICSETTER (tentative)
        {
            if(message.params_.size() < 4) return;
            auto it = findChannel(message.params_[1]);
            if(it != channels_.end() && it->second.topicReceived_ && !it->second.topic_.empty())
            {
                it->second.topicSetter_ = message.params_.at(2);
                it->second.topicSetTime_ = std::chrono::system_clock::from_time_t(
                    parseInteger<time_t>(message.params_.at(3)));
            }
        }
        else if(message.command_ == "353") // RPL_NAMREPLY
        {
            if(message.params_.size() != 4 || !sameChannel(message.params_[0], nickname_) ||
                message.params_[1].size() != 1 || std::string_view("=*@").find(message.params_[1][0]) == std::string_view::npos) return;
            auto it = findChannel(message.params_[2]);
            if(std::ranges::count_if(channels_, [this, &message](const auto &entry) { return sameChannel(entry.first, message.params_[2]); }) != 1) return;
            if(it == channels_.end() || !it->second.namesPending_ || it->second.rosterState_ != "loading") return;
            if(std::chrono::steady_clock::now() >= it->second.rosterExpires_)
            { unavailableRoster(it->first, it->second); return; }
            it->second.accessivity_ = message.params_[1][0];
            std::vector<std::string> nicknames;
            boost::split(nicknames, message.params_[3], boost::is_any_of(" "));
            for(const auto &name : nicknames)
            {
                auto participant = parseParticipant(name);
                const auto nick = participant.nickname_;
                changeParticipant(it->first, it->second, nick, std::move(participant), true);
            }
        }

        else if(message.command_ == "366") // RPL_ENDOFNAMES
        {
            if(message.params_.size() < 2) return;
            if(!sameChannel(message.params_[0], nickname_)) return;
            const auto &channel = message.params_[1];
            if(std::ranges::count_if(channels_, [this, &channel](const auto &entry) { return sameChannel(entry.first, channel); }) != 1) return;
            auto joined = findChannel(channel);
            const bool retired = std::ranges::any_of(retiredNames_, [this, &channel](const auto &name) { return sameChannel(name, channel); });
            if(joined != channels_.end() && joined->second.namesPending_ && !retired)
            {
                auto &state = joined->second;
                if(state.rosterState_ == "loading" && std::chrono::steady_clock::now() >= state.rosterExpires_)
                    unavailableRoster(joined->first, state);
                state.namesPending_ = false;
                auto changes = std::move(state.rosterChanges_);
                // These indexes are freed before replay, whereas the moved
                // change vector is still live and keeps its existing charge.
                for(auto *index : {&state.rosterDepartures_, &state.rosterRenames_, &state.rosterIdentities_})
                {
                    for(const auto &key : *index) state.rosterBytes_ -= RosterDepartureBytes + key.size();
                    index->clear();
                }
                if(state.rosterState_ == "loading" && !state.resyncRoster_)
                    for(auto &change : changes)
                    {
                        if(change.nickname_.empty()) continue;
                        if(change.role_)
                            changeParticipantRole(joined->first, state, change.nickname_, change.role_, change.adding_);
                        else
                        {
                            // JOIN confirms presence; it does not erase roles learned by NAMES.
                            if(change.participant_)
                            {
                                const auto known = state.participants_.find(nicknameKey(change.nickname_));
                                if(known != state.participants_.end())
                                    change.participant_->roleModes_ |= known->second.roleModes_;
                            }
                            changeParticipant(joined->first, state, change.nickname_, std::move(change.participant_));
                        }
                    }
                if(state.rosterTimer_) state.rosterTimer_->cancel();
                if(state.resyncRoster_ && !state.ambiguousRosterScope_)
                {
                    state.resyncRoster_ = false;
                    beginRoster(joined->first, state, true);
                }
                else if(state.rosterState_ == "loading")
                {
                    state.rosterState_ = "ready";
                    // Recount after releasing the initial-assembly override records.
                    state.rosterBytes_ = 0;
                    for(const auto &[key, member] : state.participants_) state.rosterBytes_ += RosterParticipantBytes + key.size() + member.nickname_.size();
                    publishRoster(joined->first, state);
                }
            }
            // Some servers omit 331 on JOIN. Ask once so an absent topic can be confirmed.
            if(joined != channels_.end() && !joined->second.topicReceived_ && !joined->second.topicRequested_ &&
                std::ranges::none_of(departingChannels_, [this, &channel](const auto &entry) { return sameChannel(entry, channel); }))
            {
                joined->second.topicRequested_ = true;
                sendMessage(IrcMessage("TOPIC", {joined->first}));
            }
        }
        else if(message.command_ == "432") // ERR_ERRONEOUSNICKNAME
        {
            if(connectBeginning_)
            {
                tryNextNickname();
            }
        }
        else if(message.command_ == "433") // ERR_NICKNAMEINUSE
        {
            if(connectBeginning_)
            {
                tryNextNickname();
            }
        }
        else if(message.command_ == "436") // ERR_NICKCOLLISION
        {
            if(connectBeginning_)
            {
                tryNextNickname();
            }
        }
        else if(message.command_ == "437") // ERR_UNAVAILRESOURCE
        {
            if(connectBeginning_)
            {
                tryNextNickname();
            }
            else if(message.params_.size() >= 2) refuseJoin(message.params_[1], true, "Channel is temporarily unavailable.");
        }
        else if(message.command_ == "471") // ERR_CHANNELISFULL: membership may become available.
        {
            if(message.params_.size() >= 2) refuseJoin(message.params_[1], true, "Channel is full.");
        }
        else if(message.command_ == "FAIL" && message.params_.size() >= 4 && message.params_[0] == "JOIN")
        {
            const auto &code = message.params_[1];
            const bool transient = code == "CHANNEL_FULL" || code == "TEMPORARILY_UNAVAILABLE" || code == "UNAVAILABLE_RESOURCE";
            const auto reason = code == "INVITE_ONLY" ? "An invitation is required." :
                code == "BAD_KEY" || code == "INVALID_KEY" ? "The channel key is missing or incorrect." :
                code == "BANNED" ? "You are banned from this channel." :
                transient ? "Channel is temporarily unavailable." : "The server refused this channel.";
            refuseJoin(message.params_[2], transient, reason);
        }
        else if((message.command_ == "403" && !labeledNoticeTarget) || message.command_ == "405" ||
            message.command_ == "473" || message.command_ == "474" || message.command_ == "475" ||
            message.command_ == "476" || message.command_ == "477" || message.command_ == "479" ||
            message.command_ == "489")
        {
            // Missing permission, key or valid channel needs operator/configuration changes.
            if(message.params_.size() >= 2)
            {
                const auto reason = message.command_ == "473" ? "An invitation is required." :
                    message.command_ == "474" ? "You are banned from this channel." :
                    message.command_ == "475" ? "The channel key is missing or incorrect." :
                    message.command_ == "405" ? "The server channel limit was reached." :
                    message.command_ == "477" ? "The channel requires registration or authentication." :
                    message.command_ == "489" ? "A secure connection is required." : "The server refused this channel.";
                refuseJoin(message.params_[1], false, reason);
            }
        }
    }

    IrcClientPool::IrcClientPool()
        : signals_(ioc_)
        , nextConnectionId_(1)
    {
        signals_.add(SIGINT);
        signals_.add(SIGTERM);
#ifdef SIGQUIT
        signals_.add(SIGQUIT);
#endif
#ifdef SIGBREAK
        signals_.add(SIGBREAK);
#endif

        signals_.async_wait([this](const std::error_code &ec, int /*signo*/)
        {
            if(!ec)
                closeAll();
        });
    }

    std::weak_ptr<IrcClient> IrcClientPool::connect(const std::string &host, uint16_t port, std::string encoding,
        std::vector<std::string> nicknames, bool ssl, const IrcClient::ConnectionOptions &options,
        std::function<void (IrcClient &)> constructCb)
    {
        std::shared_ptr<IrcClient> client(new IrcClient(*this, nextConnectionId_ ++));
        if(constructCb)
        {
            constructCb(*client);
        }

        {
            std::lock_guard<std::mutex> lock(clientsLock_);
            clients_.emplace(client->connectionId_, client);
        }
        client->connect(host, port, std::move(encoding), std::move(nicknames), ssl, options);
        return client;
    }

    void IrcClientPool::closeAll()
    {
        signals_.cancel();
        decltype(clients_) clients;
        {
            std::lock_guard<std::mutex> lock(clientsLock_);
            stopping_ = true;
            clients.swap(clients_);
        }
        for(auto &p: clients)
        {
            p.second->close();
        }
    }

    void IrcClientPool::dispatch(std::function<void()> operation)
    {
        asio::post(ioc_, std::move(operation));
    }

    void IrcClientPool::disconnect(const std::shared_ptr<IrcClient> &client)
    {
        // A logical client also owns retries while no transport attempt exists.
        client->quitReady_ = true;
        ++client->retryGeneration_;
        client->updateConnection(IrcClient::ConnectionInfo::Stopped);
        client->retryTimer_.cancel();
        client->forceClose();
        std::lock_guard<std::mutex> lock(clientsLock_);
        clients_.erase(client->connectionId_);
    }

    void IrcClientPool::closed(const std::shared_ptr<IrcClient> &client)
    {
        std::lock_guard<std::mutex> lock(clientsLock_);
        auto it = clients_.find(client->connectionId_);
        if(it != clients_.end())
        {
            if(stopping_ || client->quitReady_)
            {
                clients_.erase(it);
                return;
            }
            if(client->needsAttention_) return;
            // Retain one logical client; only its inactive attempt is replaced after the delay.
            client->retryTimer_.expires_after(std::chrono::seconds(3));
            const auto generation = ++client->retryGeneration_;
            client->retryTimer_.async_wait([this, client, generation](const std::error_code &ec)
            {
                if(ec || stopping_ || client->quitReady_ || generation != client->retryGeneration_) return;
                client->startAttempt();
            });
        }
    }
}
