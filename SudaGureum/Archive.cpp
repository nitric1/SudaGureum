#include "Common.h"

#include "Archive.h"

#include "Configure.h"
#include "DB.h"
#include "Default.h"
#include "User.h"

namespace SudaGureum
{
    Archive::Archive(std::string userId)
        : userId_(std::move(userId))
    {
    }

    ChannelCatalog Archive::loadChannels(const std::string &serverName)
    {
        return ArchiveDB::instance().loadChannels(userId_, serverName);
    }

    ChannelRecord Archive::selectChannel(const std::string &serverName, const std::string &channel, const std::string &key)
    {
        return ArchiveDB::instance().selectChannel(userId_, serverName, channel, key);
    }

    ChannelRecord Archive::deselectChannel(const std::string &serverName, int64_t channelId,
        const std::deque<CollectionTransition> &pending)
    {
        return ArchiveDB::instance().deselectChannel(userId_, serverName, channelId, pending);
    }

    std::map<std::string, std::string> Archive::channelKeys(const std::string &serverName)
    {
        return ArchiveDB::instance().channelKeys(userId_, serverName);
    }

    UnreadSnapshot Archive::unreadCounts()
    {
        return ArchiveDB::instance().unreadCounts(userId_);
    }

    MentionSnapshot Archive::unreadMentions(size_t lines, std::optional<int64_t> beforeId)
    {
        return ArchiveDB::instance().unreadMentions(userId_, lines, beforeId);
    }

    std::optional<UnreadSnapshot> Archive::acknowledgeRead(const std::string &serverName, int64_t channelId, int64_t displayedId)
    {
        return ArchiveDB::instance().acknowledgeRead(userId_, serverName, channelId, displayedId);
    }

    // [begin, end)
    std::vector<LogLine> Archive::read(const std::string &serverName, const std::string &channel,
        std::chrono::system_clock::time_point begin, std::chrono::system_clock::time_point end)
    {
        return ArchiveDB::instance().fetchLogs(userId_, serverName, channel, begin, end);
    }

    // [end - lines, end] if includeEnd, [end - lines, end) otherwise
    std::vector<LogLine> Archive::read(const std::string &serverName, const std::string &channel,
        std::chrono::system_clock::time_point end, size_t lines, bool includeEnd)
    {
        return ArchiveDB::instance().fetchLogs(userId_, serverName, channel, end, lines, includeEnd);
    }

    std::optional<int64_t> Archive::insert(const std::string &serverName, const std::string &channel,
        const LogLine &logLine)
    {
        return ArchiveDB::instance().insertLog(userId_, serverName, channel, logLine);
    }

    std::vector<LogLine> Archive::readRecentMessages(const std::string &serverName, const std::string &channel, size_t lines)
    {
        return ArchiveDB::instance().fetchMessages(userId_, serverName, channel, lines);
    }

    std::vector<LogLine> Archive::readEarlierMessages(const std::string &serverName, const std::string &channel,
        int64_t beforeId, size_t lines)
    {
        return ArchiveDB::instance().fetchMessages(userId_, serverName, channel, lines, beforeId);
    }

    void Archive::updateCollection(const std::string &serverName, const std::string &channel,
        const CollectionTransition &transition)
    {
        ArchiveDB::instance().updateCollection(userId_, serverName, channel, transition);
    }

    std::vector<LogLine> Archive::readLaterMessages(const std::string &serverName, const std::string &channel,
        int64_t afterId, size_t lines)
    {
        return ArchiveDB::instance().fetchMessages(userId_, serverName, channel, lines, std::nullopt, afterId);
    }

    std::optional<std::vector<LogLine>> Archive::readMessageContext(const std::string &serverName, const std::string &channel,
        int64_t messageId, size_t beforeLines, size_t afterLines)
    {
        return ArchiveDB::instance().fetchMessageContext(userId_, serverName, channel, messageId, beforeLines, afterLines);
    }

    SubmissionChanges Archive::submissionChanges(const std::string &serverName, const std::string &channel,
        int64_t after, size_t lines)
    {
        return ArchiveDB::instance().submissionChanges(userId_, serverName, channel, after, lines);
    }

    CollectionInfo Archive::collectionInfo(const std::string &serverName, const std::string &channel, std::optional<int64_t> afterGapId)
    {
        return ArchiveDB::instance().collectionInfo(userId_, serverName, channel, afterGapId);
    }

    SubmissionReservation Archive::reserveSubmission(const std::string &serverName, const std::string &channel,
        const std::string &id, const std::string &text)
    {
        return ArchiveDB::instance().reserveSubmission(userId_, serverName, channel, id, text);
    }

    void Archive::recoverSubmissions()
    {
        ArchiveDB::instance().recoverSubmissions(userId_);
    }

    std::optional<Submission> Archive::submission(const std::string &serverName, const std::string &channel, const std::string &id)
    {
        return ArchiveDB::instance().submission(userId_, serverName, channel, id);
    }

    std::vector<Submission> Archive::recentSubmissions(const std::string &serverName, const std::string &channel)
    {
        return ArchiveDB::instance().recentSubmissions(userId_, serverName, channel);
    }

    std::optional<int64_t> Archive::finishSubmission(const std::string &serverName, const std::string &channel, const std::string &id,
        Submission::State state, const std::string &nickname, const std::string &error)
    {
        return ArchiveDB::instance().finishSubmission(userId_, serverName, channel, id, state, nickname, error);
    }

    void Archive::prepareSubmissionEcho(const std::string &serverName, const std::string &channel, const std::string &id,
        const std::string &attempt, int64_t order, const std::string &nickname)
    {
        ArchiveDB::instance().prepareSubmissionEcho(userId_, serverName, channel, id, attempt, order, nickname);
    }

    EchoMatch Archive::reconcileEcho(const std::string &serverName, const std::string &channel,
        const std::string &attempt, const std::string &text)
    {
        return ArchiveDB::instance().reconcileEcho(userId_, serverName, channel, attempt, text);
    }

    void Archive::discardSubmissionEchoes(const std::string &serverName)
    {
        ArchiveDB::instance().discardSubmissionEchoes(userId_, serverName);
    }
}
