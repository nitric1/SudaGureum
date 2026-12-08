#pragma once

#include "Singleton.h"

namespace SudaGureum
{
    enum class ConversationKind { Channel, Peer };
    enum class HistoryView { Messages, MessagesAndNotices };

    struct ConversationRecord
    {
        int64_t id_ = 0;
        std::string serverName_;
        ConversationKind kind_ = ConversationKind::Channel;
        std::string target_;
        int64_t readPosition_ = 0;
        std::optional<std::string> caseMapping_, foldedNickname_;
        std::optional<bool> desiredMembership_; // Present only for channel conversations.
    };

    struct PeerAddress
    {
        std::string target_, caseMapping_, foldedNickname_;
        static std::optional<PeerAddress> from(const std::string &target, std::string_view mapping);
    };

    struct ChannelRecord
    {
        int64_t id_;
        std::string channel_;
        bool desiredMembership_;
        int64_t readPosition_;
    };

    struct ChannelCatalog
    {
        std::string initialChannel_;
        std::vector<ChannelRecord> channels_;
    };

    struct ConversationUnread
    {
        int64_t conversationId_;
        int64_t readPosition_;
        int64_t count_;
    };

    struct UnreadSnapshot
    {
        uint64_t revision_;
        std::vector<ConversationUnread> conversations_;
    };

    struct Mention
    {
        int64_t id_;
        int64_t conversationId_;
        std::string serverName_;
        std::string channel_;
        std::string nickname_;
        std::string message_;
    };

    struct MentionSnapshot
    {
        uint64_t revision_ = 0;
        bool more_ = false;
        std::vector<Mention> mentions_;
    };

    struct AccountUnreadSnapshot
    {
        UnreadSnapshot unread_;
        MentionSnapshot mentions_;
        int64_t mentionThrough_ = 0;
        std::vector<ConversationRecord> catalog_{};
    };

    struct MentionChanges
    {
        int64_t through_ = 0;
        bool more_ = false;
        std::vector<Mention> mentions_;
    };

    struct Submission
    {
        static bool validId(const std::string &id);
        static bool validText(const std::string &channel, const std::string &text);
        static bool validAction(const std::string &channel, const std::string &body);
        void writeResult(rapidjson::Writer<rapidjson::StringBuffer> &json) const;
        enum State { Pending, Sent, Failed, Unknown, AwaitingFeedback };
        std::string id_;
        std::string text_;
        State state_ = Pending;
        std::string nickname_{};
        std::optional<int64_t> archiveId_{};
        std::string error_{};
    };

    struct SubmissionReservation
    {
        Submission submission_;
        bool created_ = false;
        bool conflict_ = false;
    };

    struct SubmissionChanges
    {
        int64_t revision_ = 0;
        bool more_ = false;
        std::vector<Submission> submissions_;
    };

    struct EchoMatch
    {
        bool matched_ = false;
        std::optional<int64_t> insertedId_;
        std::string submissionId_;
        bool replayed_ = false; // Exact already-consumed labelled echo; caller must not insert or republish.
    };

    struct SubmissionEchoLabel
    {
        bool present_ = false; // True even for an unrelated or malformed label.
        std::string attempt_;
        int64_t conversationId_ = 0;
        std::string submissionId_;
    };

    struct CollectionTransition
    {
        std::optional<bool> active_; // No value means startup after a possible unclean exit.
        std::chrono::system_clock::time_point observedAt_;
        std::optional<int64_t> firstLaterMessageId_;
        std::chrono::system_clock::time_point lastActivity_;
        bool deliberate_ = false;
    };

    struct CollectionGap
    {
        int64_t id_;
        int64_t afterMessageId_;
        std::chrono::system_clock::time_point stoppedAt_;
        std::optional<std::chrono::system_clock::time_point> resumedAt_;
        bool uncertainStart_;
        enum Reason { Outage, PlannedAbsence };
        Reason reason_ = Outage;
        std::optional<std::chrono::system_clock::time_point> leftAt_;
    };

    struct CollectionInfo
    {
        enum State { Waiting, Collecting, Interrupted, Unknown, Absent };
        State state_ = Waiting;
        std::vector<CollectionGap> gaps_;
        bool more_ = false;
    };

    struct LogLine
    {
        enum LogType
        {
            JOIN,
            PART,
            MODE,
            TOPIC,
            NOTICE,
            PRIVMSG
        };

        std::chrono::system_clock::time_point time_;
        std::string nickname_;
        LogType logType_;
        std::string message_;
        int64_t id_ = 0;
        std::optional<Submission::State> sendState_{};
        std::string sendError_{};
        std::string submissionId_{};
        bool incoming_ = true;
        bool mention_ = false;
    };

