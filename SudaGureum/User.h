#pragma once

#include "Archive.h"
#include "IrcClient.h"
#include "Singleton.h"

namespace SudaGureum
{
    struct UserServerInfo
    {
        std::string name_; // Immutable archive key, independent of the display name and endpoint.
        std::string displayName_;
        std::string host_;
        uint16_t port_ = 0;
        std::string encoding_;
        std::vector<std::string> nicknames_;
        bool ssl_ = false;
        IrcClient::ConnectionOptions connectionOptions_;
        std::string passwordRevision_, nickServRevision_;
        bool desiredConnection_ = true;
        bool originalProfile_ = false;
        std::vector<std::string> channels_;
    };

    typedef boost::multi_index_container<
        UserServerInfo,
        boost::multi_index::indexed_by<
            boost::multi_index::ordered_unique<
                boost::multi_index::member<UserServerInfo, std::string, &UserServerInfo::name_>,
                LessCaseInsensitive
            >
        >
    > UserServerInfoSet;

    class IrcClient;
    class IrcClientPool;

    struct UserEntry
    {
        std::string userId_;
        UserServerInfoSet servers_;
    };

    class User : public std::enable_shared_from_this<User>
    {
    public:
        struct Server : UserServerInfo
        {
            std::string editRevision_; // Opaque invalidation only; editor values remain in HTTPS settings.
            std::string label_; // Assigned when taking the account's server snapshot.
            std::weak_ptr<IrcClient> ircClient_;
            ChannelCatalog catalog_;
            IrcClient::ConnectionInfo connectionInfo_;
        };

        typedef boost::multi_index_container<
            Server,
            boost::multi_index::indexed_by<
                boost::multi_index::ordered_unique<
                    boost::multi_index::member<UserServerInfo, std::string, &Server::name_>,
                    LessCaseInsensitive
                >
            >
        > ServerSet;

    public:
        User(std::string userId, IrcClientPool &ircClientPool,
            const UserServerInfoSet &servers);
        User(const UserEntry &userEntry, IrcClientPool &ircClientPool);

    public:
        ServerSet servers() const;
        void renameServer(const std::string &serverName, std::string displayName);
        void setServerConnection(const std::string &serverName, bool desired);
        void retryServerConnection(const std::string &serverName, const std::string &token);
        void addServer(std::string displayName, std::string host, const std::string &port, bool tls, std::string nickname,
            std::string password, IrcClient::NickServSettings nickServ, StartupCommands startupCommands);
        struct ConnectionSettings
        {
            std::string host, port;
            bool tls;
            std::string nickname;
        };
        struct PasswordEdit
        {
            std::string value, originalRevision;
        };
        struct NickServEdit
        {
            std::string account, originalRevision;
            std::optional<std::string> password;
        };
        struct StartupCommandsEdit
        {
            StartupCommands commands;
            std::string originalRevision;
        };
        bool editServer(const std::string &serverName, ConnectionSettings settings, std::optional<ConnectionSettings> original,
            std::optional<PasswordEdit> password, std::optional<NickServEdit> nickServ, std::optional<StartupCommandsEdit> startup);
        struct MembershipInfo
        {
            enum State { Joining, Joined, Refused, Leaving, Archived, Stopped };
            State state_ = Joining;
            std::string reason_;
        };
        enum class JoinMode { ProtectedForm, Composer };
        struct ChannelJoinRequiresForm
        {
            int64_t channelId_;
            bool retry_;
        };
        ChannelRecord joinServerChannel(const std::string &serverName, const std::string &channel,
            const std::string &key = {}, JoinMode mode = JoinMode::ProtectedForm);
        ChannelRecord rejoinChannel(const std::string &serverName, int64_t channelId, const std::string &key = {});
        ChannelRecord partChannel(const std::string &serverName, int64_t channelId,
            const std::optional<std::string> &membershipRevision = std::nullopt);
        MembershipInfo membershipInfo(const std::string &serverName, const std::string &channel);
        struct TopicInfo
        {
            std::optional<std::string> text_;
            bool current_ = false;
            uint64_t revision_ = 0;
        };
        TopicInfo topicInfo(const std::string &serverName, const std::string &channel);
        using Roster = IrcClient::Roster;
        std::shared_ptr<const Roster> roster(const std::string &server, int64_t channelId);
        struct ControlTarget
        {
            std::shared_ptr<IrcClient> client_;
            std::shared_ptr<IrcClient::ControlScope> scope_;
        };
        std::optional<ControlTarget> channelControlTarget(const std::string &server, int64_t channelId,
            const std::string &joinToken, Whois::Clock::time_point accepted);
        bool currentChannelControl(const std::string &server, int64_t channelId, const IrcClient::ControlScope &scope);
        struct WhoisTarget
        {
            std::shared_ptr<IrcClient> client_;
            std::shared_ptr<IrcClient::WhoisScope> scope_;
        };
        std::optional<WhoisTarget> whoisTarget(const std::string &server, int64_t channelId,
            uint64_t publicMembership, const std::string &token, Whois::Clock::time_point accepted);
        bool currentWhois(const std::string &server, int64_t channelId, const IrcClient::WhoisScope &scope);
        uint64_t observeRoster(std::string server, int64_t channelId, std::function<void()> changed);
        void detachRoster(uint64_t observer);
        void publishRoster(const std::string &server, const std::string &channel = {});

