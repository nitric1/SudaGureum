#pragma once

#include "Archive.h"
#include "User.h"
#include "Singleton.h"

namespace SudaGureum
{
    class ArchiveDB : public Singleton<ArchiveDB>
    {
    private:
        ArchiveDB();

    public:
        static void checkExistingSchema();
        std::optional<ConversationRecord> conversation(const std::string &userId, std::optional<std::string> serverName,
            int64_t conversationId, std::optional<ConversationKind> expectedKind = std::nullopt);
        std::vector<ConversationRecord> conversations(const std::string &userId);
        std::pair<ConversationRecord, bool> ensurePeer(const std::string &userId, const std::string &serverName,
            const PeerAddress &address);
        std::optional<ConversationRecord> peerConversation(const std::string &userId, const std::string &serverName,
            const PeerAddress &address);
        std::pair<ConversationRecord, int64_t> insertPeerMessage(const std::string &userId, const std::string &serverName,
            const PeerAddress &address, const LogLine &line);
        UserServerInfoSet initializeServers(const std::string &userId, const UserServerInfo &seed);
        void renameServer(const std::string &userId, const std::string &serverName, const std::string &displayName);
        void setServerConnection(const std::string &userId, const std::string &serverName, bool desired);
        void addServer(const std::string &userId, const UserServerInfo &profile);
        void editServer(const std::string &userId, const UserServerInfo &profile);
        ChannelCatalog loadChannels(const std::string &userId, const std::string &serverName);
        ChannelRecord selectChannel(const std::string &userId, const std::string &serverName, const std::string &channel,
            const std::string &key);
        ChannelRecord deselectChannel(const std::string &userId, const std::string &serverName, int64_t channelId,
            const std::deque<CollectionTransition> &pending);
        std::map<std::string, std::string> channelKeys(const std::string &userId, const std::string &serverName);
        UnreadSnapshot unreadCounts(const std::string &userId);
        MentionSnapshot unreadMentions(const std::string &userId, size_t count,
            std::optional<int64_t> beforeId = std::nullopt);
        AccountUnreadSnapshot unreadState(const std::string &userId, size_t count, std::optional<int64_t> beforeId);
        MentionChanges mentionChanges(const std::string &userId, size_t count, std::optional<int64_t> afterId);
        std::optional<UnreadSnapshot> acknowledgeRead(const std::string &userId, const std::string &serverName,
            int64_t channelId, int64_t displayedId, bool &advanced);
        std::vector<LogLine> fetchLogs(const std::string &userId, const std::string &serverName, int64_t conversationId,
            std::chrono::system_clock::time_point begin, std::chrono::system_clock::time_point end);
        std::vector<LogLine> fetchLogs(const std::string &userId, const std::string &serverName, int64_t conversationId,
            std::chrono::system_clock::time_point end, size_t count, bool includeEnd, bool messagesOnly = false);
        std::vector<LogLine> fetchMessages(const std::string &userId, const std::string &serverName, int64_t conversationId,
            size_t count, std::optional<int64_t> beforeId = std::nullopt, std::optional<int64_t> afterId = std::nullopt,
            HistoryView view = HistoryView::Messages);
        std::optional<std::vector<LogLine>> fetchMessageContext(const std::string &userId, const std::string &serverName,
            int64_t conversationId, int64_t messageId, size_t beforeCount, size_t afterCount, HistoryView view = HistoryView::Messages);
        SubmissionChanges submissionChanges(const std::string &userId, const std::string &serverName,
            int64_t conversationId, int64_t after, size_t count);
        std::optional<int64_t> insertLog(const std::string &userId, const std::string &serverName, int64_t conversationId,
            const LogLine &logLine);
        void updateCollection(const std::string &userId, const std::string &serverName, int64_t conversationId,
            const CollectionTransition &transition);
        CollectionInfo collectionInfo(const std::string &userId, const std::string &serverName, int64_t conversationId,
            std::optional<int64_t> afterGapId = std::nullopt, bool recent = false);
        SubmissionReservation reserveSubmission(const std::string &userId, const std::string &serverName,
            int64_t conversationId, const std::string &id, const std::string &text);
        void recoverSubmissions(const std::string &userId);
        std::vector<Submission> recentSubmissions(const std::string &userId, const std::string &serverName, int64_t conversationId);
        std::optional<Submission> submission(const std::string &userId, const std::string &serverName,
            int64_t conversationId, const std::string &id);
        std::optional<int64_t> finishSubmission(const std::string &userId, const std::string &serverName, int64_t conversationId,
            const std::string &id, Submission::State state, const std::string &nickname, const std::string &error);
        void prepareSubmissionEcho(const std::string &userId, const std::string &serverName, int64_t conversationId,
            const std::string &id, const std::string &attempt, int64_t order, const std::string &nickname);
        EchoMatch reconcileEcho(const std::string &userId, const std::string &serverName, int64_t conversationId,
            const std::string &attempt, const std::string &text, const SubmissionEchoLabel &label = {});
        void discardSubmissionEchoes(const std::string &userId, const std::string &serverName);

