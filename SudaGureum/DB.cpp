#include "Common.h"

#include "DB.h"

#include "Configure.h"
#include "Log.h"
#include "Utility.h"

namespace SQLite // SQLiteCpp custom function implementation
{
    void assertion_failed([[maybe_unused]] const char *file, [[maybe_unused]] int line,
        [[maybe_unused]] const char *func, [[maybe_unused]] const char *expr, [[maybe_unused]] const char *message)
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
    namespace
    {
        std::filesystem::path databasePath(const std::string &dbName)
        {
            const std::filesystem::path dataPath = decodeUtf8(Configure::instance().get("data_path").value_or("./Data"));
            return std::filesystem::absolute(dataPath / (dbName + ".db"));
        }

        std::filesystem::path databaseFile(const std::string &dbName)
        {
            const auto path = databasePath(dbName);
            std::error_code ec;
            if(!std::filesystem::create_directories(path.parent_path(), ec) && ec)
            {
                throw(std::runtime_error(std::format("cannot create data directory: {}", ec.message())));
                return {};
            }

            return path;
        }
    }

    namespace
    {
        void createUserSchema(SQLite::Database &db)
        {
            db.exec("CREATE TABLE User ("
                "idx INTEGER PRIMARY KEY AUTOINCREMENT, userId TEXT NOT NULL, passwordHash TEXT NOT NULL)");
            db.exec("CREATE INDEX UserIndex ON User (userId)");
            db.exec("CREATE TABLE UserServer ("
                "idx INTEGER PRIMARY KEY AUTOINCREMENT, userIdx INTEGER NOT NULL,"
                "serverName TEXT NOT NULL, host TEXT NOT NULL, port INTEGER NOT NULL)");
        }

        void createArchiveSchema(SQLite::Database &db)
        {
            db.exec(R"ARCHIVE(
-- Shared archive for owned channel and peer conversations.

CREATE TABLE ServerProfile (
 userId TEXT NOT NULL, serverName TEXT NOT NULL,
 initialChannel TEXT NOT NULL, displayName TEXT NOT NULL, host TEXT NOT NULL, port INTEGER NOT NULL,
 encoding TEXT NOT NULL, nickname TEXT NOT NULL, tls INTEGER NOT NULL, caFile TEXT,
 registrationTimeoutSec INTEGER NOT NULL, desiredConnection INTEGER NOT NULL, originalProfile INTEGER NOT NULL,
 serverPassword TEXT NOT NULL DEFAULT '', passwordRevision TEXT NOT NULL DEFAULT '',
 nickServAccount TEXT NOT NULL DEFAULT '', nickServPassword TEXT NOT NULL DEFAULT '', nickServRevision TEXT NOT NULL DEFAULT '',
 startupCommands TEXT NOT NULL DEFAULT '',
 PRIMARY KEY(userId,serverName)
);
CREATE UNIQUE INDEX OriginalServerProfile ON ServerProfile(userId) WHERE originalProfile=1;
CREATE TABLE Conversation (
 idx INTEGER PRIMARY KEY AUTOINCREMENT CHECK(idx>0),
 userId TEXT NOT NULL, serverName TEXT NOT NULL,
 kind TEXT NOT NULL CHECK(kind IN ('channel','peer')),
 target TEXT NOT NULL CHECK(length(target)>0),
 readPosition INTEGER NOT NULL DEFAULT 0 CHECK(readPosition>=0),
 caseMapping TEXT, foldedNickname TEXT,
 UNIQUE(idx,kind),
 FOREIGN KEY(userId,serverName) REFERENCES ServerProfile(userId,serverName),
 CHECK((kind='channel' AND caseMapping IS NULL AND foldedNickname IS NULL) OR
       (kind='peer' AND caseMapping IS NOT NULL AND caseMapping IN ('ascii','rfc1459','rfc1459-strict','exact')
        AND foldedNickname IS NOT NULL AND length(foldedNickname)>0))
);
-- Channel identity preserves the current binary saved-name identity.
CREATE UNIQUE INDEX ChannelIdentity ON Conversation(userId,serverName,target) WHERE kind='channel';
CREATE UNIQUE INDEX PeerIdentity ON Conversation(userId,serverName,caseMapping,foldedNickname) WHERE kind='peer';
CREATE INDEX OwnedConversation ON Conversation(userId,serverName,kind,idx);
CREATE TABLE ChannelMembership (
 conversationId INTEGER PRIMARY KEY, kind TEXT NOT NULL DEFAULT 'channel' CHECK(kind='channel'),
 desiredMembership INTEGER NOT NULL CHECK(desiredMembership IN (0,1)),
 FOREIGN KEY(conversationId,kind) REFERENCES Conversation(idx,kind)
);
CREATE TABLE ChannelKey (
 conversationId INTEGER PRIMARY KEY REFERENCES ChannelMembership(conversationId), key TEXT NOT NULL
);
CREATE TABLE Log (
 idx INTEGER PRIMARY KEY AUTOINCREMENT CHECK(idx>0),
 conversationId INTEGER NOT NULL REFERENCES Conversation(idx),
 logTime INTEGER NOT NULL, nickname TEXT NOT NULL DEFAULT '',
 logType INTEGER NOT NULL CHECK(logType BETWEEN 0 AND 5), message TEXT NOT NULL DEFAULT '',
 incoming INTEGER NOT NULL DEFAULT 1 CHECK(incoming IN (0,1)),
 mention INTEGER NOT NULL DEFAULT 0 CHECK(mention IN (0,1)),
 UNIQUE(conversationId,idx), CHECK(mention=0 OR (incoming=1 AND logType=5))
);
CREATE INDEX LogIndex ON Log(conversationId,logTime DESC);
CREATE INDEX ConversationMessageId ON Log(conversationId,logType,idx);
CREATE INDEX UnreadIncomingMessage ON Log(conversationId,idx) WHERE incoming=1 AND logType=5;
CREATE INDEX UnreadMentionId ON Log(conversationId,idx) WHERE mention=1 AND incoming=1 AND logType=5;
CREATE TABLE OutgoingSubmission (
 conversationId INTEGER NOT NULL REFERENCES Conversation(idx), submissionId TEXT NOT NULL,
 text TEXT NOT NULL, state INTEGER NOT NULL CHECK(state BETWEEN 0 AND 4),
 nickname TEXT NOT NULL DEFAULT '', archiveId INTEGER, error TEXT NOT NULL DEFAULT '',
 echoAttempt TEXT NOT NULL DEFAULT '', echoMatched INTEGER NOT NULL DEFAULT 0 CHECK(echoMatched IN (0,1)),
 CHECK(echoMatched=0 OR (echoAttempt<>'' AND archiveId IS NOT NULL)),
 PRIMARY KEY(conversationId,submissionId), UNIQUE(conversationId,archiveId),
 FOREIGN KEY(conversationId,archiveId) REFERENCES Log(conversationId,idx)
);
CREATE TABLE OutgoingEcho (
 conversationId INTEGER NOT NULL, attempt TEXT NOT NULL, sendOrder INTEGER NOT NULL CHECK(sendOrder>0),
 submissionId TEXT NOT NULL, nickname TEXT NOT NULL, text TEXT NOT NULL,
 PRIMARY KEY(conversationId,attempt,sendOrder),
 FOREIGN KEY(conversationId,submissionId) REFERENCES OutgoingSubmission(conversationId,submissionId)
);
CREATE INDEX PendingOutgoingEcho ON OutgoingEcho(conversationId,attempt,text,sendOrder);
CREATE TABLE SubmissionChange (
 revision INTEGER PRIMARY KEY AUTOINCREMENT,
 conversationId INTEGER NOT NULL, submissionId TEXT NOT NULL,
 UNIQUE(conversationId,submissionId),
 FOREIGN KEY(conversationId,submissionId) REFERENCES OutgoingSubmission(conversationId,submissionId)
);
CREATE INDEX ChangedSubmission ON SubmissionChange(conversationId,revision);
CREATE TRIGGER SubmissionInserted AFTER INSERT ON OutgoingSubmission BEGIN
 INSERT OR REPLACE INTO SubmissionChange(conversationId,submissionId) VALUES(NEW.conversationId,NEW.submissionId);
END;
CREATE TRIGGER SubmissionUpdated AFTER UPDATE OF state,error,archiveId ON OutgoingSubmission BEGIN
 INSERT OR REPLACE INTO SubmissionChange(conversationId,submissionId) VALUES(NEW.conversationId,NEW.submissionId);
END;
CREATE TABLE CollectionState (
 conversationId INTEGER PRIMARY KEY REFERENCES ChannelMembership(conversationId),
 state INTEGER NOT NULL CHECK(state BETWEEN 0 AND 4), lastActivityTime INTEGER NOT NULL
);
CREATE TABLE CollectionGap (
 idx INTEGER PRIMARY KEY AUTOINCREMENT CHECK(idx>0),
 conversationId INTEGER NOT NULL REFERENCES ChannelMembership(conversationId),
 afterMessageId INTEGER NOT NULL CHECK(afterMessageId>=0),
 stoppedAt INTEGER NOT NULL, resumedAt INTEGER,
 uncertainStart INTEGER NOT NULL CHECK(uncertainStart IN (0,1)),
 reason INTEGER NOT NULL DEFAULT 0 CHECK(reason IN (0,1)), leftAt INTEGER
);
CREATE INDEX ConversationGapId ON CollectionGap(conversationId,idx);
CREATE UNIQUE INDEX OpenCollectionGap ON CollectionGap(conversationId) WHERE resumedAt IS NULL;
CREATE TRIGGER ConversationIdentityImmutable BEFORE UPDATE OF userId,serverName,kind,target,caseMapping,foldedNickname ON Conversation
 WHEN NEW.userId IS NOT OLD.userId OR NEW.serverName IS NOT OLD.serverName OR NEW.kind IS NOT OLD.kind
 OR NEW.target IS NOT OLD.target OR NEW.caseMapping IS NOT OLD.caseMapping OR NEW.foldedNickname IS NOT OLD.foldedNickname
 BEGIN SELECT RAISE(ABORT,'immutable conversation identity'); END;
CREATE TRIGGER InitialReadBoundary BEFORE INSERT ON Conversation WHEN NEW.readPosition<>0
 BEGIN SELECT RAISE(ABORT,'initial read boundary must be zero'); END;
CREATE TRIGGER ReadBoundary BEFORE UPDATE OF readPosition ON Conversation
 WHEN NEW.readPosition<OLD.readPosition OR (NEW.readPosition<>0 AND NOT EXISTS(
  SELECT 1 FROM Log WHERE conversationId=NEW.idx AND idx=NEW.readPosition AND logType=5))
 BEGIN SELECT RAISE(ABORT,'invalid conversation read boundary'); END;
CREATE TRIGGER LogIdentityImmutable BEFORE UPDATE OF idx,conversationId ON Log
 WHEN NEW.idx IS NOT OLD.idx OR NEW.conversationId IS NOT OLD.conversationId
 BEGIN SELECT RAISE(ABORT,'immutable log identity'); END;
CREATE TRIGGER LogBoundaryDelete BEFORE DELETE ON Log WHEN EXISTS(
 SELECT 1 FROM Conversation WHERE idx=OLD.conversationId AND readPosition=OLD.idx)
 OR EXISTS(SELECT 1 FROM CollectionGap WHERE conversationId=OLD.conversationId AND afterMessageId=OLD.idx)
 BEGIN SELECT RAISE(ABORT,'log is a retained boundary'); END;
CREATE TRIGGER LogBoundaryType BEFORE UPDATE OF logType ON Log WHEN NEW.logType<>5 AND (
 EXISTS(SELECT 1 FROM Conversation WHERE idx=OLD.conversationId AND readPosition=OLD.idx)
 OR EXISTS(SELECT 1 FROM CollectionGap WHERE conversationId=OLD.conversationId AND afterMessageId=OLD.idx))
 BEGIN SELECT RAISE(ABORT,'message is a retained boundary'); END;
CREATE TRIGGER PeerMentionInserted BEFORE INSERT ON Log WHEN NEW.mention<>0 AND
 (SELECT kind FROM Conversation WHERE idx=NEW.conversationId)<>'channel'
 BEGIN SELECT RAISE(ABORT,'peer messages are not channel mentions'); END;
CREATE TRIGGER PeerMentionUpdated BEFORE UPDATE OF mention ON Log WHEN NEW.mention<>0 AND
 (SELECT kind FROM Conversation WHERE idx=NEW.conversationId)<>'channel'
 BEGIN SELECT RAISE(ABORT,'peer messages are not channel mentions'); END;
CREATE TRIGGER LinkedMessageInserted BEFORE INSERT ON OutgoingSubmission WHEN NEW.archiveId IS NOT NULL AND NOT EXISTS(
 SELECT 1 FROM Log WHERE conversationId=NEW.conversationId AND idx=NEW.archiveId AND logType=5 AND message=NEW.text)
 BEGIN SELECT RAISE(ABORT,'invalid linked send message'); END;
CREATE TRIGGER LinkedMessageUpdated BEFORE UPDATE OF archiveId,text ON OutgoingSubmission WHEN NEW.archiveId IS NOT NULL AND NOT EXISTS(
 SELECT 1 FROM Log WHERE conversationId=NEW.conversationId AND idx=NEW.archiveId AND logType=5 AND message=NEW.text)
 BEGIN SELECT RAISE(ABORT,'invalid linked send message'); END;
CREATE TRIGGER GapBoundaryInserted BEFORE INSERT ON CollectionGap WHEN NEW.afterMessageId<>0 AND NOT EXISTS(
 SELECT 1 FROM Log WHERE conversationId=NEW.conversationId AND idx=NEW.afterMessageId AND logType=5)
 BEGIN SELECT RAISE(ABORT,'invalid collection gap boundary'); END;
CREATE TRIGGER GapBoundaryUpdated BEFORE UPDATE OF conversationId,afterMessageId ON CollectionGap WHEN NEW.afterMessageId<>0 AND NOT EXISTS(
 SELECT 1 FROM Log WHERE conversationId=NEW.conversationId AND idx=NEW.afterMessageId AND logType=5)
 BEGIN SELECT RAISE(ABORT,'invalid collection gap boundary'); END;


)ARCHIVE");
        }