        struct ConversationState
        {
            TopicInfo topic_;
            MembershipInfo membership_;
            bool sendAvailable_;
            std::string feedback_;
            uint64_t sendRevision_;
            std::string joinToken_{}, membershipRevision_{};
        };
        ConversationState conversationState(const std::string &serverName, int64_t conversationId);

    public:
        void connectToServers();
        std::optional<Server> serverInfo(IrcClient *ircClient) const;

    public:
        const std::string &userId() const;
        Archive &archive();
        std::optional<ConversationRecord> conversation(const std::string &serverName, int64_t conversationId,
            std::optional<ConversationKind> expectedKind = std::nullopt) const;
        std::optional<ConversationRecord> conversation(int64_t conversationId,
            std::optional<ConversationKind> expectedKind = std::nullopt) const;
        using NoticeCallback = std::function<void(IrcClient::NoticeOutcome, const char *, std::optional<int64_t>, std::optional<int64_t>)>;
        void sendNotice(const std::string &serverName, int64_t source, std::string target, std::string text,
            Whois::Clock::time_point deadline, std::function<bool()> authorized, NoticeCallback completed);

        using PeerEnsureCallback = std::function<void(std::optional<ConversationRecord>, const char *)>;
        void ensurePeer(const std::string &serverName, std::string nickname, IrcClient::PeerAvailability scope,
            std::function<bool()> authorized, PeerEnsureCallback completed, std::shared_ptr<IrcClient::WhoisScope> member = {});
        void publishChannelConversation(const std::string &serverName, const std::string &channel = {});
        CollectionInfo collectionInfo(const std::string &serverName, int64_t conversationId,
            std::optional<int64_t> afterGapId = std::nullopt, bool recent = false);
        SubmissionReservation submit(const Server &server, const ConversationRecord &channel,
            const std::string &id, const std::string &text, std::function<bool()> authorized = {});
        std::optional<Submission> submission(const std::string &serverName, int64_t conversationId, const std::string &id);
        std::vector<Submission> recentSubmissions(const std::string &serverName, int64_t conversationId);
        SubmissionChanges submissionChanges(const std::string &serverName, int64_t conversationId, int64_t after, size_t count);
        bool sendAvailable(const std::string &serverName, int64_t conversationId);
        std::string sendFeedback(const std::string &serverName, int64_t conversationId);
        std::pair<uint64_t, std::vector<std::string>> sendChanges(const std::string &serverName, int64_t conversationId, uint64_t after);

