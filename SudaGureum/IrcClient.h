#pragma once

#include "Comparator.h"
#include "Event.h"
#include "IrcParser.h"
#include "MtIoService.h"
#include "Utility.h"
#include "Whois.h"

namespace SudaGureum
{
    class IrcClientPool;
    class SocketBase;

    // Connects to IRC server, and fires IRC events.
    class IrcClient : public std::enable_shared_from_this<IrcClient>
    {
    public:
        struct NickServSettings
        {
            std::string account, password;
            std::string identifyText() const;
            void validate() const;
        };
        struct ConnectionOptions
        {
            std::optional<std::string> caFile_;
            std::chrono::seconds registrationTimeout_{30};
            std::string serverPassword_;
            NickServSettings nickServ_;
            StartupCommands startupCommands_;
        };

        struct ConnectionInfo
        {
            enum State { Stopped, Connecting, Connected, WaitingToRetry, NeedsAttention };
            State state_ = Stopped;
            std::string diagnostic_;
            std::string retryToken_{};
            std::string attempt_{}; // Ready attempt identity for dispatch guards; never an authorization token.
            std::optional<std::string> channelTypes_{};
        };
        ConnectionInfo connectionInfo() const;
        struct PeerAvailability
        {
            bool ready_ = false;
            std::string attempt_, caseMapping_, nickname_, channelTypes_;
            uint64_t mappingGeneration_ = 0, generation_ = 0;
            bool operator==(const PeerAvailability &) const = default;
        };
        PeerAvailability peerAvailability() const;
        bool currentPeerScope(const PeerAvailability &scope, const std::string &target) const; // IRC worker.
        void retryConnection(const std::string &token); // Called on the IRC worker.

        struct Participant
        {
            std::bitset<256> roleModes_, knownRoles_; // Values and authoritative knowledge, keyed by mode byte.
            char prefix_ = 0; // Highest known role, projected when publishing a snapshot.
            std::string nickname_, token_;
            bool away_;

            Participant()
                : away_(false)
            {
            }

            explicit Participant(std::string nickname)
                : nickname_(std::move(nickname))
                , away_(false)
            {
            }
        };

        using ChannelParticipantSet = std::map<std::string, Participant>;

        struct Roster
        {
            std::string state_ = "unavailable", caseMapping_ = "rfc1459", roleModes_;
            uint64_t membership_ = 0, revision_ = 0, mappingGeneration_ = 0, availabilityGeneration_ = 0;
            std::vector<Participant> members_;
        };
        struct ChannelRosterArgs
        {
            std::weak_ptr<IrcClient> ircClient_;
            std::string channel_, attempt_;
            std::shared_ptr<const Roster> roster_;
        };

        struct Channel
        {
            enum Accessivity : char
            {
                Public = '=',
                Private = '*',
                Secret = '@'
            };
            char accessivity_;
            std::string topic_;
            bool topicReceived_ = false;
            bool topicRequested_ = false;
            uint64_t topicMembership_ = 0;
            std::string topicSetter_;
            std::chrono::system_clock::time_point topicSetTime_;
            ChannelParticipantSet participants_;
            struct RosterChange
            {
                std::string nickname_;
                std::optional<Participant> participant_;
                char role_ = 0;
                bool adding_ = false;
            };
            std::vector<RosterChange> rosterChanges_;
            std::set<std::string> rosterDepartures_;
            std::set<std::string> rosterRenames_, rosterIdentities_;
            size_t rosterBytes_ = 0;
            bool namesPending_ = false, resyncRoster_ = false, ambiguousRosterScope_ = false;
            std::string rosterState_ = "loading";
            std::shared_ptr<asio::steady_timer> rosterTimer_;
            uint64_t rosterAssembly_ = 0;
            std::chrono::steady_clock::time_point rosterExpires_;
            std::string key_;
            size_t limit_;

            Channel()
                : accessivity_(0)
                , limit_(0)
            {
            }
        };

        typedef std::map<std::string, Channel> ChannelMap;

