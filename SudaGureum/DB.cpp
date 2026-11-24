#include "Common.h"

#include "DB.h"

#include "Configure.h"
#include "Log.h"

namespace SQLite // SQLiteCpp custom function implementation
{
    void assertion_failed(const char *file, const int line, const char *func, const char *expr, const char *message)
    {
#ifdef _DEBUG
        auto &log = SudaGureum::Log::instance();
        log.critical("SQLiteCpp assertion failed: {}", message);
        log.critical("File: {}, line: {}, function: {}", file, line, func);
        log.critical("Expression: {}", expr);
#endif

        abort();
    }
}

namespace SudaGureum
{
    // TODO: db versioning

    namespace
    {
        std::filesystem::path databaseFile(const std::string &dbName)
        {
            std::filesystem::path dataPath = decodeUtf8(Configure::instance().get("data_path").value_or("./Data"));
            std::error_code ec;
            if(!std::filesystem::create_directories(dataPath, ec) && ec)
            {
                throw(std::runtime_error(std::format("cannot create data directory: {}", ec.message())));
                return {};
            }

            return dataPath / (dbName + ".db");
        }
    }

    const std::string ArchiveDB::DBName = "Archive";

    ArchiveDB::ArchiveDB()
        : db_(databaseFile(DBName), SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE)
    {
        db_.setBusyTimeout(5000);
        SQLite::Transaction tran(db_);

        db_.exec(
            "CREATE TABLE IF NOT EXISTS Log ("
            "    idx INTEGER PRIMARY KEY AUTOINCREMENT,"
            "    userId TEXT NOT NULL,"
            "    serverName TEXT NOT NULL,"
            "    channel TEXT NOT NULL,"
            "    logTime INTEGER NOT NULL,"
            "    nickname TEXT,"
            "    logType INTEGER NOT NULL,"
            "    message TEXT"
            ")"
            );
        db_.exec(
            "CREATE INDEX IF NOT EXISTS LogIndex ON Log (userId, serverName, channel, logTime DESC)"
            );
        db_.exec("CREATE INDEX IF NOT EXISTS ChannelMessageId ON Log (userId, serverName, channel, logType, idx)");
        db_.exec("CREATE TABLE IF NOT EXISTS CollectionState ("
            "userId TEXT NOT NULL, serverName TEXT NOT NULL, channel TEXT NOT NULL,"
            "state INTEGER NOT NULL, lastActivityTime INTEGER NOT NULL,"
            "PRIMARY KEY (userId, serverName, channel))");
        db_.exec("CREATE TABLE IF NOT EXISTS CollectionGap ("
            "idx INTEGER PRIMARY KEY AUTOINCREMENT, userId TEXT NOT NULL, serverName TEXT NOT NULL,"
            "channel TEXT NOT NULL, afterMessageId INTEGER NOT NULL, stoppedAt INTEGER NOT NULL,"
            "resumedAt INTEGER, uncertainStart INTEGER NOT NULL)");
        db_.exec("CREATE INDEX IF NOT EXISTS ChannelGapId ON CollectionGap (userId, serverName, channel, idx)");
        db_.exec("CREATE UNIQUE INDEX IF NOT EXISTS OpenCollectionGap ON CollectionGap"
            " (userId, serverName, channel) WHERE resumedAt IS NULL");
        db_.exec("CREATE TABLE IF NOT EXISTS OutgoingSubmission ("
            "userId TEXT NOT NULL, serverName TEXT NOT NULL, channel TEXT NOT NULL, submissionId TEXT NOT NULL,"
            "text TEXT NOT NULL, state INTEGER NOT NULL, nickname TEXT NOT NULL DEFAULT '', archiveId INTEGER,"
            "error TEXT NOT NULL DEFAULT '', PRIMARY KEY(userId, serverName, channel, submissionId))");
        db_.exec("CREATE TABLE IF NOT EXISTS OutgoingEcho ("
            "userId TEXT NOT NULL, serverName TEXT NOT NULL, channel TEXT NOT NULL, attempt TEXT NOT NULL,"
            "sendOrder INTEGER NOT NULL, submissionId TEXT NOT NULL, nickname TEXT NOT NULL, text TEXT NOT NULL,"
            "PRIMARY KEY(userId, serverName, channel, attempt, sendOrder))");
        db_.exec("CREATE INDEX IF NOT EXISTS PendingOutgoingEcho ON OutgoingEcho"
            " (userId, serverName, channel, attempt, text, sendOrder)");
        db_.exec("CREATE INDEX IF NOT EXISTS OutgoingArchive ON OutgoingSubmission (userId, serverName, channel, archiveId)");

        db_.exec("CREATE TABLE IF NOT EXISTS SubmissionChange (revision INTEGER PRIMARY KEY AUTOINCREMENT,"
            "userId TEXT NOT NULL, serverName TEXT NOT NULL, channel TEXT NOT NULL, submissionId TEXT NOT NULL,"
            "UNIQUE(userId, serverName, channel, submissionId))");
        db_.exec("CREATE INDEX IF NOT EXISTS ChangedSubmission ON SubmissionChange (userId, serverName, channel, revision)");
        // Revisions commit with the outcome itself and survive a browser outage or process restart.
        for(const auto &event : {std::string("INSERT"), std::string("UPDATE OF state, error, archiveId")})
            db_.exec("CREATE TRIGGER IF NOT EXISTS Submission" + std::string(event == "INSERT" ? "Inserted" : "Updated") +
                " AFTER " + event + " ON OutgoingSubmission BEGIN"
                " INSERT OR REPLACE INTO SubmissionChange(userId, serverName, channel, submissionId)"
                " VALUES(NEW.userId, NEW.serverName, NEW.channel, NEW.submissionId); END");

        tran.commit();
    }