        std::string foldedName(std::string value)
        {
            for(auto &character : value)
                if(character >= 'A' && character <= 'Z') character += 'a' - 'A';
            return value;
        }

        class SchemaError : public std::runtime_error
        {
        public:
            using std::runtime_error::runtime_error;
        };

        std::vector<std::string> schemaTokens(std::string_view sql, const std::set<std::string> &identifiers, bool index)
        {
            // Tokenize stored expressions without preparing or executing database-supplied SQL.
            std::vector<std::string> tokens;
            auto word = [](unsigned char c) { return c >= 128 || (c >= 'a' && c <= 'z') ||
                (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '$'; };
            for(size_t i = 0; i < sql.size();)
            {
                const char c = sql[i];
                if(static_cast<unsigned char>(c) <= ' ') { ++i; continue; }
                if(sql.substr(i, 2) == "--")
                {
                    i = sql.find('\n', i + 2);
                    if(i == std::string_view::npos) break;
                    continue;
                }
                if(sql.substr(i, 2) == "/*")
                {
                    i = sql.find("*/", i + 2);
                    if(i == std::string_view::npos) throw SchemaError("unterminated schema comment");
                    i += 2;
                    continue;
                }
                if(c == '\'' || c == '"' || c == '`' || c == '[')
                {
                    const char end = c == '[' ? ']' : c;
                    std::string value;
                    bool closed = false;
                    ++i;
                    while(i < sql.size())
                    {
                        if(sql[i] == end)
                        {
                            if(c != '[' && i + 1 < sql.size() && sql[i + 1] == end) { value += end; i += 2; continue; }
                            ++i;
                            closed = true;
                            break;
                        }
                        value += sql[i++];
                    }
                    if(!closed) throw SchemaError("unterminated schema quotation");
                    if(c == '\'') tokens.push_back("'" + value + "'");
                    else
                    {
                        value = foldedName(std::move(value));
                        // Preserve the distinction between SQL expressions such as NULL and quoted text.
                        tokens.push_back(identifiers.contains(value) ? value : "\"" + value + "\"");
                    }
                    continue;
                }
                const auto begin = i++;
                if(word(c)) while(i < sql.size() && word(sql[i])) ++i;
                tokens.push_back(foldedName(std::string(sql.substr(begin, i - begin))));
            }
            if(index)
            {
                // ASC is optional on index keys. Keep DESC, expressions and partial-index predicates intact.
                for(auto it = std::find(tokens.begin(), tokens.end(), "("); it != tokens.end() && *it != ")";)
                {
                    if(*it == "asc" && identifiers.contains(*std::prev(it)) && std::next(it) != tokens.end() &&
                        (*std::next(it) == "," || *std::next(it) == ")"))
                        it = tokens.erase(it);
                    else ++it;
                }
            }
            return tokens;
        }

        struct SchemaObject
        {
            std::string type;
            std::string table;
            std::vector<std::string> definition;
        };

        auto schemaObjects(SQLite::Database &db, const std::set<std::string> &identifiers)
        {
            std::map<std::pair<std::string, std::string>, SchemaObject> objects;
            // Internal objects such as sqlite_sequence and ANALYZE statistics belong to SQLite.
            SQLite::Statement query(db, "SELECT name, type, tbl_name, sql FROM main.sqlite_schema"
                " WHERE name NOT GLOB 'sqlite_*'");
            while(query.executeStep())
            {
                const auto type = query.getColumn(1).getString();
                objects.emplace(std::pair(type, foldedName(query.getColumn(0).getString())), SchemaObject{
                    type, query.getColumn(2).getString(), schemaTokens(query.getColumn(3).getString(), identifiers, type == "index")});
            }
            return objects;
        }

        void checkSchema(SQLite::Database &db, void (*create)(SQLite::Database &))
        {
            SQLite::Database expected(":memory:", SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
            create(expected);
            std::set<std::string> identifiers{"new", "old"}; // Trigger aliases qualify columns in stored expressions.
            SQLite::Statement names(expected, "SELECT name FROM sqlite_schema WHERE name NOT GLOB 'sqlite_*'"
                " UNION ALL SELECT col.name FROM sqlite_schema s, pragma_table_xinfo(s.name) col WHERE s.type='table'");
            while(names.executeStep()) identifiers.insert(foldedName(names.getColumn(0).getString()));
            auto actual = schemaObjects(db, identifiers);
            // Check tables first so a missing column is diagnosed before any index that uses it.
            SQLite::Statement order(expected, "SELECT name, type FROM sqlite_schema WHERE name NOT GLOB 'sqlite_*'"
                " ORDER BY type != 'table', rowid");
            const auto required = schemaObjects(expected, identifiers);
            while(order.executeStep())
            {
                const auto name = order.getColumn(0).getString();
                const auto key = std::pair(order.getColumn(1).getString(), foldedName(name));
                const auto &object = required.at(key);
                auto found = actual.find(key);
                if(found == actual.end())
                    throw SchemaError("missing " + object.type + " " + name + " on " + object.table);
                if(found->second.definition != object.definition)
                {
                    if(object.type == "table" && found->second.type == "table")
                    {
                        SQLite::Statement columns(expected, "SELECT name FROM pragma_table_xinfo(?) ORDER BY cid");
                        columns.bind(1, name);
                        SQLite::Statement hasColumn(db, "SELECT 1 FROM pragma_table_xinfo(?) WHERE name = ? COLLATE NOCASE");
                        while(columns.executeStep())
                        {
                            const auto column = columns.getColumn(0).getString();
                            hasColumn.bind(1, name);
                            hasColumn.bind(2, column);
                            if(!hasColumn.executeStep()) throw SchemaError("missing required column " + name + "." + column);
                            hasColumn.reset();
                        }
                    }
                    throw SchemaError("incompatible " + object.type + " " + name + " on " + object.table);
                }
                actual.erase(found);
            }
            if(!actual.empty()) throw SchemaError("unexpected " + actual.begin()->first.first + " " + actual.begin()->first.second);
        }

        bool createDatabaseFile(const std::filesystem::path &path)
        {
            // Claim only an absent file. Another startup must never initialize an existing empty database.
#ifdef _WIN32
            const auto file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if(file != INVALID_HANDLE_VALUE) { CloseHandle(file); return true; }
            const auto error = GetLastError();
            if(error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS) return false;
            throw std::system_error(static_cast<int>(error), std::system_category(), "cannot create database");
#else
            const auto file = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, S_IRUSR | S_IWUSR);
            if(file >= 0) { close(file); return true; }
            if(errno == EEXIST) return false;
            throw std::system_error(errno, std::generic_category(), "cannot create database");
#endif
        }

        int readSchemaVersion(SQLite::Database db, void (*create)(SQLite::Database &))
        {
            SQLite::Transaction transaction(db);
            checkSchema(db, create);
            return db.execAndGet("PRAGMA schema_version").getInt();
        }

        std::string databaseUri(const std::filesystem::path &path)
        {
            const auto name = path.generic_u8string();
            std::string uri = name.starts_with(u8"//") ? "file://" : "file:";
            for(const auto c : name)
                if(c == '%' || c == '?' || c == '#') uri += std::format("%{:02X}", static_cast<unsigned>(c));
                else uri += static_cast<char>(c);
            return uri;
        }

        int readOrphanWal(sqlite3_file *file, const std::filesystem::path &path, const std::filesystem::path &wal,
            void (*create)(SQLite::Database &))
        {
            // No shared-memory index survived. Let SQLite rebuild it for private copies of the two files.
            std::array<uint8_t, 16> bytes;
            if(!fillSecureRandomBytes(bytes)) throw std::runtime_error("cannot generate schema check directory name");
            std::string name = "sudagureum-schema-";
            for(const auto byte : bytes) name += std::format("{:02x}", byte);
            const auto directory = std::filesystem::temp_directory_path() / name;
#ifdef _WIN32
            if(!std::filesystem::create_directory(directory)) throw std::runtime_error("cannot create schema check directory");
#else
            if(mkdir(directory.c_str(), S_IRWXU) != 0)
                throw std::system_error(errno, std::generic_category(), "cannot create schema check directory");
#endif
            Finally cleanup([&directory] { std::error_code ec; std::filesystem::remove_all(directory, ec); });
            const auto copy = directory / path.filename();
            // Closing a separate OS descriptor for the main file could release our POSIX locks.
            sqlite3_int64 size = 0;
            auto rc = file->pMethods->xFileSize(file, &size);
            if(rc != SQLITE_OK) throw SQLite::Exception("cannot size database snapshot", rc);
            std::ofstream output;
            output.exceptions(std::ios::failbit | std::ios::badbit);
            output.open(copy, std::ios::binary);
            std::array<char, 65536> buffer;
            for(sqlite3_int64 offset = 0; offset < size;)
            {
                const int count = static_cast<int>(std::min<sqlite3_int64>(size - offset, buffer.size()));
                rc = file->pMethods->xRead(file, buffer.data(), count, offset);
                if(rc != SQLITE_OK) throw SQLite::Exception("cannot read database snapshot", rc);
                output.write(buffer.data(), count);
                offset += count;
            }
            output.close();
            std::filesystem::copy_file(wal, directory / wal.filename());
            return readSchemaVersion(SQLite::Database(copy, SQLITE_OPEN_READONLY, 5000), create);
        }

        int checkExistingDatabase(const std::filesystem::path &path, void (*create)(SQLite::Database &))
        {
            SQLite::Database guard(path, SQLITE_OPEN_READONLY, 5000);
            sqlite3_file *file = nullptr;
            auto rc = sqlite3_file_control(guard.getHandle(), "main", SQLITE_FCNTL_FILE_POINTER, &file);
            if(rc != SQLITE_OK) throw SQLite::Exception(guard.getHandle(), rc);
            // Hold SQLite's main-file lock without starting a pager transaction that might create sidecars.
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while((rc = file->pMethods->xLock(file, SQLITE_LOCK_SHARED)) == SQLITE_BUSY &&
                std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            if(rc != SQLITE_OK) throw SQLite::Exception("cannot lock database for schema check", rc);
            Finally unlock([file] { file->pMethods->xUnlock(file, SQLITE_LOCK_NONE); });
            char versions[2]{};
            rc = file->pMethods->xRead(file, versions, sizeof(versions), 18);
            if(rc != SQLITE_OK && rc != SQLITE_IOERR_SHORT_READ) throw SQLite::Exception("cannot read database header", rc);
            auto wal = path, shm = path;
            wal += "-wal";
            shm += "-shm";
            if(versions[0] != 2 && versions[1] != 2 && !std::filesystem::exists(wal))
                return readSchemaVersion(SQLite::Database(path, SQLITE_OPEN_READONLY, 5000), create);

            const auto uri = databaseUri(path);
            auto checkedUri = [&](const char *option) {
                return readSchemaVersion(SQLite::Database(uri + option, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, 5000), create);
            };
            // While our shared lock is held, SQLite cannot retire a newly created WAL or shm.
            // If another connection starts WAL processing mid-check, take a fresh snapshot using its index.
            if(!std::filesystem::exists(wal))
            {
                try
                {
                    const auto version = checkedUri("?immutable=1");
                    if(!std::filesystem::exists(wal)) return version;
                }
                catch(const std::exception &) { if(!std::filesystem::exists(wal)) throw; }
            }
            if(!std::filesystem::exists(shm))
            {
                try
                {
                    const auto version = readOrphanWal(file, path, wal, create);
                    if(!std::filesystem::exists(shm)) return version;
                }
                catch(const std::exception &) { if(!std::filesystem::exists(shm)) throw; }
            }
            return checkedUri("?readonly_shm=1");
        }

        SQLite::Database openArchiveDatabase()
        {
            const auto path = databasePath("Archive");
            const auto utf8Path = path.u8string();
            const std::string displayPath(utf8Path.begin(), utf8Path.end());
            auto startupError = [&displayPath](const std::exception &error, bool incompatible)
            {
                auto message = std::format("Cannot start with archive '{}': {}.", displayPath, error.what());
                if(incompatible)
                    message += " Move Archive.db and any accompanying -wal/-shm/-journal files aside to keep them,"
                        " then restart to create a fresh archive. The existing User.db account can be kept.";
                else
                    message += " Check the data path, file access and whether another process is using the archive, then retry.";
                return std::runtime_error(message);
            };
            try
            {
                const auto archive = databaseFile("Archive");
                if(createDatabaseFile(archive))
                {
                    SQLite::Database db(archive, SQLITE_OPEN_READWRITE, 5000);
                    db.exec("PRAGMA foreign_keys = ON");
                    if(db.execAndGet("PRAGMA foreign_keys").getInt() != 1)
                        throw std::runtime_error("Archive foreign-key enforcement is unavailable");
                    SQLite::Transaction transaction(db);
                    createArchiveSchema(db);
                    transaction.commit();
                    return db;
                }

                const auto schemaVersion = checkExistingDatabase(archive, createArchiveSchema);
                SQLite::Database db(archive, SQLITE_OPEN_READWRITE, 5000);
                    db.exec("PRAGMA foreign_keys = ON");
                    if(db.execAndGet("PRAGMA foreign_keys").getInt() != 1)
                        throw std::runtime_error("Archive foreign-key enforcement is unavailable");
                // Validate the live handle under its write lock before using it.
                db.exec("BEGIN IMMEDIATE");
                if(db.execAndGet("PRAGMA schema_version").getInt() != schemaVersion)
                    throw std::runtime_error("archive schema changed during startup; try again");
                checkSchema(db, createArchiveSchema);
                db.exec("COMMIT");
                return db;
            }
            catch(const SchemaError &error)
            {
                throw startupError(error, true);
            }
            catch(const SQLite::Exception &error)
            {
                throw startupError(error, error.getErrorCode() == SQLITE_NOTADB || error.getErrorCode() == SQLITE_CORRUPT);
            }
            catch(const std::exception &error)
            {
                throw startupError(error, false);
            }
        }

        std::runtime_error userDatabaseError(const std::filesystem::path &path, const std::exception &error, bool incompatible)
        {
            const auto utf8Path = path.u8string();
            const std::string displayPath(utf8Path.begin(), utf8Path.end());
            auto message = std::format("Cannot open account database '{}': {}.", displayPath, error.what());
            if(incompatible)
                message += " Move User.db and any accompanying -wal/-shm/-journal files aside to keep them,"
                    " then run --setup-account to create a fresh account. The existing Archive.db can be kept.";
            else
                message += " Check the data path, file access and whether another process is using the account database, then retry.";
            return std::runtime_error(message);
        }

        template<typename Operation>
        auto withUserDatabaseError(const std::filesystem::path &path, Operation operation)
        {
            try
            {
                return operation();
            }
            catch(const SchemaError &error)
            {
                throw userDatabaseError(path, error, true);
            }
            catch(const SQLite::Exception &error)
            {
                throw userDatabaseError(path, error, error.getErrorCode() == SQLITE_NOTADB || error.getErrorCode() == SQLITE_CORRUPT);
            }
            catch(const std::exception &error)
            {
                throw userDatabaseError(path, error, false);
            }
        }

        void createUserDatabaseFile(const std::filesystem::path &path)
        {
            std::filesystem::path temporary;
            do
            {
                std::array<uint8_t, 16> bytes;
                if(!fillSecureRandomBytes(bytes)) throw std::runtime_error("cannot generate account database temporary filename");
                std::string token;
                for(const auto byte : bytes) token += std::format("{:02x}", byte);
                temporary = path;
                temporary += "." + token + ".tmp";
            } while(!createDatabaseFile(temporary));
            Finally cleanup([&temporary]()
            {
                for(const auto suffix : {"", "-journal", "-wal", "-shm"})
                {
                    auto artifact = temporary;
                    artifact += suffix;
                    std::error_code error;
                    std::filesystem::remove(artifact, error);
                }
            });
            {
                SQLite::Database db(temporary, SQLITE_OPEN_READWRITE, 5000);
                SQLite::Transaction transaction(db);
                createUserSchema(db);
                transaction.commit();
            }

            // Publish only the complete schema. A competing setup may already have published its own file.
#ifdef _WIN32
            if(MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH)) return;
            const auto error = GetLastError();
            if(error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS) return;
            throw std::system_error(static_cast<int>(error), std::system_category(), "cannot publish account database");
#else
            if(link(temporary.c_str(), path.c_str()) == 0 || errno == EEXIST) return;
            throw std::system_error(errno, std::generic_category(), "cannot publish account database");
#endif
        }

        SQLite::Database openUserDatabase(const std::string &dbName)
        {
            const auto path = databasePath(dbName);
            return withUserDatabaseError(path, [&path, &dbName]()
            {
                const auto account = databaseFile(dbName);
                if(!std::filesystem::exists(account)) createUserDatabaseFile(account);
                SQLite::Database db(account, SQLITE_OPEN_READWRITE, 5000);
                SQLite::Transaction transaction(db);
                checkSchema(db, createUserSchema); // Validate the handle used by callers, even after an earlier startup check.
                transaction.commit();
                return db;
            });
        }
    }