        typedef std::pair<char, char> CcPair;
        typedef boost::multi_index_container<
            CcPair,
            boost::multi_index::indexed_by<
                boost::multi_index::ordered_unique<
                    boost::multi_index::member<CcPair, char, &CcPair::first>
                >,
                boost::multi_index::ordered_unique<
                    boost::multi_index::member<CcPair, char, &CcPair::second>
                >
            >
        > NicknamePrefixMap;

    public:
        struct ServerMessageArgs
        {
            std::weak_ptr<IrcClient> ircClient_;
            std::string command_;
            std::string text_;
            std::vector<std::string> params_{};
            std::string label_{};
            bool attributed_ = false;
            std::string rejectedSubmission_{};
            int64_t rejectedChannelId_ = 0;
            std::string target_{};
        };

        struct JoinChannelArgs
        {
            std::weak_ptr<IrcClient> ircClient_;
            std::string channel_;
            std::string nickname_; // empty if self
            std::string attempt_{};
            uint64_t membership_ = 0;
        };

        struct ChannelTopicArgs
        {
            std::weak_ptr<IrcClient> ircClient_;
            std::string channel_;
            std::string topic_;
            std::string attempt_;
            uint64_t membership_ = 0;
        };

        struct PartChannelArgs
        {
            std::weak_ptr<IrcClient> ircClient_;
            std::string channel_;
            std::string nickname_; // empty if self
        };

        struct JoinRefusalArgs
        {
            std::weak_ptr<IrcClient> ircClient_;
            std::string channel_;
            bool transient_;
            std::string reason_;
        };

        struct ChannelMessageArgs
        {
            std::weak_ptr<IrcClient> ircClient_;
            std::string channel_;
            std::string nickname_;
            std::string message_;
            std::string attempt_;
            bool ownIdentity_ = false;
            bool mention_ = false;
            bool labeled_ = false;
            std::string echoSubmission_;
            int64_t echoChannelId_ = 0;
        };

        struct NoticeArgs
        {
            std::weak_ptr<IrcClient> ircClient_;
            std::string sender_, text_;
            std::optional<std::string> channel_;
            std::string caseMapping_;
        };

        struct PersonalMessageArgs
        {
            std::weak_ptr<IrcClient> ircClient_;
            std::string nickname_;
            std::string message_;
            // Peer address is sender for incoming chat and recipient for an own echo.
            std::string peer_, attempt_, caseMapping_;
            bool ownIdentity_ = false;
            std::string label_; // Resolved negotiated label/BATCH identity on own echoes only.
            bool labeled_ = false;
            std::string echoSubmission_{};
            int64_t echoConversationId_ = 0;
        };

    private:
        static std::string getNicknameFromPrefix(std::string prefix);

    private:
        static const NicknamePrefixMap DefaultNicknamePrefixMap;

    private:
        IrcClient(const IrcClient &) = delete;
        IrcClient &operator =(const IrcClient &) = delete;

    private:
        struct Attempt;
        struct PendingWrite;
        struct JoinRequest;
        IrcClient(IrcClientPool &pool, size_t connectionId);

    public:
        size_t connectionId() const;
        bool sameChannel(std::string_view lhs, std::string_view rhs) const;
        bool validJoinTarget(const std::string &channel, const std::string &key = {}, bool restoring = false) const;
        bool validPeerTarget(const std::string &nickname) const; // Call on the IRC worker.
        bool currentPeerReceipt(const PersonalMessageArgs &args) const; // Call on the IRC worker.
        void dispatch(std::function<void(IrcClient &)> operation);
        void configureNextConnection(std::string host, uint16_t port, std::vector<std::string> nicknames, bool ssl,
            ConnectionOptions options);

        // self
        void nickname(const std::string &nickname);
        void mode(const std::string &modifier);

        // channel-specific; please include #'s or &'s
        void join(const std::string &channel);
        void join(const std::string &channel, const std::string &key);
        bool part(const std::string &channel, const std::string &message);
        void mode(const std::string &channel, const std::string &modifier, const std::string &nickname);