    std::vector<LogLine> ArchiveDB::fetchLogs(const std::string &userId, const std::string &serverName, const std::string &channel,
        std::chrono::system_clock::time_point begin, std::chrono::system_clock::time_point end)
    {
        std::lock_guard<std::mutex> lock(lock_);
        if(begin >= end)
            return {};

        time_t beginEpoch = std::chrono::system_clock::to_time_t(begin);
        time_t endEpoch = std::chrono::system_clock::to_time_t(end);

        SQLite::Statement query(db_,
            "SELECT idx, userId, serverName, channel, logTime, nickname, logType, message FROM Log"
            " WHERE userId = @userId AND serverName = @serverName AND channel = @channel"
            " AND logTime >= @logTimeBegin AND logTime < @logTimeEnd"
            " ORDER BY idx ASC"
            );

        query.bind("@userId", userId);
        query.bind("@serverName", serverName);
        query.bind("@channel", channel);
        query.bind("@logTimeBegin", beginEpoch);
        query.bind("@logTimeEnd", endEpoch);

        return fetchLogs(query);
    }

    std::optional<Submission> ArchiveDB::readSubmission(const std::string &userId, const std::string &serverName,
        const std::string &channel, const std::string &id)
    {
        SQLite::Statement query(db_, "SELECT text, state, nickname, archiveId, error FROM OutgoingSubmission"
            " WHERE userId = ? AND serverName = ? AND channel = ? AND submissionId = ?");
        query.bind(1, userId); query.bind(2, serverName); query.bind(3, channel); query.bind(4, id);
        if(!query.executeStep()) return std::nullopt;
        return Submission{id, query.getColumn(0).getString(), static_cast<Submission::State>(query.getColumn(1).getInt()),
            query.getColumn(2).getString(), query.isColumnNull(3) ? std::nullopt : std::optional(query.getColumn(3).getInt64()),
            query.getColumn(4).getString()};
    }

    std::optional<Submission> ArchiveDB::submission(const std::string &userId, const std::string &serverName,
        const std::string &channel, const std::string &id)
    {
        std::lock_guard<std::mutex> lock(lock_);
        return readSubmission(userId, serverName, channel, id);
    }