    void ArchiveDB::checkExistingSchema()
    {
        const auto path = databasePath("Archive");
        if(!std::filesystem::exists(path)) return;
        try { checkExistingDatabase(path, createArchiveSchema); }
        catch(const std::exception &error)
        {
            const auto name = path.u8string();
            throw std::runtime_error(std::format("Cannot open archive '{}': {}. No migration is performed. "
                "Stop the service and retain Archive.db with its matching -wal/-shm/-journal files before choosing a fresh archive. "
                "Saved history, profiles, credentials and joins remain in the retained archive.",
                std::string(name.begin(), name.end()), error.what()));
        }
    }

    ArchiveDB::ArchiveDB()
        : db_(openArchiveDatabase())
    {
    }

    UserServerInfoSet ArchiveDB::initializeServers(const std::string &userId, const UserServerInfo &seed)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_, SQLite::TransactionBehavior::IMMEDIATE);
        SQLite::Statement existing(db_, "SELECT 1 FROM ServerProfile WHERE userId = ? LIMIT 1");
        existing.bind(1, userId);
        if(!existing.executeStep())
        {
            if(seed.channels_.empty() || seed.nicknames_.empty())
                throw std::invalid_argument("The initial IRC profile requires a channel and nickname");
            SQLite::Statement server(db_, "INSERT INTO ServerProfile(userId, serverName, initialChannel, displayName,"
                "host, port, encoding, nickname, tls, caFile, registrationTimeoutSec, desiredConnection, originalProfile)"
                " VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 1, 1)");
            server.bind(1, userId); server.bind(2, seed.name_); server.bind(3, seed.channels_.front());
            server.bind(4, seed.displayName_); server.bind(5, seed.host_); server.bind(6, static_cast<int>(seed.port_));
            server.bind(7, seed.encoding_); server.bind(8, seed.nicknames_.front()); server.bind(9, seed.ssl_ ? 1 : 0);
            if(seed.connectionOptions_.caFile_) server.bind(10, *seed.connectionOptions_.caFile_);
            else server.bind(10);
            server.bind(11, static_cast<int64_t>(seed.connectionOptions_.registrationTimeout_.count())); server.exec();
            SQLite::Statement channel(db_, "INSERT INTO Conversation(userId, serverName, kind, target) VALUES(?, ?, 'channel', ?)");
            channel.bind(1, userId); channel.bind(2, seed.name_); channel.bind(3, seed.channels_.front()); channel.exec();
            SQLite::Statement membership(db_, "INSERT INTO ChannelMembership(conversationId, desiredMembership) VALUES(?, 1)");
            membership.bind(1, db_.getLastInsertRowid()); membership.exec();
        }