        // not channel-specific
        void privmsg(const std::string &target, const std::string &message);
        enum class NoticeOutcome { Rejected, Written, Unconfirmed };
        struct NoticeWriteResult
        {
            NoticeOutcome outcome_;
            const char *error_ = nullptr;
            std::string sender_{}, target_{}, caseMapping_{};
            std::optional<int64_t> channel_{};
        };
        // Runs on the IRC worker. Authorization and saved channel resolution run again at dispatch.
        void submitNotice(std::string target, std::string text, std::string attempt, Whois::Clock::time_point deadline,
            std::function<bool()> authorized, std::function<std::optional<int64_t>(const std::string &)> resolveChannel,
            std::function<void(NoticeWriteResult)> completed);

        enum class WriteOutcome { Sent, Failed, Unknown, Written };
        using SubmissionCallback = std::function<void(WriteOutcome, const std::string &, const std::string &)>;
        using SubmissionStartCallback = std::function<bool(const std::string &, int64_t, const std::string &)>;
        void submitChannelMessage(std::string target, std::string message, SubmissionStartCallback started,
            SubmissionCallback callback, std::string submissionId = {}, int64_t channelId = 0);
        struct ControlScope
        {
            std::string attempt_, command_, argument_;
            std::string channel_, joinToken_, detail_, nickname_, memberToken_;
            uint64_t membership_ = 0, rosterMembership_ = 0, mappingGeneration_ = 0, availabilityGeneration_ = 0;
            std::function<bool()> authorized_;
            std::atomic<bool> terminal_{false};
            Whois::Clock::time_point accepted_;
            std::atomic<bool> current_{true};
            std::function<bool()> valid_;
        };
        static bool validControl(const std::string &command, const std::string &argument);
        // One outstanding control per connection, with no waiting control queue.
        void requestControl(std::shared_ptr<ControlScope> scope, std::function<void(std::string)> callback);

        struct WhoisScope
        {
            std::string channel_, attempt_, nickname_, memberToken_;
            // membership_ is the worker-local join ID; rosterMembership_ is public.
            uint64_t membership_ = 0, rosterMembership_ = 0, mappingGeneration_ = 0, availabilityGeneration_ = 0;
            std::weak_ptr<IrcClient> client_;
            Whois::Clock::time_point accepted_;
            std::atomic<bool> current_{true};
            // Rechecks session, socket selection and User's current member token.
            std::function<bool()> valid_;
        };
        // Called on the IRC worker. User supplies the authoritative scope predicate.
        void requestWhois(std::shared_ptr<WhoisScope> scope, std::function<void(Whois::Result)> callback);
        void cancelWhois(const std::shared_ptr<WhoisScope> &scope);
        bool currentMemberScope(const std::shared_ptr<WhoisScope> &scope); // IRC worker; no WHOIS request.

        void confirmSubmissionEcho(const std::string &attempt, const std::string &channel, const std::string &id);

    public:
        void submitPeerMessage(std::string target, std::string message, PeerAvailability scope,
            SubmissionStartCallback started, SubmissionCallback callback, std::string submissionId, int64_t conversationId);

        Event<void> onConnectionChanged;
        Event<std::weak_ptr<IrcClient>> onConnect;
        Event<std::weak_ptr<IrcClient>> onDisconnect;
        Event<const ServerMessageArgs &> onServerMessage;
        Event<const JoinChannelArgs &> onJoinChannel;
        Event<const PartChannelArgs &> onPartChannel;
        Event<const JoinRefusalArgs &> onJoinRefusal;
        Event<const ChannelTopicArgs &> onChannelTopic;
        Event<const ChannelRosterArgs &> onChannelRoster;
        Event<const ChannelMessageArgs &> onChannelMessage;
        Event<const NoticeArgs &> onNotice;
        Event<const PersonalMessageArgs &> onPersonalMessage;

