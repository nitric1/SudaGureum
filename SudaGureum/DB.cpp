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
        db_.exec("CREATE TABLE IF NOT EXISTS CollectionState ("
            "userId TEXT NOT NULL, serverName TEXT NOT NULL, channel TEXT NOT NULL,"
            "state INTEGER NOT NULL, lastActivityTime INTEGER NOT NULL,"
            "PRIMARY KEY (userId, serverName, channel))");
        db_.exec("CREATE TABLE IF NOT EXISTS CollectionGap ("
            "idx INTEGER PRIMARY KEY AUTOINCREMENT, userId TEXT NOT NULL, serverName TEXT NOT NULL,"
            "channel TEXT NOT NULL, afterMessageId INTEGER NOT NULL, stoppedAt INTEGER NOT NULL,"
            "resumedAt INTEGER, uncertainStart INTEGER NOT NULL)");
        db_.exec("CREATE UNIQUE INDEX IF NOT EXISTS OpenCollectionGap ON CollectionGap"
            " (userId, serverName, channel) WHERE resumedAt IS NULL");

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
        const std::string &channel, size_t count, std::optional<int64_t> beforeId)
    {
        std::lock_guard<std::mutex> lock(lock_);
        if(count == 0 || (beforeId && *beforeId <= 0))
            return {};

        SQLite::Statement query(db_,
            "SELECT idx, userId, serverName, channel, logTime, nickname, logType, message FROM Log"
            " WHERE userId = @userId AND serverName = @serverName AND channel = @channel"
            " AND logType = @messageType" + std::string(beforeId ? " AND idx < @beforeId" : "") +
            " ORDER BY idx DESC LIMIT @count");
        query.bind("@userId", userId);
        query.bind("@serverName", serverName);
        query.bind("@channel", channel);
        query.bind("@messageType", static_cast<int>(LogLine::PRIVMSG));
        query.bind("@count", static_cast<int64_t>(count));
        if(beforeId) query.bind("@beforeId", *beforeId);

        auto logs = fetchLogs(query);
        std::reverse(logs.begin(), logs.end());
        return logs;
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
        time_t epoch = std::chrono::system_clock::to_time_t(logLine.time_);
        SQLite::Transaction transaction(db_);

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
        transaction.commit();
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
        const std::string &channel)
    {
        std::lock_guard<std::mutex> lock(lock_);
        CollectionInfo result;
        SQLite::Statement state(db_, "SELECT state FROM CollectionState WHERE userId = ? AND serverName = ? AND channel = ?");
        state.bind(1, userId);
        state.bind(2, serverName);
        state.bind(3, channel);
        if(state.executeStep()) result.state_ = static_cast<CollectionInfo::State>(state.getColumn(0).getInt());
        SQLite::Statement gaps(db_, "SELECT idx, afterMessageId, stoppedAt, resumedAt, uncertainStart FROM CollectionGap"
            " WHERE userId = ? AND serverName = ? AND channel = ? ORDER BY idx");
        gaps.bind(1, userId);
        gaps.bind(2, serverName);
        gaps.bind(3, channel);
        while(gaps.executeStep())
            result.gaps_.push_back({gaps.getColumn(0).getInt64(), gaps.getColumn(1).getInt64(),
                std::chrono::system_clock::from_time_t(gaps.getColumn(2).getInt64()),
                gaps.isColumnNull(3) ? std::nullopt : std::optional(std::chrono::system_clock::from_time_t(gaps.getColumn(3).getInt64())),
                gaps.getColumn(4).getInt() != 0});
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