    private:
        ChannelRecord requestChannelJoin(const std::string &serverName, std::optional<int64_t> channelId,
            const std::string &channel, const std::string &key, JoinMode mode);
        std::optional<ChannelRecord> membershipRecord(const Server &server, const IrcClient &client, const std::string &target);
        void onIrcClientCreate(IrcClient &ircClient);
        IrcClient::PeerAvailability peerAvailability(const std::string &serverName) const;
        void recoverSubmissions();
        void flushUnknownSubmissions(); // Caller holds collectionStateLock_.
        void recordSendChange(const std::string &serverName, int64_t conversationId, const std::string &id); // Caller holds collectionStateLock_.
        void onIrcClientConnect(std::weak_ptr<IrcClient> ircClient);
        void onIrcClientDisconnect(std::weak_ptr<IrcClient> ircClient);
        void updateCollection(const Server &server, const std::string &channel, std::optional<bool> active);
        void flushCollection(const std::string &serverName, const std::string &channel); // Caller holds collectionStateLock_.
        void trackCollectionReceipt(const std::string &serverName, const std::string &channel, int64_t id,
            std::chrono::system_clock::time_point time); // Caller holds collectionStateLock_.
        void onIrcClientServerMessage(const IrcClient::ServerMessageArgs &args);
        void onIrcClientJoinChannel(const IrcClient::JoinChannelArgs &args);
        void onIrcClientPartChannel(const IrcClient::PartChannelArgs &args);
        void onIrcClientJoinRefusal(const IrcClient::JoinRefusalArgs &args);
        void onIrcClientChannelRoster(const IrcClient::ChannelRosterArgs &args);
        void onIrcClientChannelTopic(const IrcClient::ChannelTopicArgs &args);
        void markTopicStale(const std::string &serverName, const std::string &channel); // Caller holds collectionStateLock_.
        void onIrcClientChannelMessage(const IrcClient::ChannelMessageArgs &args);
        bool noticeContainsSavedKey(const std::string &serverName, std::string_view senderOrTarget, std::string_view text);
        void onIrcClientNotice(const IrcClient::NoticeArgs &args);
        void onIrcClientPersonalMessage(const IrcClient::PersonalMessageArgs &args);

    private:
        std::string userId_;
        IrcClientPool &ircClientPool_;
        ServerSet servers_;
        mutable std::mutex serversLock_;
        Archive archive_;
        std::mutex submissionRecoveryLock_;
        bool submissionsRecovered_ = false;
        std::set<std::pair<std::string, std::string>> collectingChannels_;
        std::mutex collectionStateLock_;
        std::map<std::pair<std::string, std::string>, bool> sendAvailability_;
        std::map<std::pair<std::string, std::string>, MembershipInfo> memberships_;
        struct TopicState : TopicInfo
        {
            std::string attempt_, joinToken_;
            uint64_t membership_ = 0, rosterMembership_ = 0;
        };
        std::map<std::pair<std::string, std::string>, TopicState> topics_;
        std::map<std::pair<std::string, int64_t>, std::shared_ptr<const Roster>> rosters_;
        std::map<std::pair<std::string, std::string>, int64_t> rosterChannelIds_;
        struct RosterObserver { std::string server_; int64_t channelId_; std::function<void()> changed_; };
        std::mutex rosterObserversLock_;
        std::map<uint64_t, RosterObserver> rosterObservers_;
        uint64_t nextRosterObserver_ = 0, nextRosterRevision_ = 0, nextRosterMembership_ = 0, nextRosterAvailability_ = 0;
        std::map<std::pair<std::string, std::string>, uint64_t> membershipGenerations_;
        std::map<std::pair<std::string, std::string>, std::string> membershipKeys_, membershipRevisions_;
        struct SendState
        {
            std::string feedback_;
            uint64_t revision_ = 0;
            std::deque<std::pair<uint64_t, std::string>> changes_;
        };
        SendState &channelSendState(const std::string &serverName, const std::string &channel); // Caller holds collectionStateLock_.
        std::map<std::pair<std::string, int64_t>, SendState> sendStates_;
        std::map<std::pair<std::string, std::string>, int64_t> channelConversationIds_;
        std::map<std::tuple<std::string, int64_t, std::string>, std::string> unpersistedUnknownSubmissions_;
        std::map<std::pair<std::string, std::string>, std::deque<CollectionTransition>> pendingCollection_;
        friend struct WebSocketConnectionTestAccess;
    };

    class UserContext
    {
    private:
        UserContext(const UserContext &) = delete;
        UserContext &operator =(const UserContext &) = delete;

    public:
        UserContext();

    public:
        bool authorize(std::string userId, const std::string &password);
        bool authorize(std::string sessionKey);

    public:
        bool authorized() const;
        const std::string &userId() const;
        const std::string &sessionKey() const;
        const std::string &csrfToken() const;
        const std::string &unreadScope() const;

    private:
        std::string userId_;
        std::string sessionKey_;
        std::string csrfToken_;
        std::string unreadScope_;
    };

    class Users : public Singleton<Users>
    {
    private:
        ~Users() {}

    public:
        void load(IrcClientPool &ircClientPool, const UserEntry &entry);
        std::shared_ptr<User> user(const std::string &userId) const;
        bool checkPassword(const std::string &userId, const std::string &password) const;

    private:
        std::map<std::string, std::shared_ptr<User>> userMap_;

        friend class Singleton<Users>;
    };
}