    private:
        void connect(const std::string &host, uint16_t port, std::string encoding,
            std::vector<std::string> nicknames, bool ssl, const ConnectionOptions &options);
        void startAttempt();
        void handleResolve(const std::shared_ptr<Attempt> &attempt, const std::error_code &ec,
            asio::ip::tcp::resolver::results_type endpoints);
        void refreshPeerAvailability(); // IRC worker; publishes only a changed snapshot.
        void submitMessage(std::string target, std::string message, std::optional<PeerAvailability> peer,
            SubmissionStartCallback started, SubmissionCallback callback, std::string submissionId, int64_t conversationId);
        void updateConnection(ConnectionInfo::State state, std::string diagnostic = {}, std::string retryToken = {});
        void failConnection(bool attention, std::string diagnostic);
        void publishConnectionFailure(bool attention, std::string diagnostic);
        void tryNextNickname();
        ChannelMap::iterator findChannel(std::string_view channel);
        std::shared_ptr<JoinRequest> findJoinRequest(std::string_view channel) const;
        void sendJoin(const std::shared_ptr<JoinRequest> &request);
        void scheduleJoinRetry(const std::shared_ptr<JoinRequest> &request);
        void cancelJoinRequests();
        void leaveChannel(const std::string &channel);
        void receiveTopic(const std::string &channel, const std::string &topic, const std::string &setter = {});
        void refuseJoin(const std::string &channel, bool transient, std::string reason);
        void read();
        void sendMessage(const IrcMessage &message, std::shared_ptr<JoinRequest> joinRequest = {});
        void queueLine(std::string line, std::shared_ptr<JoinRequest> joinRequest, bool startup);
        std::string messageForLog(const IrcMessage &message) const;
        bool privateChat(const IrcMessage &message) const;
        std::optional<PersonalMessageArgs> classifyPersonalMessage(const IrcMessage &message, const std::string &label);
        bool handleNickServReply(const IrcMessage &message);
        bool reserveNoticeDispatch(const std::string &target, bool startup);
        void observeNoticeIdentity(const std::string &prefix);
        bool noticeFeedback(const IrcMessage &message, const std::string &label);
        bool validNoticeChannel(const std::string &target) const;
        bool protectedNotice(const IrcMessage &message, const std::string &otherParty) const;
        void receiveNotice(const IrcMessage &message);
        uint64_t noticeMembership(const std::string &target) const;
        const char *prepareNotice(PendingWrite &message);
        void completeNotice(PendingWrite &message, NoticeOutcome outcome, const char *error = nullptr);
        bool reflectsCredential(const IrcMessage &message, bool privateFieldsOnly = false) const;
        void readyForChannels();
        void writeStartupOrJoin();
        bool reflectsStartupCommand(const IrcMessage &message) const;
        IrcMessage messageForDisplay(const IrcMessage &message) const;
        void write();
        bool validWhoisScope(const std::shared_ptr<WhoisScope> &scope);
        void completeWhois(Whois::Result result);
        void finishResponseWindow(bool timeout, bool attributed = false);
        bool handleSubmissionFeedback(const IrcMessage &message, const std::string &label, bool ambiguousDeparture = false);
        void close();
        void forceClose();
        bool isMyPrefix(const std::string &prefix) const;
        bool mentionsNickname(std::string_view message) const;
        bool isChannel(const std::string &str) const;
        std::string caseMapping() const;
        std::string nicknameKey(std::string_view nickname) const;
        void publishRoster(const std::string &channel, Channel &state);
        void beginRoster(const std::string &channel, Channel &state, bool query = false);
        void unavailableRoster(const std::string &channel, Channel &state);
        void changeParticipant(const std::string &channel, Channel &state, const std::string &nickname,
            std::optional<Participant> participant, bool names = false, bool publish = true, bool scoped = true);
        bool trackRosterNickname(const std::string &channel, Channel &state, const std::string &key, bool renamed);
        bool changeParticipantRole(const std::string &channel, Channel &state,
            const std::string &nickname, char mode, bool adding);
        bool setNicknamePrefixes(const std::string &advertisement);
        void remapRosters();
        Participant parseParticipant(const std::string &nicknameWithPrefix) const;