    SubmissionReservation ArchiveDB::reserveSubmission(const std::string &userId, const std::string &serverName,
        const std::string &channel, const std::string &id, const std::string &text)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        if(auto existing = readSubmission(userId, serverName, channel, id))
        {
            transaction.commit();
            return {*existing, false, existing->text_ != text};
        }
        SQLite::Statement insert(db_, "INSERT INTO OutgoingSubmission"
            " (userId, serverName, channel, submissionId, text, state) VALUES (?, ?, ?, ?, ?, 0)");
        insert.bind(1, userId); insert.bind(2, serverName); insert.bind(3, channel); insert.bind(4, id); insert.bind(5, text);
        if(insert.exec() != 1) throw std::runtime_error("Submission reservation failed");
        transaction.commit();
        return {Submission{id, text}, true, false};
    }

    std::vector<Submission> ArchiveDB::recentSubmissions(const std::string &userId, const std::string &serverName,
        const std::string &channel)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Statement query(db_, "SELECT submissionId, text, state, nickname, archiveId, error FROM OutgoingSubmission"
            " WHERE userId = ? AND serverName = ? AND channel = ? AND (state != 1 OR error != '') ORDER BY rowid DESC LIMIT 100");
        query.bind(1, userId); query.bind(2, serverName); query.bind(3, channel);
        std::vector<Submission> result;
        while(query.executeStep())
            result.push_back({query.getColumn(0).getString(), query.getColumn(1).getString(),
                static_cast<Submission::State>(query.getColumn(2).getInt()), query.getColumn(3).getString(),
                query.isColumnNull(4) ? std::nullopt : std::optional(query.getColumn(4).getInt64()), query.getColumn(5).getString()});
        return result;
    }

    void ArchiveDB::recoverSubmissions(const std::string &userId)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        // Only application startup recovers reservations; archive readers leave live sends alone.
        SQLite::Statement recover(db_, "UPDATE OutgoingSubmission SET state = ?, error = 'Send outcome unknown'"
            " WHERE userId = ? AND (state = ? OR state = 4)");
        recover.bind(1, Submission::Unknown); recover.bind(2, userId); recover.bind(3, Submission::Pending);
        recover.exec();
        SQLite::Statement discard(db_, "DELETE FROM OutgoingEcho WHERE userId = ?");
        discard.bind(1, userId); discard.exec();
        transaction.commit();
    }

    std::optional<int64_t> ArchiveDB::finishSubmission(const std::string &userId, const std::string &serverName, const std::string &channel,
        const std::string &id, Submission::State state, const std::string &nickname, const std::string &error)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        auto idInserted = finishSubmissionInTransaction(userId, serverName, channel, id, state, nickname, error);
        transaction.commit();
        return idInserted;
    }

    std::optional<int64_t> ArchiveDB::finishSubmissionInTransaction(const std::string &userId, const std::string &serverName,
        const std::string &channel, const std::string &id, Submission::State state, const std::string &nickname,
        const std::string &error, bool echo)
    {
        auto existing = readSubmission(userId, serverName, channel, id);
        if(!existing || existing->state_ == Submission::Failed ||
            (echo && existing->state_ != Submission::Pending && existing->state_ != Submission::Unknown &&
                existing->state_ != Submission::AwaitingFeedback))
            return std::nullopt;
        if(!echo && existing->state_ == Submission::Unknown &&
            (state == Submission::Sent || state == Submission::AwaitingFeedback)) return std::nullopt;
        std::optional<int64_t> archiveId = existing->archiveId_;
        bool inserted = false;
        if((state == Submission::Sent || state == Submission::AwaitingFeedback) && !archiveId)
        {
            archiveId = insertLogInTransaction(userId, serverName, channel,
                {std::chrono::system_clock::now(), nickname, LogLine::PRIVMSG, existing->text_});
            if(!archiveId) throw std::runtime_error("Outgoing archive insertion failed");
            inserted = true;
        }
        SQLite::Statement update(db_, "UPDATE OutgoingSubmission SET state = ?, nickname = ?, archiveId = ?, error = ?"
            " WHERE userId = ? AND serverName = ? AND channel = ? AND submissionId = ?");
        update.bind(1, state); update.bind(2, nickname);
        if(archiveId) update.bind(3, *archiveId); else update.bind(3);
        update.bind(4, error); update.bind(5, userId); update.bind(6, serverName); update.bind(7, channel); update.bind(8, id);
        if(update.exec() != 1) throw std::runtime_error("Submission result update failed");
        if(state == Submission::Failed)
        {
            // A rejected attempt cannot consume the echo of a later intentional retry with identical text.
            SQLite::Statement discard(db_, "DELETE FROM OutgoingEcho"
                " WHERE userId = ? AND serverName = ? AND channel = ? AND submissionId = ?");
            discard.bind(1, userId); discard.bind(2, serverName); discard.bind(3, channel); discard.bind(4, id);
            discard.exec();
        }
        return inserted ? archiveId : std::nullopt;
    }

    void ArchiveDB::prepareSubmissionEcho(const std::string &userId, const std::string &serverName, const std::string &channel,
        const std::string &id, const std::string &attempt, int64_t order, const std::string &nickname)
    {
        std::lock_guard<std::mutex> lock(lock_);
        auto submission = readSubmission(userId, serverName, channel, id);
        if(!submission || submission->state_ != Submission::Pending) throw std::runtime_error("Submission is no longer pending");
        SQLite::Statement insert(db_, "INSERT INTO OutgoingEcho"
            " (userId, serverName, channel, attempt, sendOrder, submissionId, nickname, text) VALUES (?, ?, ?, ?, ?, ?, ?, ?)");
        insert.bind(1, userId); insert.bind(2, serverName); insert.bind(3, channel); insert.bind(4, attempt);
        insert.bind(5, order); insert.bind(6, id); insert.bind(7, nickname);
        insert.bind(8, submission->text_);
        if(insert.exec() != 1) throw std::runtime_error("Outgoing echo preparation failed");
    }

    EchoMatch ArchiveDB::reconcileEcho(const std::string &userId, const std::string &serverName, const std::string &channel,
        const std::string &attempt, const std::string &text)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        SQLite::Statement query(db_, "SELECT sendOrder, submissionId, nickname FROM OutgoingEcho"
            " WHERE userId = ? AND serverName = ? AND channel = ? AND attempt = ? AND text = ?"
            " ORDER BY sendOrder LIMIT 1");
        query.bind(1, userId); query.bind(2, serverName); query.bind(3, channel); query.bind(4, attempt);
        query.bind(5, text);
        if(!query.executeStep()) return {};
        const auto order = query.getColumn(0).getInt64();
        const auto id = query.getColumn(1).getString();
        const auto nickname = query.getColumn(2).getString();
        auto submission = readSubmission(userId, serverName, channel, id);
        if(!submission || submission->text_ != text || submission->state_ == Submission::Failed) return {};
        auto insertedId = finishSubmissionInTransaction(userId, serverName, channel, id, Submission::Sent, nickname, "", true);
        SQLite::Statement consume(db_, "DELETE FROM OutgoingEcho"
            " WHERE userId = ? AND serverName = ? AND channel = ? AND attempt = ? AND sendOrder = ?");
        consume.bind(1, userId); consume.bind(2, serverName); consume.bind(3, channel); consume.bind(4, attempt); consume.bind(5, order);
        if(consume.exec() != 1) throw std::runtime_error("Outgoing echo consumption failed");
        transaction.commit();
        return {true, insertedId, id};
    }

    void ArchiveDB::discardSubmissionEchoes(const std::string &userId, const std::string &serverName)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Statement discard(db_, "DELETE FROM OutgoingEcho WHERE userId = ? AND serverName = ?");
        discard.bind(1, userId); discard.bind(2, serverName); discard.exec();
    }

    std::vector<LogLine> ArchiveDB::fetchLogs(const std::string &userId, const std::string &serverName, const std::string &channel,
        std::chrono::system_clock::time_point end, size_t count, bool includeEnd, bool messagesOnly)
    {
        std::lock_guard<std::mutex> lock(lock_);
        if(count == 0)
            return {};

        time_t endEpoch = std::chrono::system_clock::to_time_t(end);

        SQLite::Statement query(db_,
            "SELECT idx, userId, serverName, channel, logTime, nickname, logType, message FROM Log"
            " WHERE userId = @userId AND serverName = @serverName AND channel = @channel"
            " AND logTime < @logTimeEnd"
            " AND (@messagesOnly = 0 OR logType = @messageType)"
            " ORDER BY idx DESC"
            " LIMIT @count"
            );

        query.bind("@userId", userId);
        query.bind("@serverName", serverName);
        query.bind("@channel", channel);
        query.bind("@logTimeEnd", endEpoch + (includeEnd ? 1 : 0));
        query.bind("@count", static_cast<int64_t>(count));
        query.bind("@messagesOnly", static_cast<int>(messagesOnly));
        query.bind("@messageType", static_cast<int>(LogLine::PRIVMSG));

        std::vector<LogLine> logs = fetchLogs(query);
        std::reverse(logs.begin(), logs.end());

        return logs;
    }

    std::vector<LogLine> ArchiveDB::fetchMessages(const std::string &userId, const std::string &serverName,
        const std::string &channel, size_t count, std::optional<int64_t> beforeId, std::optional<int64_t> afterId)
    {
        std::lock_guard<std::mutex> lock(lock_);
        if(count == 0 || (beforeId && *beforeId <= 0))
            return {};

        SQLite::Statement query(db_,
            "SELECT Log.idx, Log.userId, Log.serverName, Log.channel, Log.logTime, Log.nickname, Log.logType, Log.message,"
            " outgoing.submissionId, outgoing.state AS sendState, outgoing.error AS sendError FROM Log"
            " LEFT JOIN OutgoingSubmission outgoing ON outgoing.userId = Log.userId AND outgoing.serverName = Log.serverName"
            " AND outgoing.channel = Log.channel AND outgoing.archiveId = Log.idx"
            " WHERE Log.userId = @userId AND Log.serverName = @serverName AND Log.channel = @channel"
            " AND Log.logType = @messageType" + std::string(beforeId ? " AND Log.idx < @beforeId" : "") +
            std::string(afterId ? " AND Log.idx > @afterId ORDER BY Log.idx ASC" : " ORDER BY Log.idx DESC") + " LIMIT @count");
        query.bind("@userId", userId);
        query.bind("@serverName", serverName);
        query.bind("@channel", channel);
        query.bind("@messageType", static_cast<int>(LogLine::PRIVMSG));
        query.bind("@count", static_cast<int64_t>(count));
        if(beforeId) query.bind("@beforeId", *beforeId);
        if(afterId) query.bind("@afterId", *afterId);
        std::vector<LogLine> logs;
        while(query.executeStep())
        {
            LogLine line{std::chrono::system_clock::from_time_t(query.getColumn("logTime").getInt64()),
                query.getColumn("nickname").getString(), static_cast<LogLine::LogType>(query.getColumn("logType").getInt()),
                query.getColumn("message").getString(), query.getColumn("idx").getInt64()};
            if(!query.isColumnNull(8))
            {
                line.submissionId_ = query.getColumn(8).getString();
                line.sendState_ = static_cast<Submission::State>(query.getColumn(9).getInt());
                line.sendError_ = query.getColumn(10).getString();
            }
            logs.push_back(std::move(line));
        }
        if(!afterId) std::reverse(logs.begin(), logs.end());
        return logs;
    }

    SubmissionChanges ArchiveDB::submissionChanges(const std::string &userId, const std::string &serverName,
        const std::string &channel, int64_t after, size_t count)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SubmissionChanges changes;
        changes.revision_ = db_.execAndGet("SELECT COALESCE(MAX(revision), 0) FROM SubmissionChange").getInt64();
        if(count == 0) return changes;
        SQLite::Statement query(db_, "SELECT outgoing.submissionId, outgoing.text, outgoing.state, outgoing.nickname,"
            " outgoing.archiveId, outgoing.error, changes.revision FROM SubmissionChange changes"
            " JOIN OutgoingSubmission outgoing ON outgoing.userId = changes.userId AND outgoing.serverName = changes.serverName"
            " AND outgoing.channel = changes.channel AND outgoing.submissionId = changes.submissionId"
            " WHERE changes.userId = ? AND changes.serverName = ? AND changes.channel = ? AND changes.revision > ?"
            " ORDER BY changes.revision LIMIT ?");
        query.bind(1, userId); query.bind(2, serverName); query.bind(3, channel); query.bind(4, after);
        query.bind(5, static_cast<int64_t>(count + 1));
        int64_t lastRevision = after;
        while(query.executeStep())
        {
            if(changes.submissions_.size() == count) { changes.more_ = true; break; }
            changes.submissions_.push_back({query.getColumn(0).getString(), query.getColumn(1).getString(),
                static_cast<Submission::State>(query.getColumn(2).getInt()), query.getColumn(3).getString(),
                query.isColumnNull(4) ? std::nullopt : std::optional(query.getColumn(4).getInt64()), query.getColumn(5).getString()});
            lastRevision = query.getColumn(6).getInt64();
        }
        if(changes.more_) changes.revision_ = lastRevision;
        return changes;
    }

    std::vector<LogLine> ArchiveDB::fetchLogs(SQLite::Statement &query)
    {
        std::vector<LogLine> logs;

        while(query.executeStep())
        {
            time_t logTimeEpoch = query.getColumn("logTime");

            logs.push_back(LogLine
            {
                std::chrono::system_clock::from_time_t(logTimeEpoch),
                query.getColumn("nickname"),
                static_cast<LogLine::LogType>(query.getColumn("logType").getInt()),
                query.getColumn("message"),
                query.getColumn("idx").getInt64(),
            });
        }

        return logs;
    }

    std::optional<int64_t> ArchiveDB::insertLog(const std::string &userId, const std::string &serverName, const std::string &channel,
        const LogLine &logLine)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        auto id = insertLogInTransaction(userId, serverName, channel, logLine);
        transaction.commit();
        return id;
    }

    std::optional<int64_t> ArchiveDB::insertLogInTransaction(const std::string &userId, const std::string &serverName,
        const std::string &channel, const LogLine &logLine)
    {
        time_t epoch = std::chrono::system_clock::to_time_t(logLine.time_);
        SQLite::Statement query(db_,
            "INSERT INTO Log (userId, serverName, channel, logTime, nickname, logType, message)"
            " VALUES (@userId, @serverName, @channel, @logTime, @nickname, @logType, @message)"
            );

        query.bind("@userId", userId);
        query.bind("@serverName", serverName);
        query.bind("@channel", channel);
        query.bind("@logTime", epoch);
        query.bind("@nickname", logLine.nickname_);
        query.bind("@logType", logLine.logType_);
        query.bind("@message", logLine.message_);

        const bool inserted = query.exec() > 0;
        const auto id = db_.getLastInsertRowid();
        if(inserted)
        {
            SQLite::Statement activity(db_, "UPDATE CollectionState SET lastActivityTime = ?"
                " WHERE userId = ? AND serverName = ? AND channel = ? AND state = ?");
            activity.bind(1, epoch);
            activity.bind(2, userId);
            activity.bind(3, serverName);
            activity.bind(4, channel);
            activity.bind(5, CollectionInfo::Collecting);
            activity.exec();
        }
        return inserted ? std::optional(id) : std::nullopt;
    }

    void ArchiveDB::updateCollection(const std::string &userId, const std::string &serverName,
        const std::string &channel, const CollectionTransition &transition)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        const auto now = std::chrono::system_clock::to_time_t(transition.observedAt_);
        const auto active = transition.active_;
        auto bindKey = [&](SQLite::Statement &query)
        {
            query.bind("@user", userId);
            query.bind("@server", serverName);
            query.bind("@channel", channel);
        };
        SQLite::Statement initialize(db_, "INSERT OR IGNORE INTO CollectionState"
            " (userId, serverName, channel, state, lastActivityTime) VALUES (@user, @server, @channel, 0, @now)");
        bindKey(initialize);
        initialize.bind("@now", now);
        initialize.exec();
        SQLite::Statement current(db_, "SELECT state, lastActivityTime FROM CollectionState"
            " WHERE userId = @user AND serverName = @server AND channel = @channel");
        bindKey(current);
        current.executeStep();
        const auto state = static_cast<CollectionInfo::State>(current.getColumn(0).getInt());
        const auto lastActivity = current.getColumn(1).getInt64();
        if(state == CollectionInfo::Collecting && (!active || !*active))
        {
            SQLite::Statement gap(db_, "INSERT OR IGNORE INTO CollectionGap"
                " (userId, serverName, channel, afterMessageId, stoppedAt, uncertainStart)"
                " SELECT @user, @server, @channel, COALESCE(MAX(idx), 0), @stopped, @uncertain FROM Log"
                " WHERE userId = @user AND serverName = @server AND channel = @channel AND logType = @messageType"
                " AND (@before IS NULL OR idx < @before)");
            if(transition.firstLaterMessageId_) gap.bind("@before", *transition.firstLaterMessageId_);
            else gap.bind("@before");
            bindKey(gap);
            gap.bind("@stopped", active ? static_cast<int64_t>(now) : lastActivity);
            gap.bind("@uncertain", static_cast<int>(!active));
            gap.bind("@messageType", LogLine::PRIVMSG);
            gap.exec();
        }
        if(active && *active)
        {
            SQLite::Statement resume(db_, "UPDATE CollectionGap SET resumedAt = @now"
                " WHERE userId = @user AND serverName = @server AND channel = @channel AND resumedAt IS NULL");
            bindKey(resume);
            resume.bind("@now", now);
            resume.exec();
        }
        const auto next = active && *active ? CollectionInfo::Collecting :
            state == CollectionInfo::Waiting ? CollectionInfo::Waiting : CollectionInfo::Interrupted;
        SQLite::Statement update(db_, "UPDATE CollectionState SET state = @state, lastActivityTime = @now"
            " WHERE userId = @user AND serverName = @server AND channel = @channel");
        bindKey(update);
        update.bind("@state", next);
        update.bind("@now", std::chrono::system_clock::to_time_t(transition.lastActivity_));
        update.exec();
        transaction.commit();
    }

    CollectionInfo ArchiveDB::collectionInfo(const std::string &userId, const std::string &serverName,
        const std::string &channel, std::optional<int64_t> afterGapId)
    {
        std::lock_guard<std::mutex> lock(lock_);
        CollectionInfo result;
        SQLite::Statement state(db_, "SELECT state FROM CollectionState WHERE userId = ? AND serverName = ? AND channel = ?");
        state.bind(1, userId);
        state.bind(2, serverName);
        state.bind(3, channel);
        if(state.executeStep()) result.state_ = static_cast<CollectionInfo::State>(state.getColumn(0).getInt());
        SQLite::Statement gaps(db_, "SELECT idx, afterMessageId, stoppedAt, resumedAt, uncertainStart FROM CollectionGap"
            " WHERE userId = ? AND serverName = ? AND channel = ?" +
            std::string(afterGapId ? " AND idx >= ? ORDER BY idx LIMIT 101" : " ORDER BY idx"));
        gaps.bind(1, userId);
        gaps.bind(2, serverName);
        gaps.bind(3, channel);
        if(afterGapId) gaps.bind(4, *afterGapId);
        while(gaps.executeStep())
        {
            if(afterGapId && result.gaps_.size() == 100) { result.more_ = true; break; }
            result.gaps_.push_back({gaps.getColumn(0).getInt64(), gaps.getColumn(1).getInt64(),
                std::chrono::system_clock::from_time_t(gaps.getColumn(2).getInt64()),
                gaps.isColumnNull(3) ? std::nullopt : std::optional(std::chrono::system_clock::from_time_t(gaps.getColumn(3).getInt64())),
                gaps.getColumn(4).getInt() != 0});
        }
        return result;
    }

    const std::string UserDB::DBName = "User";

    UserDB::UserDB()
        : db_(databaseFile(DBName), SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE)
    {
        db_.setBusyTimeout(5000);
        SQLite::Transaction tran(db_);

        db_.exec(
            "CREATE TABLE IF NOT EXISTS User ("
            "    idx INTEGER PRIMARY KEY AUTOINCREMENT,"
            "    userId TEXT NOT NULL,"
            "    passwordHash TEXT NOT NULL"
            ")"
            );
        db_.exec(
            "CREATE INDEX IF NOT EXISTS UserIndex ON User (userId)"
            );

        db_.exec(
            "CREATE TABLE IF NOT EXISTS UserServer ("
            "    idx INTEGER PRIMARY KEY AUTOINCREMENT,"
            "    userIdx INTEGER NOT NULL,"
            "    serverName TEXT NOT NULL,"
            "    host TEXT NOT NULL,"
            "    port INTEGER NOT NULL"
            ")"
            );

        tran.commit();
    }

    std::vector<UserEntry> UserDB::fetchUserEntries()
    {
        SQLite::Statement query(db_, "SELECT userId FROM User");

        while(query.executeStep())
        {
            std::string userId = query.getColumn("userId");
        }

        return {};
    }

    std::string UserDB::fetchPasswordHash(const std::string &userId)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Statement query(db_,
            "SELECT userId, passwordHash FROM User"
            " WHERE userId = @userId"
            );

        query.bind("@userId", userId);

        if(!query.executeStep())
        {
            return {};
        }

        std::string hash = query.getColumn("passwordHash");
        // An ambiguous preexisting account must never authenticate arbitrarily.
        return query.executeStep() ? std::string() : hash;
    }

    bool UserDB::hasAccount()
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Statement query(db_, "SELECT 1 FROM User LIMIT 1");
        return query.executeStep();
    }

    bool UserDB::initializeAccount(const std::string &userId, const std::string &passwordHash)
    {
        if(userId.empty() || passwordHash.empty())
            throw std::invalid_argument("Account identifier and password hash are required");
        std::lock_guard<std::mutex> lock(lock_);
        // One write statement serializes setup processes and preserves any existing account.
        SQLite::Statement query(db_, "INSERT INTO User (userId, passwordHash)"
            " SELECT ?, ? WHERE NOT EXISTS (SELECT 1 FROM User)");
        query.bind(1, userId);
        query.bind(2, passwordHash);
        return query.exec() == 1;
    }
}