        UserServerInfoSet profiles;
        SQLite::Statement saved(db_, "SELECT serverName, displayName, host, port, encoding, nickname, tls, caFile,"
            "registrationTimeoutSec, desiredConnection, originalProfile, serverPassword, passwordRevision, nickServAccount, nickServPassword, nickServRevision, startupCommands"
            " FROM ServerProfile WHERE userId = ? ORDER BY serverName");
        saved.bind(1, userId);
        while(saved.executeStep())
        {
            UserServerInfo profile;
            profile.name_ = saved.getColumn(0).getString(); profile.displayName_ = saved.getColumn(1).getString();
            profile.host_ = saved.getColumn(2).getString();
            const auto port = saved.getColumn(3).getInt64();
            const auto timeout = saved.getColumn(8).getInt64();
            if(port <= 0 || port > 65535 || timeout <= 0 || timeout > std::numeric_limits<unsigned int>::max())
                throw std::runtime_error("Saved IRC profile has invalid connection settings");
            profile.port_ = static_cast<uint16_t>(port); profile.encoding_ = saved.getColumn(4).getString();
            profile.nicknames_ = {saved.getColumn(5).getString()}; profile.ssl_ = saved.getColumn(6).getInt() != 0;
            if(!saved.isColumnNull(7)) profile.connectionOptions_.caFile_ = saved.getColumn(7).getString();
            profile.connectionOptions_.registrationTimeout_ = std::chrono::seconds(timeout);
            profile.desiredConnection_ = saved.getColumn(9).getInt() != 0; profile.originalProfile_ = saved.getColumn(10).getInt() != 0;
            profile.connectionOptions_.serverPassword_ = saved.getColumn(11).getString();
            validateIrcServerPassword(profile.connectionOptions_.serverPassword_);
            profile.passwordRevision_ = saved.getColumn(12).getString();
            profile.connectionOptions_.nickServ_ = {saved.getColumn(13).getString(), saved.getColumn(14).getString()};
            profile.connectionOptions_.nickServ_.validate();
            profile.nickServRevision_ = saved.getColumn(15).getString();
            profile.connectionOptions_.startupCommands_ = StartupCommands(saved.getColumn(16).getString());
            if(!profiles.insert(std::move(profile)).second)
                throw std::runtime_error("Saved IRC profiles have duplicate server keys");
        }
        transaction.commit();
        return profiles;
    }

    void ArchiveDB::renameServer(const std::string &userId, const std::string &serverName, const std::string &displayName)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Statement update(db_, "UPDATE ServerProfile SET displayName = ? WHERE userId = ? AND serverName = ?");
        update.bind(1, displayName); update.bind(2, userId); update.bind(3, serverName);
        if(update.exec() != 1) throw std::out_of_range("Server profile not found");
    }

    void ArchiveDB::setServerConnection(const std::string &userId, const std::string &serverName, bool desired)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Statement update(db_, "UPDATE ServerProfile SET desiredConnection = ? WHERE userId = ? AND serverName = ?");
        update.bind(1, static_cast<int>(desired)); update.bind(2, userId); update.bind(3, serverName);
        if(update.exec() != 1) throw std::out_of_range("Server profile not found");
    }

    void ArchiveDB::addServer(const std::string &userId, const UserServerInfo &profile)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Statement insert(db_, "INSERT INTO ServerProfile(userId, serverName, initialChannel, displayName,"
            "host, port, encoding, nickname, tls, caFile, registrationTimeoutSec, desiredConnection, originalProfile, serverPassword, passwordRevision, nickServAccount, nickServPassword, nickServRevision, startupCommands)"
            " VALUES(?, ?, '', ?, ?, ?, ?, ?, ?, ?, ?, 0, 0, ?, ?, ?, ?, ?, ?)");
        insert.bind(1, userId); insert.bind(2, profile.name_); insert.bind(3, profile.displayName_);
        insert.bind(4, profile.host_); insert.bind(5, profile.port_); insert.bind(6, profile.encoding_);
        insert.bind(7, profile.nicknames_.front()); insert.bind(8, static_cast<int>(profile.ssl_));
        if(profile.connectionOptions_.caFile_) insert.bind(9, *profile.connectionOptions_.caFile_);
        else insert.bind(9);
        insert.bind(10, static_cast<int64_t>(profile.connectionOptions_.registrationTimeout_.count()));
        insert.bind(11, profile.connectionOptions_.serverPassword_); insert.bind(12, profile.passwordRevision_);
        insert.bind(13, profile.connectionOptions_.nickServ_.account); insert.bind(14, profile.connectionOptions_.nickServ_.password);
        insert.bind(15, profile.nickServRevision_);
        insert.bind(16, profile.connectionOptions_.startupCommands_.text());
        insert.exec();
    }

    void ArchiveDB::editServer(const std::string &userId, const UserServerInfo &profile)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Statement update(db_, "UPDATE ServerProfile SET host = ?, port = ?, tls = ?, nickname = ?, serverPassword = ?, passwordRevision = ?,"
            " nickServAccount = ?, nickServPassword = ?, nickServRevision = ?, startupCommands = ?"
            " WHERE userId = ? AND serverName = ?");
        update.bind(1, profile.host_); update.bind(2, profile.port_); update.bind(3, static_cast<int>(profile.ssl_)); update.bind(4, profile.nicknames_.front());
        update.bind(5, profile.connectionOptions_.serverPassword_); update.bind(6, profile.passwordRevision_);
        update.bind(7, profile.connectionOptions_.nickServ_.account); update.bind(8, profile.connectionOptions_.nickServ_.password);
        update.bind(9, profile.nickServRevision_); update.bind(10, profile.connectionOptions_.startupCommands_.text());
        update.bind(11, userId); update.bind(12, profile.name_);
        if(update.exec() != 1) throw std::out_of_range("Server profile not found");
    }



    ConversationRecord ArchiveDB::readConversationRecord(SQLite::Statement &query)
    {
        ConversationRecord record;
        record.id_ = query.getColumn(0).getInt64();
        record.serverName_ = query.getColumn(1).getString();
        record.kind_ = query.getColumn(2).getString() == "channel" ? ConversationKind::Channel : ConversationKind::Peer;
        record.target_ = query.getColumn(3).getString(); record.readPosition_ = query.getColumn(4).getInt64();
        if(!query.isColumnNull(5)) record.caseMapping_ = query.getColumn(5).getString();
        if(!query.isColumnNull(6)) record.foldedNickname_ = query.getColumn(6).getString();
        if(!query.isColumnNull(7)) record.desiredMembership_ = query.getColumn(7).getInt() != 0;
        if(record.kind_ == ConversationKind::Channel && !record.desiredMembership_)
            throw std::runtime_error("Channel conversation is missing membership state");
        return record;
    }

    std::optional<ConversationRecord> ArchiveDB::resolveConversationInTransaction(const std::string &userId,
        const std::optional<std::string> &serverName, int64_t conversationId, std::optional<ConversationKind> expectedKind)
    {
        SQLite::Statement query(db_, "SELECT c.idx, c.serverName, c.kind, c.target, c.readPosition,"
            " c.caseMapping, c.foldedNickname, m.desiredMembership FROM Conversation c"
            " JOIN ServerProfile s ON s.userId = c.userId AND s.serverName = c.serverName"
            " LEFT JOIN ChannelMembership m ON m.conversationId = c.idx"
            " WHERE c.userId = ? AND c.idx = ? AND (? IS NULL OR c.serverName = ?)");
        query.bind(1, userId); query.bind(2, conversationId);
        if(serverName) { query.bind(3, *serverName); query.bind(4, *serverName); }
        else { query.bind(3); query.bind(4); }
        if(!query.executeStep()) return std::nullopt;
        auto record = readConversationRecord(query);
        if(expectedKind && record.kind_ != *expectedKind) return std::nullopt;
        return record;
    }

    ConversationRecord ArchiveDB::requireConversationInTransaction(const std::string &userId,
        const std::string &serverName, int64_t conversationId, std::optional<ConversationKind> expectedKind)
    {
        auto result = resolveConversationInTransaction(userId, serverName, conversationId, expectedKind);
        if(!result) throw std::out_of_range("Conversation not found");
        return std::move(*result);
    }

    std::vector<ConversationRecord> ArchiveDB::readConversationCatalog(const std::string &userId)
    {
        SQLite::Statement query(db_, "SELECT c.idx, c.serverName, c.kind, c.target, c.readPosition,"
            " c.caseMapping, c.foldedNickname, m.desiredMembership FROM Conversation c"
            " JOIN ServerProfile s ON s.userId = c.userId AND s.serverName = c.serverName"
            " LEFT JOIN ChannelMembership m ON m.conversationId = c.idx WHERE c.userId = ? ORDER BY c.serverName, c.idx");
        query.bind(1, userId);
        std::vector<ConversationRecord> result;
        while(query.executeStep()) result.push_back(readConversationRecord(query));
        return result;
    }

    std::optional<ConversationRecord> ArchiveDB::conversation(const std::string &userId,
        std::optional<std::string> serverName, int64_t conversationId, std::optional<ConversationKind> expectedKind)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        auto result = resolveConversationInTransaction(userId, serverName, conversationId, expectedKind);
        transaction.commit();
        return result;
    }

    std::vector<ConversationRecord> ArchiveDB::conversations(const std::string &userId)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        auto result = readConversationCatalog(userId);
        transaction.commit();
        return result;
    }

    std::pair<ConversationRecord, bool> ArchiveDB::ensurePeer(const std::string &userId,
        const std::string &serverName, const PeerAddress &address)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_, SQLite::TransactionBehavior::IMMEDIATE);
        auto result = ensurePeerInTransaction(userId, serverName, address);
        transaction.commit();
        if(result.second) ++unreadRevision_;
        return result;
    }

    std::optional<ConversationRecord> ArchiveDB::peerConversation(const std::string &userId,
        const std::string &serverName, const PeerAddress &address)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        SQLite::Statement identity(db_, "SELECT idx FROM Conversation WHERE userId=? AND serverName=? AND kind='peer'"
            " AND caseMapping=? AND foldedNickname=?");
        identity.bind(1, userId); identity.bind(2, serverName); identity.bind(3, address.caseMapping_);
        identity.bind(4, address.foldedNickname_);
        auto result = identity.executeStep() ? resolveConversationInTransaction(userId, serverName,
            identity.getColumn(0).getInt64(), ConversationKind::Peer) : std::nullopt;
        transaction.commit();
        return result;
    }

    std::pair<ConversationRecord, bool> ArchiveDB::ensurePeerInTransaction(const std::string &userId,
        const std::string &serverName, const PeerAddress &address)
    {
        const auto valid = PeerAddress::from(address.target_, address.caseMapping_);
        if(!valid || valid->caseMapping_ != address.caseMapping_ || valid->foldedNickname_ != address.foldedNickname_)
            throw std::invalid_argument("Invalid peer address");
        SQLite::Statement create(db_, "INSERT INTO Conversation(userId,serverName,kind,target,caseMapping,foldedNickname)"
            " VALUES(?,?,'peer',?,?,?) ON CONFLICT(userId,serverName,caseMapping,foldedNickname) WHERE kind='peer' DO NOTHING");
        create.bind(1, userId); create.bind(2, serverName); create.bind(3, address.target_);
        create.bind(4, address.caseMapping_); create.bind(5, address.foldedNickname_);
        const bool created = create.exec() == 1;
        SQLite::Statement identity(db_, "SELECT idx FROM Conversation WHERE userId=? AND serverName=? AND kind='peer'"
            " AND caseMapping=? AND foldedNickname=?");
        identity.bind(1, userId); identity.bind(2, serverName); identity.bind(3, address.caseMapping_);
        identity.bind(4, address.foldedNickname_);
        if(!identity.executeStep()) throw std::runtime_error("Peer identity unavailable");
        return {requireConversationInTransaction(userId, serverName, identity.getColumn(0).getInt64(), ConversationKind::Peer), created};
    }

    std::pair<ConversationRecord, int64_t> ArchiveDB::insertPeerMessage(const std::string &userId,
        const std::string &serverName, const PeerAddress &address, const LogLine &line)
    {
        if((line.logType_ != LogLine::PRIVMSG && line.logType_ != LogLine::NOTICE) || line.mention_)
            throw std::invalid_argument("Invalid private message metadata");
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_, SQLite::TransactionBehavior::IMMEDIATE);
        auto [record, created] = ensurePeerInTransaction(userId, serverName, address);
        const auto message = insertLogInTransaction(record.id_, line);
        if(!message) throw std::runtime_error("Private message insertion failed");
        transaction.commit();
        if(created || (line.incoming_ && line.logType_ == LogLine::PRIVMSG)) ++unreadRevision_;
        return {std::move(record), *message};
    }

    ChannelCatalog ArchiveDB::loadChannels(const std::string &userId, const std::string &serverName)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        ChannelCatalog catalog;
        SQLite::Statement server(db_, "SELECT initialChannel FROM ServerProfile WHERE userId = ? AND serverName = ?");
        server.bind(1, userId); server.bind(2, serverName);
        if(!server.executeStep()) throw std::invalid_argument("Server profile not found");
        catalog.initialChannel_ = server.getColumn(0).getString();
        SQLite::Statement channels(db_, "SELECT c.idx, c.target, m.desiredMembership, c.readPosition"
            " FROM Conversation c JOIN ChannelMembership m ON m.conversationId = c.idx"
            " WHERE c.userId = ? AND c.serverName = ? AND c.kind = 'channel' ORDER BY c.idx");
        channels.bind(1, userId); channels.bind(2, serverName);
        while(channels.executeStep())
            catalog.channels_.push_back({channels.getColumn(0).getInt64(), channels.getColumn(1).getString(),
                channels.getColumn(2).getInt() != 0, channels.getColumn(3).getInt64()});
        transaction.commit();
        return catalog;
    }


    ChannelRecord ArchiveDB::selectChannel(const std::string &userId, const std::string &serverName,
        const std::string &channel, const std::string &key)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_, SQLite::TransactionBehavior::IMMEDIATE);
        SQLite::Statement create(db_, "INSERT INTO Conversation(userId, serverName, kind, target)"
            " VALUES(?, ?, 'channel', ?) ON CONFLICT(userId, serverName, target) WHERE kind = 'channel' DO NOTHING");
        create.bind(1, userId); create.bind(2, serverName); create.bind(3, channel);
        const bool created = create.exec() == 1;
        SQLite::Statement target(db_, "SELECT idx FROM Conversation WHERE userId = ? AND serverName = ?"
            " AND kind = 'channel' AND target = ?");
        target.bind(1, userId); target.bind(2, serverName); target.bind(3, channel);
        if(!target.executeStep()) throw std::runtime_error("Channel creation failed");
        const auto id = target.getColumn(0).getInt64();
        SQLite::Statement membership(db_, "INSERT INTO ChannelMembership(conversationId, desiredMembership) VALUES(?, 1)"
            " ON CONFLICT(conversationId) DO UPDATE SET desiredMembership = 1");
        membership.bind(1, id); membership.exec();
        const auto saved = requireConversationInTransaction(userId, serverName, id, ConversationKind::Channel);
        if(key.empty())
        {
            SQLite::Statement erase(db_, "DELETE FROM ChannelKey WHERE conversationId = ?");
            erase.bind(1, id); erase.exec();
        }
        else
        {
            SQLite::Statement save(db_, "INSERT INTO ChannelKey(conversationId, key) VALUES(?, ?)"
                " ON CONFLICT(conversationId) DO UPDATE SET key = excluded.key");
            save.bind(1, id); save.bind(2, key); save.exec();
        }
        transaction.commit();
        if(created) ++unreadRevision_;
        return {id, saved.target_, true, saved.readPosition_};
    }


    ChannelRecord ArchiveDB::deselectChannel(const std::string &userId, const std::string &serverName, int64_t conversationId,
        const std::deque<CollectionTransition> &pending)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_, SQLite::TransactionBehavior::IMMEDIATE);
        const auto saved = requireConversationInTransaction(userId, serverName, conversationId, ConversationKind::Channel);
        for(const auto &transition : pending) updateCollectionInTransaction(conversationId, transition);
        const auto now = std::chrono::system_clock::now();
        updateCollectionInTransaction(conversationId, {false, now, std::nullopt, now, true});
        SQLite::Statement update(db_, "UPDATE ChannelMembership SET desiredMembership = 0 WHERE conversationId = ?");
        update.bind(1, conversationId); update.exec();
        SQLite::Statement erase(db_, "DELETE FROM ChannelKey WHERE conversationId = ?");
        erase.bind(1, conversationId); erase.exec();
        transaction.commit();
        return {conversationId, saved.target_, false, saved.readPosition_};
    }


    std::map<std::string, std::string> ArchiveDB::channelKeys(const std::string &userId, const std::string &serverName)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        SQLite::Statement query(db_, "SELECT c.target, k.key FROM Conversation c"
            " JOIN ChannelMembership m ON m.conversationId = c.idx JOIN ChannelKey k ON k.conversationId = c.idx"
            " WHERE c.userId = ? AND c.serverName = ? AND c.kind = 'channel' AND m.desiredMembership = 1");
        query.bind(1, userId); query.bind(2, serverName);
        std::map<std::string, std::string> keys;
        while(query.executeStep()) keys.emplace(query.getColumn(0).getString(), query.getColumn(1).getString());
        transaction.commit();
        return keys;
    }


    std::vector<ConversationUnread> ArchiveDB::readUnreadCounts(const std::string &userId,
        const std::optional<std::string> &serverName, std::optional<int64_t> conversationId)
    {
        SQLite::Statement query(db_, "SELECT c.idx, c.readPosition, (SELECT COUNT(*) FROM Log l"
            " WHERE l.conversationId = c.idx AND l.idx > c.readPosition AND l.logType = 5 AND l.incoming = 1"
            " AND NOT EXISTS (SELECT 1 FROM OutgoingSubmission o WHERE o.conversationId = l.conversationId AND o.archiveId = l.idx))"
            " FROM Conversation c WHERE c.userId = ?" + std::string(serverName ? " AND c.serverName = ?" : "") +
            std::string(conversationId ? " AND c.idx = ?" : "") + " ORDER BY c.idx");
        query.bind(1, userId);
        int next = 2;
        if(serverName) query.bind(next++, *serverName);
        if(conversationId) query.bind(next, *conversationId);
        std::vector<ConversationUnread> result;
        while(query.executeStep())
            result.push_back({query.getColumn(0).getInt64(), query.getColumn(1).getInt64(), query.getColumn(2).getInt64()});
        return result;
    }


    UnreadSnapshot ArchiveDB::unreadCounts(const std::string &userId)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        UnreadSnapshot result{unreadRevision_, readUnreadCounts(userId, std::nullopt)};
        transaction.commit();
        return result;
    }

    MentionSnapshot ArchiveDB::unreadMentions(const std::string &userId, size_t count, std::optional<int64_t> beforeId)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        auto result = readUnreadMentions(userId, count, beforeId);
        transaction.commit();
        return result;
    }

    AccountUnreadSnapshot ArchiveDB::unreadState(const std::string &userId, size_t count, std::optional<int64_t> beforeId)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        AccountUnreadSnapshot snapshot{{unreadRevision_, readUnreadCounts(userId, std::nullopt)},
            readUnreadMentions(userId, count, beforeId)};
        SQLite::Statement boundary(db_, "SELECT COALESCE(MAX(l.idx), 0) FROM Log l JOIN Conversation c ON c.idx = l.conversationId"
            " WHERE c.userId = ? AND c.kind = 'channel'");
        boundary.bind(1, userId); boundary.executeStep(); snapshot.mentionThrough_ = boundary.getColumn(0).getInt64();
        snapshot.catalog_ = readConversationCatalog(userId);
        transaction.commit();
        return snapshot;
    }

    MentionChanges ArchiveDB::mentionChanges(const std::string &userId, size_t count, std::optional<int64_t> afterId)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        MentionChanges changes;
        SQLite::Statement boundary(db_, "SELECT COALESCE(MAX(l.idx), 0) FROM Log l JOIN Conversation c ON c.idx = l.conversationId"
            " WHERE c.userId = ? AND c.kind = 'channel'");
        boundary.bind(1, userId); boundary.executeStep(); changes.through_ = boundary.getColumn(0).getInt64();
        if(afterId && count)
        {
            count = std::min(count, size_t(100));
            SQLite::Statement query(db_, "SELECT message.idx, saved.idx, saved.serverName, saved.target,"
                " message.nickname, message.message FROM Log message JOIN Conversation saved"
                " ON saved.idx = message.conversationId"
                " JOIN ServerProfile profile ON profile.userId = saved.userId AND profile.serverName = saved.serverName"
                " WHERE saved.userId = ? AND saved.kind = 'channel' AND message.mention = 1 AND message.incoming = 1 AND message.logType = 5"
                " AND message.idx > ?"
                " AND NOT EXISTS (SELECT 1 FROM OutgoingSubmission outgoing WHERE outgoing.conversationId = message.conversationId"
                " AND outgoing.archiveId = message.idx)"
                " ORDER BY message.idx LIMIT ?");
            query.bind(1, userId); query.bind(2, *afterId); query.bind(3, static_cast<int64_t>(count + 1));
            while(query.executeStep())
            {
                if(changes.mentions_.size() == count) { changes.more_ = true; break; }
                changes.mentions_.push_back({query.getColumn(0).getInt64(), query.getColumn(1).getInt64(),
                    query.getColumn(2).getString(), query.getColumn(3).getString(), query.getColumn(4).getString(),
                    query.getColumn(5).getString()});
            }
            if(changes.more_) changes.through_ = changes.mentions_.back().id_;
        }
        transaction.commit();
        return changes;
    }

    MentionSnapshot ArchiveDB::readUnreadMentions(const std::string &userId, size_t count, std::optional<int64_t> beforeId)
    {
        MentionSnapshot snapshot;
        snapshot.revision_ = unreadRevision_;
        count = std::min(count, size_t(100));
        if(count == 0 || (beforeId && *beforeId <= 0)) return snapshot;
        SQLite::Statement query(db_, "SELECT message.idx, saved.idx, saved.serverName,"
            " saved.target, message.nickname, message.message FROM Log message"
            " JOIN Conversation saved ON saved.idx = message.conversationId"
            " JOIN ServerProfile profile ON profile.userId = saved.userId AND profile.serverName = saved.serverName"
            " WHERE saved.userId = ? AND saved.kind = 'channel' AND message.mention = 1 AND message.incoming = 1 AND message.logType = 5"
            " AND message.idx > saved.readPosition"
            " AND NOT EXISTS (SELECT 1 FROM OutgoingSubmission outgoing WHERE outgoing.conversationId = message.conversationId"
            " AND outgoing.archiveId = message.idx)" +
            std::string(beforeId ? " AND message.idx < ?" : "") + " ORDER BY message.idx DESC LIMIT ?");
        query.bind(1, userId);
        int next = 2;
        if(beforeId) query.bind(next++, *beforeId);
        query.bind(next, static_cast<int64_t>(count + 1));
        while(query.executeStep())
        {
            if(snapshot.mentions_.size() == count) { snapshot.more_ = true; break; }
            snapshot.mentions_.push_back({query.getColumn(0).getInt64(), query.getColumn(1).getInt64(),
                query.getColumn(2).getString(), query.getColumn(3).getString(), query.getColumn(4).getString(),
                query.getColumn(5).getString()});
        }
        return snapshot;
    }


    std::optional<UnreadSnapshot> ArchiveDB::acknowledgeRead(const std::string &userId, const std::string &serverName,
        int64_t conversationId, int64_t displayedId, bool &advanced)
    {
        advanced = false;
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_, SQLite::TransactionBehavior::IMMEDIATE);
        auto current = resolveConversationInTransaction(userId, serverName, conversationId);
        if(!current || displayedId <= 0) return std::nullopt;
        SQLite::Statement update(db_, "UPDATE Conversation SET readPosition = MAX(readPosition, ?)"
            " WHERE idx = ? AND EXISTS (SELECT 1 FROM Log WHERE conversationId = ? AND idx = ? AND logType = 5)");
        update.bind(1, displayedId); update.bind(2, conversationId); update.bind(3, conversationId); update.bind(4, displayedId);
        if(update.exec() != 1) return std::nullopt;
        auto counts = readUnreadCounts(userId, serverName, conversationId);
        transaction.commit();
        advanced = current->readPosition_ < displayedId;
        if(advanced) ++unreadRevision_;
        return UnreadSnapshot{unreadRevision_, std::move(counts)};
    }


    std::vector<LogLine> ArchiveDB::fetchLogs(const std::string &userId, const std::string &serverName, int64_t conversationId,
        std::chrono::system_clock::time_point begin, std::chrono::system_clock::time_point end)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        if(begin >= end || !resolveConversationInTransaction(userId, serverName, conversationId)) return {};
        SQLite::Statement query(db_, "SELECT idx, logTime, nickname, logType, message, incoming, mention FROM Log"
            " WHERE conversationId = ? AND logTime >= ? AND logTime < ? ORDER BY idx");
        query.bind(1, conversationId); query.bind(2, std::chrono::system_clock::to_time_t(begin));
        query.bind(3, std::chrono::system_clock::to_time_t(end));
        auto result = fetchLogs(query);
        transaction.commit();
        return result;
    }


    std::optional<Submission> ArchiveDB::readSubmission(int64_t conversationId, const std::string &id)
    {
        SQLite::Statement query(db_, "SELECT text, state, nickname, archiveId, error FROM OutgoingSubmission"
            " WHERE conversationId = ? AND submissionId = ?");
        query.bind(1, conversationId); query.bind(2, id);
        if(!query.executeStep()) return std::nullopt;
        return Submission{id, query.getColumn(0).getString(), static_cast<Submission::State>(query.getColumn(1).getInt()),
            query.getColumn(2).getString(), query.isColumnNull(3) ? std::nullopt : std::optional(query.getColumn(3).getInt64()),
            query.getColumn(4).getString()};
    }


    std::optional<Submission> ArchiveDB::submission(const std::string &userId, const std::string &serverName,
        int64_t conversationId, const std::string &id)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        if(!resolveConversationInTransaction(userId, serverName, conversationId)) return std::nullopt;
        auto result = readSubmission(conversationId, id);
        transaction.commit();
        return result;
    }


    SubmissionReservation ArchiveDB::reserveSubmission(const std::string &userId, const std::string &serverName,
        int64_t conversationId, const std::string &id, const std::string &text)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_, SQLite::TransactionBehavior::IMMEDIATE);
        requireConversationInTransaction(userId, serverName, conversationId);
        if(auto existing = readSubmission(conversationId, id))
        {
            transaction.commit();
            return {*existing, false, existing->text_ != text};
        }
        SQLite::Statement insert(db_, "INSERT INTO OutgoingSubmission"
            " (conversationId, submissionId, text, state) VALUES (?, ?, ?, 0)");
        insert.bind(1, conversationId); insert.bind(2, id); insert.bind(3, text);
        if(insert.exec() != 1) throw std::runtime_error("Submission reservation failed");
        transaction.commit();
        return {Submission{id, text}, true, false};
    }


    std::vector<Submission> ArchiveDB::recentSubmissions(const std::string &userId, const std::string &serverName,
        int64_t conversationId)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        if(!resolveConversationInTransaction(userId, serverName, conversationId)) return {};
        SQLite::Statement query(db_, "SELECT submissionId, text, state, nickname, archiveId, error FROM OutgoingSubmission"
            " WHERE conversationId = ? AND (state != 1 OR error != '') ORDER BY rowid DESC LIMIT 100");
        query.bind(1, conversationId);
        std::vector<Submission> result;
        while(query.executeStep())
            result.push_back({query.getColumn(0).getString(), query.getColumn(1).getString(),
                static_cast<Submission::State>(query.getColumn(2).getInt()), query.getColumn(3).getString(),
                query.isColumnNull(4) ? std::nullopt : std::optional(query.getColumn(4).getInt64()), query.getColumn(5).getString()});
        transaction.commit();
        return result;
    }


    void ArchiveDB::recoverSubmissions(const std::string &userId)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_, SQLite::TransactionBehavior::IMMEDIATE);
        SQLite::Statement recover(db_, "UPDATE OutgoingSubmission SET state = ?, error = 'Send outcome unknown'"
            " WHERE conversationId IN (SELECT idx FROM Conversation WHERE userId = ?) AND state IN (0, 4)");
        recover.bind(1, Submission::Unknown); recover.bind(2, userId); recover.exec();
        SQLite::Statement discard(db_, "DELETE FROM OutgoingEcho"
            " WHERE conversationId IN (SELECT idx FROM Conversation WHERE userId = ?)");
        discard.bind(1, userId); discard.exec();
        transaction.commit();
    }


    std::optional<int64_t> ArchiveDB::finishSubmission(const std::string &userId, const std::string &serverName,
        int64_t conversationId, const std::string &id, Submission::State state, const std::string &nickname, const std::string &error)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_, SQLite::TransactionBehavior::IMMEDIATE);
        requireConversationInTransaction(userId, serverName, conversationId);
        auto result = finishSubmissionInTransaction(conversationId, id, state, nickname, error);
        transaction.commit();
        return result;
    }

    std::optional<int64_t> ArchiveDB::finishSubmissionInTransaction(int64_t conversationId, const std::string &id, Submission::State state, const std::string &nickname,
        const std::string &error, bool echo)
    {
        auto existing = readSubmission(conversationId, id);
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
            LogLine message{std::chrono::system_clock::now(), nickname, LogLine::PRIVMSG, existing->text_};
            message.incoming_ = false;
            archiveId = insertLogInTransaction(conversationId, message);
            if(!archiveId) throw std::runtime_error("Outgoing archive insertion failed");
            inserted = true;
        }
        SQLite::Statement update(db_, "UPDATE OutgoingSubmission SET state = ?, nickname = ?, archiveId = ?, error = ?"
            " WHERE conversationId = ? AND submissionId = ?");
        update.bind(1, state); update.bind(2, nickname);
        if(archiveId) update.bind(3, *archiveId); else update.bind(3);
        update.bind(4, error); update.bind(5, conversationId); update.bind(6, id);
        if(update.exec() != 1) throw std::runtime_error("Submission result update failed");
        if(state == Submission::Failed)
        {
            // A rejected attempt cannot consume the echo of a later intentional retry with identical text.
            SQLite::Statement discard(db_, "DELETE FROM OutgoingEcho"
                " WHERE conversationId = ? AND submissionId = ?");
            discard.bind(1, conversationId); discard.bind(2, id);
            discard.exec();
        }
        return inserted ? archiveId : std::nullopt;
    }


    void ArchiveDB::prepareSubmissionEcho(const std::string &userId, const std::string &serverName, int64_t conversationId,
        const std::string &id, const std::string &attempt, int64_t order, const std::string &nickname)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_, SQLite::TransactionBehavior::IMMEDIATE);
        requireConversationInTransaction(userId, serverName, conversationId);
        auto submission = readSubmission(conversationId, id);
        if(!submission || submission->state_ != Submission::Pending || attempt.empty())
            throw std::runtime_error("Submission is no longer pending or attempt is unavailable");
        SQLite::Statement bindAttempt(db_, "UPDATE OutgoingSubmission SET echoAttempt = ?, echoMatched = 0"
            " WHERE conversationId = ? AND submissionId = ? AND state = 0");
        bindAttempt.bind(1, attempt); bindAttempt.bind(2, conversationId); bindAttempt.bind(3, id);
        if(bindAttempt.exec() != 1) throw std::runtime_error("Echo attempt binding failed");
        SQLite::Statement insert(db_, "INSERT INTO OutgoingEcho"
            " (conversationId, attempt, sendOrder, submissionId, nickname, text) VALUES (?, ?, ?, ?, ?, ?)");
        insert.bind(1, conversationId); insert.bind(2, attempt); insert.bind(3, order);
        insert.bind(4, id); insert.bind(5, nickname); insert.bind(6, submission->text_);
        if(insert.exec() != 1) throw std::runtime_error("Outgoing echo preparation failed");
        transaction.commit();
    }



    EchoMatch ArchiveDB::reconcileEcho(const std::string &userId, const std::string &serverName, int64_t conversationId,
        const std::string &attempt, const std::string &text, const SubmissionEchoLabel &label)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_, SQLite::TransactionBehavior::IMMEDIATE);
        requireConversationInTransaction(userId, serverName, conversationId);
        // A present but unrelated/malformed label must never fall back to payload-only FIFO matching.
        if(label.present_ && (label.attempt_ != attempt || label.conversationId_ != conversationId ||
            !Submission::validId(label.submissionId_))) return {};
        SQLite::Statement query(db_, "SELECT sendOrder, submissionId, nickname FROM OutgoingEcho"
            " WHERE conversationId = ? AND attempt = ?" +
            std::string(label.present_ ? " AND submissionId = ?" : " AND text = ?") + " ORDER BY sendOrder LIMIT 1");
        query.bind(1, conversationId); query.bind(2, attempt);
        query.bind(3, label.present_ ? label.submissionId_ : text);
        if(!query.executeStep())
        {
            if(!label.present_) return {};
            // Preserve consumed-label evidence on the attempt's existing reservation, not on message text.
            SQLite::Statement seen(db_, "SELECT s.submissionId FROM OutgoingSubmission s"
                " JOIN Log l ON l.conversationId = s.conversationId AND l.idx = s.archiveId"
                " WHERE s.conversationId = ? AND s.submissionId = ? AND s.echoAttempt = ?"
                " AND s.echoMatched = 1 AND s.archiveId IS NOT NULL AND l.logType = 5");
            seen.bind(1, conversationId); seen.bind(2, label.submissionId_); seen.bind(3, attempt);
            if(!seen.executeStep()) return {};
            transaction.commit();
            return {true, std::nullopt, label.submissionId_, true};
        }
        const auto order = query.getColumn(0).getInt64();
        const auto id = query.getColumn(1).getString(), nickname = query.getColumn(2).getString();
        auto submission = readSubmission(conversationId, id);
        if(!submission || (!label.present_ && submission->text_ != text) || submission->state_ == Submission::Failed) return {};
        const auto insertedId = finishSubmissionInTransaction(conversationId, id, Submission::Sent, nickname, "", true);
        SQLite::Statement matched(db_, "UPDATE OutgoingSubmission SET echoMatched = 1"
            " WHERE conversationId = ? AND submissionId = ? AND echoAttempt = ? AND archiveId IS NOT NULL");
        matched.bind(1, conversationId); matched.bind(2, id); matched.bind(3, attempt);
        if(matched.exec() != 1) throw std::runtime_error("Consumed echo evidence could not be recorded");
        SQLite::Statement consume(db_, "DELETE FROM OutgoingEcho WHERE conversationId = ? AND attempt = ? AND sendOrder = ?");
        consume.bind(1, conversationId); consume.bind(2, attempt); consume.bind(3, order);
        if(consume.exec() != 1) throw std::runtime_error("Outgoing echo consumption failed");
        transaction.commit();
        return {true, insertedId, id};
    }


    void ArchiveDB::discardSubmissionEchoes(const std::string &userId, const std::string &serverName)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_, SQLite::TransactionBehavior::IMMEDIATE);
        SQLite::Statement discard(db_, "DELETE FROM OutgoingEcho"
            " WHERE conversationId IN (SELECT idx FROM Conversation WHERE userId = ? AND serverName = ?)");
        discard.bind(1, userId); discard.bind(2, serverName); discard.exec();
        transaction.commit();
    }


    std::vector<LogLine> ArchiveDB::fetchLogs(const std::string &userId, const std::string &serverName, int64_t conversationId,
        std::chrono::system_clock::time_point end, size_t count, bool includeEnd, bool messagesOnly)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        if(!count || !resolveConversationInTransaction(userId, serverName, conversationId)) return {};
        SQLite::Statement query(db_, "SELECT idx, logTime, nickname, logType, message, incoming, mention FROM Log"
            " WHERE conversationId = ? AND logTime < ? AND (? = 0 OR logType = 5) ORDER BY idx DESC LIMIT ?");
        query.bind(1, conversationId); query.bind(2, std::chrono::system_clock::to_time_t(end) + (includeEnd ? 1 : 0));
        query.bind(3, static_cast<int>(messagesOnly)); query.bind(4, static_cast<int64_t>(count));
        auto result = fetchLogs(query);
        std::reverse(result.begin(), result.end());
        transaction.commit();
        return result;
    }


    std::vector<LogLine> ArchiveDB::fetchMessages(const std::string &userId, const std::string &serverName,
        int64_t conversationId, size_t count, std::optional<int64_t> beforeId, std::optional<int64_t> afterId, HistoryView view)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        if(!resolveConversationInTransaction(userId, serverName, conversationId)) return {};
        auto result = fetchMessagesInTransaction(conversationId, count, beforeId, afterId, view);
        transaction.commit();
        return result;
    }


    std::optional<std::vector<LogLine>> ArchiveDB::fetchMessageContext(const std::string &userId, const std::string &serverName,
        int64_t conversationId, int64_t messageId, size_t beforeCount, size_t afterCount, HistoryView view)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        if(messageId <= 0 || !resolveConversationInTransaction(userId, serverName, conversationId)) return std::nullopt;
        auto target = fetchMessagesInTransaction(conversationId, 1, std::nullopt, std::nullopt, view, messageId);
        if(target.empty()) return std::nullopt;
        auto result = fetchMessagesInTransaction(conversationId, std::min(beforeCount, size_t(100)), messageId, std::nullopt, view);
        result.push_back(std::move(target.front()));
        auto later = fetchMessagesInTransaction(conversationId, std::min(afterCount, size_t(100)), std::nullopt, messageId, view);
        for(auto &line : later) result.push_back(std::move(line));
        transaction.commit();
        return result;
    }


    std::vector<LogLine> ArchiveDB::fetchMessagesInTransaction(int64_t conversationId, size_t count,
        std::optional<int64_t> beforeId, std::optional<int64_t> afterId, HistoryView view, std::optional<int64_t> messageId)
    {
        if(!count || (beforeId && *beforeId <= 0)) return {};
        if(beforeId && afterId) throw std::invalid_argument("Ambiguous message page");
        SQLite::Statement query(db_, "SELECT l.idx, l.logTime, l.nickname, l.logType, l.message, l.incoming, l.mention,"
            " o.submissionId, o.state AS sendState, o.error AS sendError FROM Log l"
            " LEFT JOIN OutgoingSubmission o ON o.conversationId = l.conversationId AND o.archiveId = l.idx"
            " WHERE l.conversationId = @conversation AND " +
            std::string(view == HistoryView::MessagesAndNotices ? "l.logType IN (4,5)" : "l.logType = 5") +
            std::string(messageId ? " AND l.idx = @message" : "") +
            std::string(beforeId ? " AND l.idx < @before" : "") +
            std::string(afterId ? " AND l.idx > @after ORDER BY l.idx ASC" : " ORDER BY l.idx DESC") + " LIMIT @count");
        query.bind("@conversation", conversationId); query.bind("@count", static_cast<int64_t>(count));
        if(messageId) query.bind("@message", *messageId);
        if(beforeId) query.bind("@before", *beforeId);
        if(afterId) query.bind("@after", *afterId);
        std::vector<LogLine> result;
        while(query.executeStep())
        {
            LogLine line{std::chrono::system_clock::from_time_t(query.getColumn("logTime").getInt64()),
                query.getColumn("nickname").getString(), static_cast<LogLine::LogType>(query.getColumn("logType").getInt()),
                query.getColumn("message").getString(), query.getColumn("idx").getInt64()};
            line.incoming_ = query.getColumn("incoming").getInt() != 0;
            line.mention_ = query.getColumn("mention").getInt() != 0;
            if(!query.isColumnNull("sendState"))
            {
                line.submissionId_ = query.getColumn("submissionId").getString();
                line.sendState_ = static_cast<Submission::State>(query.getColumn("sendState").getInt());
                line.sendError_ = query.getColumn("sendError").getString();
            }
            result.push_back(std::move(line));
        }
        if(!afterId) std::reverse(result.begin(), result.end());
        return result;
    }


    SubmissionChanges ArchiveDB::submissionChanges(const std::string &userId, const std::string &serverName,
        int64_t conversationId, int64_t after, size_t count)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        requireConversationInTransaction(userId, serverName, conversationId);
        SubmissionChanges changes;
        SQLite::Statement high(db_, "SELECT COALESCE(MAX(revision), 0) FROM SubmissionChange WHERE conversationId = ?");
        high.bind(1, conversationId); high.executeStep(); changes.revision_ = high.getColumn(0).getInt64();
        if(!count) { transaction.commit(); return changes; }
        SQLite::Statement query(db_, "SELECT o.submissionId, o.text, o.state, o.nickname, o.archiveId, o.error, c.revision"
            " FROM SubmissionChange c JOIN OutgoingSubmission o ON o.conversationId = c.conversationId AND o.submissionId = c.submissionId"
            " WHERE c.conversationId = ? AND c.revision > ? ORDER BY c.revision LIMIT ?");
        query.bind(1, conversationId); query.bind(2, after); query.bind(3, static_cast<int64_t>(count + 1));
        int64_t last = after;
        while(query.executeStep())
        {
            if(changes.submissions_.size() == count) { changes.more_ = true; break; }
            changes.submissions_.push_back({query.getColumn(0).getString(), query.getColumn(1).getString(),
                static_cast<Submission::State>(query.getColumn(2).getInt()), query.getColumn(3).getString(),
                query.isColumnNull(4) ? std::nullopt : std::optional(query.getColumn(4).getInt64()), query.getColumn(5).getString()});
            last = query.getColumn(6).getInt64();
        }
        if(changes.more_) changes.revision_ = last;
        transaction.commit();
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
            logs.back().incoming_ = query.getColumn("incoming").getInt() != 0;
            logs.back().mention_ = query.getColumn("mention").getInt() != 0;
        }

        return logs;
    }


    std::optional<int64_t> ArchiveDB::insertLog(const std::string &userId, const std::string &serverName,
        int64_t conversationId, const LogLine &logLine)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_, SQLite::TransactionBehavior::IMMEDIATE);
        requireConversationInTransaction(userId, serverName, conversationId);
        auto id = insertLogInTransaction(conversationId, logLine);
        transaction.commit();
        if(id && logLine.incoming_ && logLine.logType_ == LogLine::PRIVMSG) ++unreadRevision_;
        return id;
    }


    std::optional<int64_t> ArchiveDB::insertLogInTransaction(int64_t conversationId, const LogLine &logLine)
    {
        const auto epoch = std::chrono::system_clock::to_time_t(logLine.time_);
        SQLite::Statement query(db_, "INSERT INTO Log"
            " (conversationId, logTime, nickname, logType, message, incoming, mention) VALUES (?, ?, ?, ?, ?, ?, ?)");
        query.bind(1, conversationId); query.bind(2, epoch); query.bind(3, logLine.nickname_);
        query.bind(4, logLine.logType_); query.bind(5, logLine.message_); query.bind(6, static_cast<int>(logLine.incoming_));
        query.bind(7, static_cast<int>(logLine.incoming_ && logLine.logType_ == LogLine::PRIVMSG && logLine.mention_));
        if(query.exec() != 1) throw std::runtime_error("Message insertion failed");
        const auto id = db_.getLastInsertRowid();
        if(logLine.logType_ == LogLine::NOTICE) return id;
        SQLite::Statement activity(db_, "UPDATE CollectionState SET lastActivityTime = ? WHERE conversationId = ? AND state = ?");
        activity.bind(1, epoch); activity.bind(2, conversationId); activity.bind(3, CollectionInfo::Collecting); activity.exec();
        return id;
    }


    void ArchiveDB::updateCollection(const std::string &userId, const std::string &serverName,
        int64_t conversationId, const CollectionTransition &transition)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_, SQLite::TransactionBehavior::IMMEDIATE);
        requireConversationInTransaction(userId, serverName, conversationId, ConversationKind::Channel);
        updateCollectionInTransaction(conversationId, transition);
        transaction.commit();
    }

    void ArchiveDB::updateCollectionInTransaction(int64_t conversationId, const CollectionTransition &transition)
    {
        const auto now = std::chrono::system_clock::to_time_t(transition.observedAt_);
        const auto active = transition.active_;
        auto bindKey = [&](SQLite::Statement &query)
        {
            query.bind("@conversation", conversationId);
        };
        SQLite::Statement initialize(db_, "INSERT INTO CollectionState"
            " (conversationId, state, lastActivityTime) VALUES (@conversation, 0, @now) ON CONFLICT(conversationId) DO NOTHING");
        bindKey(initialize);
        initialize.bind("@now", now);
        initialize.exec();
        SQLite::Statement current(db_, "SELECT state, lastActivityTime FROM CollectionState"
            " WHERE conversationId = @conversation");
        bindKey(current);
        current.executeStep();
        const auto state = static_cast<CollectionInfo::State>(current.getColumn(0).getInt());
        const auto lastActivity = current.getColumn(1).getInt64();
        if(transition.deliberate_ || (state == CollectionInfo::Collecting && (!active || !*active)))
        {
            SQLite::Statement gap(db_, "INSERT INTO CollectionGap"
                " (conversationId, afterMessageId, stoppedAt, uncertainStart, reason, leftAt)"
                " SELECT @conversation, COALESCE(MAX(idx), 0), @stopped, @uncertain, @reason, @left FROM Log"
                " WHERE conversationId = @conversation AND logType = @messageType"
                " AND (@before IS NULL OR idx < @before)"
                " ON CONFLICT(conversationId) WHERE resumedAt IS NULL DO NOTHING");
            if(transition.firstLaterMessageId_) gap.bind("@before", *transition.firstLaterMessageId_);
            else gap.bind("@before");
            bindKey(gap);
            gap.bind("@stopped", transition.deliberate_ || active ? static_cast<int64_t>(now) : lastActivity);
            gap.bind("@uncertain", static_cast<int>(!transition.deliberate_ && !active));
            gap.bind("@reason", transition.deliberate_ ? CollectionGap::PlannedAbsence : CollectionGap::Outage);
            if(transition.deliberate_) gap.bind("@left", now);
            else gap.bind("@left");
            gap.bind("@messageType", LogLine::PRIVMSG);
            gap.exec();
        }
        if(transition.deliberate_)
        {
            // An outage that preceded the choice retains its original cause, time and message anchor.
            SQLite::Statement leave(db_, "UPDATE CollectionGap SET leftAt = COALESCE(leftAt, @now)"
                " WHERE conversationId = @conversation AND resumedAt IS NULL");
            bindKey(leave);
            leave.bind("@now", now);
            leave.exec();
        }
        if(active && *active)
        {
            SQLite::Statement resume(db_, "UPDATE CollectionGap SET resumedAt = @now"
                " WHERE conversationId = @conversation AND resumedAt IS NULL");
            bindKey(resume);
            resume.bind("@now", now);
            resume.exec();
        }
        const auto next = active && *active ? CollectionInfo::Collecting :
            transition.deliberate_ || state == CollectionInfo::Absent ? CollectionInfo::Absent :
            state == CollectionInfo::Waiting ? CollectionInfo::Waiting : CollectionInfo::Interrupted;
        SQLite::Statement update(db_, "UPDATE CollectionState SET state = @state, lastActivityTime = @now"
            " WHERE conversationId = @conversation");
        bindKey(update);
        update.bind("@state", next);
        update.bind("@now", std::chrono::system_clock::to_time_t(transition.lastActivity_));
        update.exec();
    }

    CollectionInfo ArchiveDB::collectionInfo(const std::string &userId, const std::string &serverName,
        int64_t conversationId, std::optional<int64_t> afterGapId, bool recent)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        requireConversationInTransaction(userId, serverName, conversationId, ConversationKind::Channel);
        CollectionInfo result;
        SQLite::Statement state(db_, "SELECT state FROM CollectionState WHERE conversationId = ?");
        state.bind(1, conversationId);
        if(state.executeStep()) result.state_ = static_cast<CollectionInfo::State>(state.getColumn(0).getInt());
        SQLite::Statement gaps(db_, "SELECT idx, afterMessageId, stoppedAt, resumedAt, uncertainStart, reason, leftAt FROM CollectionGap"
            " WHERE conversationId = ?" +
            std::string(afterGapId ? " AND idx >= ? ORDER BY idx LIMIT 101" : recent ? " ORDER BY idx DESC LIMIT 100" : " ORDER BY idx"));
        gaps.bind(1, conversationId);
        if(afterGapId) gaps.bind(2, *afterGapId);
        while(gaps.executeStep())
        {
            if(afterGapId && result.gaps_.size() == 100) { result.more_ = true; break; }
            result.gaps_.push_back({gaps.getColumn(0).getInt64(), gaps.getColumn(1).getInt64(),
                std::chrono::system_clock::from_time_t(gaps.getColumn(2).getInt64()),
                gaps.isColumnNull(3) ? std::nullopt : std::optional(std::chrono::system_clock::from_time_t(gaps.getColumn(3).getInt64())),
                gaps.getColumn(4).getInt() != 0, static_cast<CollectionGap::Reason>(gaps.getColumn(5).getInt()),
                gaps.isColumnNull(6) ? std::nullopt : std::optional(std::chrono::system_clock::from_time_t(gaps.getColumn(6).getInt64()))});
        }
        if(recent && !afterGapId) std::reverse(result.gaps_.begin(), result.gaps_.end());
        transaction.commit();
        return result;
    }

    const std::string UserDB::DBName = "User";

    void UserDB::checkExistingSchema()
    {
        const auto path = databasePath(DBName);
        withUserDatabaseError(path, [&path]()
        {
            if(!std::filesystem::exists(path)) return;
            checkExistingDatabase(path, createUserSchema);
        });
    }

    UserDB::UserDB()
        : db_(openUserDatabase(DBName))
    {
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