    private:
        void handleRead(const std::shared_ptr<Attempt> &attempt, const std::error_code &ec, size_t bytesTransferred);
        void handleWrite(const std::shared_ptr<Attempt> &attempt, const std::error_code &ec, size_t bytesTransferred);
        void handleCloseTimeout(const std::error_code &ec);
        void procMessage(const IrcMessage &message);
        bool validControlScope(const std::shared_ptr<ControlScope> &scope);
        bool validControlReplyScope(const std::shared_ptr<ControlScope> &scope);
        bool inviteFeedback(std::string_view nickname) const;
        bool peerFeedback(std::string_view nickname, bool retiredOnly = false) const;
        void finishControl(const std::string &state);
        bool controlReply(const IrcMessage &message, const std::string &label);
        std::string controlTarget(const ControlScope &scope) const;
        bool ambiguousControl(const ControlScope &scope, const std::string &recipient, bool untagged = false) const;

    private:
        IrcClientPool &pool_;
        size_t connectionId_;
        asio::io_context &ioc_;
        std::shared_ptr<Attempt> attempt_;
        std::chrono::seconds registrationTimeout_{30};
        std::string host_;
        uint16_t port_ = 0;
        std::shared_ptr<asio::ssl::context> tlsContext_;
        std::string nextHost_;
        uint16_t nextPort_ = 0;
        std::vector<std::string> nextNicknames_;
        bool nextSsl_ = false;
        ConnectionOptions connectionOptions_;
        mutable std::mutex connectionInfoLock_;
        ConnectionInfo connectionInfo_;
        PeerAvailability peerAvailability_;
        bool needsAttention_ = false;
        uint64_t retryGeneration_ = 0;

        std::string encoding_;

        std::mutex bufferWriteLock_;
        std::deque<std::shared_ptr<PendingWrite>> bufferToWrite_;
        std::shared_ptr<PendingWrite> activeWrite_;
        std::shared_ptr<PendingWrite> awaitingResponse_;
        asio::steady_timer responseTimer_;
        std::vector<std::string> ambiguousFeedbackChannels_;
        std::mutex writeLock_;
        std::atomic<bool> inWrite_;

        CaseInsensitiveMap<std::string> serverOptions_;
        std::array<std::string, 4> channelModes_;
        std::string channelTypes_;
        NicknamePrefixMap nicknamePrefixMap_;
        std::string nicknamePrefixOrder_ = "~&@%+";

        bool connectBeginning_; // TODO: rename (not cool)
        std::vector<std::string> nicknameCandidates_;
        size_t currentNicknameIndex_;

        std::string nickname_;

        ChannelMap channels_;
        std::set<std::string> retiredNames_;
        uint64_t nextTopicMembership_ = 0, mappingGeneration_ = 0;
        std::vector<std::string> departingChannels_;
        std::vector<std::shared_ptr<JoinRequest>> joinRequests_;

        bool quitReady_;
        bool connected_;
        bool closed_;
        asio::basic_waitable_timer<std::chrono::steady_clock> closeTimer_;
        asio::steady_timer retryTimer_;

        friend class IrcClientPool;
        friend struct IrcClientTestAccess;
    };

    class IrcClientPool : public MtIoService
    {
    private:
        IrcClientPool(const IrcClientPool &) = delete;
        IrcClientPool &operator =(const IrcClientPool &) = delete;

    public:
        IrcClientPool();

    public:
        std::weak_ptr<IrcClient> connect(const std::string &host, uint16_t port, std::string encoding,
            std::vector<std::string> nicknames, bool ssl, const IrcClient::ConnectionOptions &options,
            std::function<void (IrcClient &)> constructCb);
        void dispatch(std::function<void()> operation);
        void disconnect(const std::shared_ptr<IrcClient> &client); // Called on the IRC worker.
        void closeAll();

    private:
        void closed(const std::shared_ptr<IrcClient> &client);

    private:
        asio::signal_set signals_;
        std::mutex clientsLock_;
        std::unordered_map<size_t, std::shared_ptr<IrcClient>> clients_;
        std::atomic<size_t> nextConnectionId_;
        bool stopping_ = false;

        friend class IrcClient;
    };
}