    private:
        static ConversationRecord readConversationRecord(SQLite::Statement &query);
        std::optional<ConversationRecord> resolveConversationInTransaction(const std::string &userId,
            const std::optional<std::string> &serverName, int64_t conversationId, std::optional<ConversationKind> expectedKind = std::nullopt);
        ConversationRecord requireConversationInTransaction(const std::string &userId,
            const std::string &serverName, int64_t conversationId, std::optional<ConversationKind> expectedKind = std::nullopt);
        std::pair<ConversationRecord, bool> ensurePeerInTransaction(const std::string &userId, const std::string &serverName,
            const PeerAddress &address); // Caller holds lock_ and a write transaction.
        std::vector<ConversationRecord> readConversationCatalog(const std::string &userId); // Caller holds lock_ and read/write transaction.
        std::vector<LogLine> fetchLogs(SQLite::Statement &query);
        std::vector<LogLine> fetchMessagesInTransaction(int64_t conversationId, size_t count, std::optional<int64_t> beforeId,
            std::optional<int64_t> afterId, HistoryView view, std::optional<int64_t> messageId = std::nullopt); // Caller holds lock_ and a read/write transaction.
        std::vector<ConversationUnread> readUnreadCounts(const std::string &userId, const std::optional<std::string> &serverName,
            std::optional<int64_t> conversationId = std::nullopt); // Caller holds lock_ and a read/write transaction.
        MentionSnapshot readUnreadMentions(const std::string &userId, size_t count,
            std::optional<int64_t> beforeId); // Caller holds lock_ and a read/write transaction.
        void updateCollectionInTransaction(int64_t conversationId, const CollectionTransition &transition); // Caller holds lock_ and a transaction.
        std::optional<int64_t> insertLogInTransaction(int64_t conversationId, const LogLine &logLine); // Caller holds lock_ and a transaction.
        std::optional<int64_t> finishSubmissionInTransaction(int64_t conversationId, const std::string &id, Submission::State state, const std::string &nickname,
            const std::string &error, bool echo = false); // Caller holds lock_ and a transaction.
        std::optional<Submission> readSubmission(int64_t conversationId, const std::string &id); // Caller holds lock_ and a read/write transaction.

    private:
        std::mutex lock_;
        SQLite::Database db_;
        uint64_t unreadRevision_ = 0; // Advances only after committed unread-state mutations, under lock_.

        friend class Singleton<ArchiveDB>;
    };

    class UserDB : public Singleton<UserDB>
    {
    private:
        static const std::string DBName;

    private:
        UserDB();

    public:
        static void checkExistingSchema();
        std::vector<UserEntry> fetchUserEntries();
        std::string fetchPasswordHash(const std::string &userId);
        bool hasAccount();
        bool initializeAccount(const std::string &userId, const std::string &passwordHash);

    private:
        std::mutex lock_;
        SQLite::Database db_;

        friend class Singleton<UserDB>;
    };
}
