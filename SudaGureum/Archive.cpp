#include "Common.h"

#include "Archive.h"

#include "Configure.h"
#include "DB.h"
#include "IrcParser.h"
#include "Default.h"
#include "User.h"
#include "Utility.h"

namespace SudaGureum
{
    bool Submission::validId(const std::string &id)
    {
        return id.size() == 32 && std::ranges::all_of(id, [](char c)
            { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
    }

    bool Submission::validText(const std::string &channel, const std::string &text)
    {
        if(text.empty() || text.find_first_of(std::string("\0\r\n\x01", 4)) != std::string::npos ||
            std::string("PRIVMSG ").size() + channel.size() + 2 + text.size() + 2 > 512) return false;
        try { decodeUtf8(text); } catch(const std::exception &) { return false; }
        return true;
    }

    bool Submission::validAction(const std::string &channel, const std::string &body)
    {
        // Only a typed action can introduce CTCP; user text is validated before wrapping.
        return validText(channel, body) && 8 + channel.size() + 2 + body.size() + 9 + 2 <= 512;
    }

    void Submission::writeResult(rapidjson::Writer<rapidjson::StringBuffer> &json) const
    {
        json.Key("id"); json.String(id_);
        json.Key("text"); json.String(text_);
        json.Key("state"); json.String(state_ == Pending ? "pending" : state_ == Sent || state_ == AwaitingFeedback ? "sent" :
            state_ == Failed ? "failed" : "unknown");
        json.Key("feedback_pending"); json.Bool(state_ == AwaitingFeedback);
        json.Key("detail"); json.String(error_);
        json.Key("archive_id"); if(archiveId_) json.String(std::to_string(*archiveId_)); else json.Null();
    }

    uint64_t Archive::observe(std::string server, std::string channel, std::function<void()> changed)
    {
        std::lock_guard<std::mutex> lock(observersLock_);
        const auto id = ++nextObserver_;
        observers_.emplace(id, Observer{std::move(server), std::move(channel), std::move(changed)});
        return id;
    }

    void Archive::detach(uint64_t observer)
    {
        std::lock_guard<std::mutex> lock(observersLock_);
        observers_.erase(observer);
    }

    void Archive::publish(const std::string &server, const std::string &channel)
    {
        std::vector<std::function<void()>> callbacks;
        {
            std::lock_guard<std::mutex> lock(observersLock_);
            for(const auto &[id, observer] : observers_)
                if(observer.server_.empty() || (observer.server_ == server && (channel.empty() || observer.channel_ == channel)))
                    callbacks.push_back(observer.changed_);
        }
        for(const auto &callback : callbacks) callback();
    }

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
        bool advanced;
        auto snapshot = ArchiveDB::instance().acknowledgeRead(userId_, serverName, channelId, displayedId, advanced);
        if(advanced) publish({}, {});
        return snapshot;
    }

    AccountUnreadSnapshot Archive::unreadState(size_t lines, std::optional<int64_t> beforeId)
    {
        return ArchiveDB::instance().unreadState(userId_, lines, beforeId);
    }

    MentionChanges Archive::mentionChanges(size_t lines, std::optional<int64_t> afterId)
    {
        return ArchiveDB::instance().mentionChanges(userId_, lines, afterId);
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
        auto id = ArchiveDB::instance().insertLog(userId_, serverName, channel, logLine);
        if(id) publish(serverName, channel);
        return id;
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
        publish(serverName, channel);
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

    CollectionInfo Archive::collectionInfo(const std::string &serverName, const std::string &channel, std::optional<int64_t> afterGapId, bool recent)
    {
        return ArchiveDB::instance().collectionInfo(userId_, serverName, channel, afterGapId, recent);
    }

    SubmissionReservation Archive::reserveSubmission(const std::string &serverName, const std::string &channel,
        const std::string &id, const std::string &text)
    {
        auto result = ArchiveDB::instance().reserveSubmission(userId_, serverName, channel, id, text);
        if(result.created_) publish(serverName, channel);
        return result;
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
        auto result = ArchiveDB::instance().finishSubmission(userId_, serverName, channel, id, state, nickname, error);
        publish(serverName, channel);
        return result;
    }

    void Archive::prepareSubmissionEcho(const std::string &serverName, const std::string &channel, const std::string &id,
        const std::string &attempt, int64_t order, const std::string &nickname)
    {
        ArchiveDB::instance().prepareSubmissionEcho(userId_, serverName, channel, id, attempt, order, nickname);
    }

    EchoMatch Archive::reconcileEcho(const std::string &serverName, const std::string &channel,
        const std::string &attempt, const std::string &text, const std::string &verifiedSubmission)
    {
        // Treat only the already-supported ACTION spelling/framing variants as
        // equivalent. The body, destination, attempt and reservation remain exact.
        const auto action = ircActionText(text);
        const auto canonical = action ? "\x01" "ACTION" + std::string(*action) + "\x01" : text;
        auto result = ArchiveDB::instance().reconcileEcho(userId_, serverName, channel, attempt, canonical, verifiedSubmission);
        if(result.insertedId_) publish(serverName, channel);
        return result;
    }

    void Archive::discardSubmissionEchoes(const std::string &serverName)
    {
        ArchiveDB::instance().discardSubmissionEchoes(userId_, serverName);
    }
}