    class Archive
    {
    private:
        Archive(std::string userId);

    public:
        // Observers only schedule work; they must never read the archive or IRC state inline.
        uint64_t observe(std::string server, int64_t conversationId, std::function<void()> changed);
        void detach(uint64_t observer);
        void publish(const std::string &server, int64_t conversationId);
        std::optional<ConversationRecord> conversation(const std::string &serverName, int64_t conversationId,
            std::optional<ConversationKind> expectedKind = std::nullopt);
        std::vector<ConversationRecord> conversations();
        ConversationRecord ensurePeer(const std::string &serverName, const PeerAddress &address);
        std::optional<ConversationRecord> peerConversation(const std::string &serverName, const PeerAddress &address);
        std::pair<ConversationRecord, int64_t> insertPeerMessage(const std::string &serverName,
            const PeerAddress &address, const LogLine &line);
        ChannelCatalog loadChannels(const std::string &serverName);
        ChannelRecord selectChannel(const std::string &serverName, const std::string &channel, const std::string &key);
        ChannelRecord deselectChannel(const std::string &serverName, int64_t channelId,
            const std::deque<CollectionTransition> &pending);
        std::map<std::string, std::string> channelKeys(const std::string &serverName);
        UnreadSnapshot unreadCounts();
        MentionSnapshot unreadMentions(size_t lines, std::optional<int64_t> beforeId = std::nullopt);
        AccountUnreadSnapshot unreadState(size_t lines, std::optional<int64_t> beforeId = std::nullopt);
        MentionChanges mentionChanges(size_t lines, std::optional<int64_t> afterId);
        std::optional<UnreadSnapshot> acknowledgeRead(const std::string &serverName, int64_t channelId, int64_t displayedId);
        std::vector<LogLine> read(const std::string &serverName, int64_t conversationId,
            std::chrono::system_clock::time_point begin, std::chrono::system_clock::time_point end);
        std::vector<LogLine> read(const std::string &serverName, int64_t conversationId,
            std::chrono::system_clock::time_point end, size_t lines, bool includeEnd);
        std::vector<LogLine> readRecentMessages(const std::string &serverName, int64_t conversationId, size_t lines,
            HistoryView view = HistoryView::Messages);
        std::vector<LogLine> readEarlierMessages(const std::string &serverName, int64_t conversationId,
            int64_t beforeId, size_t lines, HistoryView view = HistoryView::Messages);
        std::vector<LogLine> readLaterMessages(const std::string &serverName, int64_t conversationId,
            int64_t afterId, size_t lines, HistoryView view = HistoryView::Messages);
        std::optional<std::vector<LogLine>> readMessageContext(const std::string &serverName, int64_t conversationId,
            int64_t messageId, size_t beforeLines, size_t afterLines, HistoryView view = HistoryView::Messages);
        SubmissionChanges submissionChanges(const std::string &serverName, int64_t conversationId,
            int64_t after, size_t lines);
        std::optional<int64_t> insert(const std::string &serverName, int64_t conversationId, const LogLine &logLine);
        void updateCollection(const std::string &serverName, int64_t conversationId, const CollectionTransition &transition);
        CollectionInfo collectionInfo(const std::string &serverName, int64_t conversationId,
            std::optional<int64_t> afterGapId = std::nullopt, bool recent = false);
        SubmissionReservation reserveSubmission(const std::string &serverName, int64_t conversationId,
            const std::string &id, const std::string &text);
        void recoverSubmissions();
        std::optional<Submission> submission(const std::string &serverName, int64_t conversationId, const std::string &id);
        std::vector<Submission> recentSubmissions(const std::string &serverName, int64_t conversationId);
        std::optional<int64_t> finishSubmission(const std::string &serverName, int64_t conversationId, const std::string &id,
            Submission::State state, const std::string &nickname, const std::string &error);
        void prepareSubmissionEcho(const std::string &serverName, int64_t conversationId, const std::string &id,
            const std::string &attempt, int64_t order, const std::string &nickname);
        EchoMatch reconcileEcho(const std::string &serverName, int64_t conversationId,
            const std::string &attempt, const std::string &text, const SubmissionEchoLabel &label = {});
        void discardSubmissionEchoes(const std::string &serverName);

    private:
        std::string userId_;
        struct Observer { std::string server_; int64_t conversationId_; std::function<void()> changed_; };
        std::mutex observersLock_;
        uint64_t nextObserver_ = 0;
        std::map<uint64_t, Observer> observers_;

        friend class User;
    };
}
