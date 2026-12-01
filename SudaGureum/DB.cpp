#include "Common.h"

#include "DB.h"

#include "Configure.h"
#include "Log.h"
#include "Utility.h"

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
            db.exec("CREATE TABLE ChannelServer (userId TEXT NOT NULL, serverName TEXT NOT NULL,"
                "initialChannel TEXT NOT NULL, displayName TEXT NOT NULL, host TEXT NOT NULL, port INTEGER NOT NULL,"
                "encoding TEXT NOT NULL, nickname TEXT NOT NULL, tls INTEGER NOT NULL, caFile TEXT,"
                "registrationTimeoutSec INTEGER NOT NULL, desiredConnection INTEGER NOT NULL, originalProfile INTEGER NOT NULL,"
                "serverPassword TEXT NOT NULL DEFAULT '', passwordRevision TEXT NOT NULL DEFAULT '',"
                "nickServAccount TEXT NOT NULL DEFAULT '', nickServPassword TEXT NOT NULL DEFAULT '', nickServRevision TEXT NOT NULL DEFAULT '',"
                "startupCommands TEXT NOT NULL DEFAULT '',"
                "PRIMARY KEY (userId, serverName))");
            db.exec("CREATE UNIQUE INDEX OriginalServerProfile ON ChannelServer (userId) WHERE originalProfile = 1");
            db.exec("CREATE TABLE Channel (idx INTEGER PRIMARY KEY AUTOINCREMENT,"
                "userId TEXT NOT NULL, serverName TEXT NOT NULL, channel TEXT NOT NULL,"
                "desiredMembership INTEGER NOT NULL, readPosition INTEGER NOT NULL,"
                "UNIQUE (userId, serverName, channel))");
            db.exec("CREATE TABLE ChannelKey (channelId INTEGER PRIMARY KEY, key TEXT NOT NULL)");
            db.exec(
                "CREATE TABLE Log ("
                "    idx INTEGER PRIMARY KEY AUTOINCREMENT,"
                "    userId TEXT NOT NULL,"
                "    serverName TEXT NOT NULL,"
                "    channel TEXT NOT NULL,"
                "    logTime INTEGER NOT NULL,"
                "    nickname TEXT,"
                "    logType INTEGER NOT NULL,"
                "    message TEXT,"
                "    incoming INTEGER NOT NULL DEFAULT 1,"
                "    mention INTEGER NOT NULL DEFAULT 0"
                ")"
                );
            db.exec(
                "CREATE INDEX LogIndex ON Log (userId, serverName, channel, logTime DESC)"
                );
            db.exec("CREATE INDEX ChannelMessageId ON Log (userId, serverName, channel, logType, idx)");
            db.exec("CREATE UNIQUE INDEX UnreadMentionId ON Log (userId, idx) WHERE mention = 1 AND incoming = 1 AND logType = 5");
            db.exec("CREATE TABLE CollectionState ("
                "userId TEXT NOT NULL, serverName TEXT NOT NULL, channel TEXT NOT NULL,"
                "state INTEGER NOT NULL, lastActivityTime INTEGER NOT NULL,"
                "PRIMARY KEY (userId, serverName, channel))");
            db.exec("CREATE TABLE CollectionGap ("
                "idx INTEGER PRIMARY KEY AUTOINCREMENT, userId TEXT NOT NULL, serverName TEXT NOT NULL,"
                "channel TEXT NOT NULL, afterMessageId INTEGER NOT NULL, stoppedAt INTEGER NOT NULL,"
                "resumedAt INTEGER, uncertainStart INTEGER NOT NULL, reason INTEGER NOT NULL DEFAULT 0, leftAt INTEGER)");
            db.exec("CREATE INDEX ChannelGapId ON CollectionGap (userId, serverName, channel, idx)");
            db.exec("CREATE UNIQUE INDEX OpenCollectionGap ON CollectionGap"
                " (userId, serverName, channel) WHERE resumedAt IS NULL");
            db.exec("CREATE TABLE OutgoingSubmission ("
                "userId TEXT NOT NULL, serverName TEXT NOT NULL, channel TEXT NOT NULL, submissionId TEXT NOT NULL,"
                "text TEXT NOT NULL, state INTEGER NOT NULL, nickname TEXT NOT NULL DEFAULT '', archiveId INTEGER,"
                "error TEXT NOT NULL DEFAULT '', PRIMARY KEY(userId, serverName, channel, submissionId))");
            db.exec("CREATE TABLE OutgoingEcho ("
                "userId TEXT NOT NULL, serverName TEXT NOT NULL, channel TEXT NOT NULL, attempt TEXT NOT NULL,"
                "sendOrder INTEGER NOT NULL, submissionId TEXT NOT NULL, nickname TEXT NOT NULL, text TEXT NOT NULL,"
                "PRIMARY KEY(userId, serverName, channel, attempt, sendOrder))");
            db.exec("CREATE INDEX PendingOutgoingEcho ON OutgoingEcho"
                " (userId, serverName, channel, attempt, text, sendOrder)");
            db.exec("CREATE INDEX OutgoingArchive ON OutgoingSubmission (userId, serverName, channel, archiveId)");

            db.exec("CREATE TABLE SubmissionChange (revision INTEGER PRIMARY KEY AUTOINCREMENT,"
                "userId TEXT NOT NULL, serverName TEXT NOT NULL, channel TEXT NOT NULL, submissionId TEXT NOT NULL,"
                "UNIQUE(userId, serverName, channel, submissionId))");
            db.exec("CREATE INDEX ChangedSubmission ON SubmissionChange (userId, serverName, channel, revision)");
            // Revisions commit with the outcome itself and survive a browser outage or process restart.
            for(const auto &event : {std::string("INSERT"), std::string("UPDATE OF state, error, archiveId")})
                db.exec("CREATE TRIGGER Submission" + std::string(event == "INSERT" ? "Inserted" : "Updated") +
                    " AFTER " + event + " ON OutgoingSubmission BEGIN"
                    " INSERT OR REPLACE INTO SubmissionChange(userId, serverName, channel, submissionId)"
                    " VALUES(NEW.userId, NEW.serverName, NEW.channel, NEW.submissionId); END");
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
            std::set<std::string> identifiers{"new"}; // NEW qualifies columns in the submission triggers.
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
                    SQLite::Transaction transaction(db);
                    createArchiveSchema(db);
                    transaction.commit();
                    return db;
                }

                const auto schemaVersion = checkExistingDatabase(archive, createArchiveSchema);
                SQLite::Database db(archive, SQLITE_OPEN_READWRITE, 5000);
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

    ArchiveDB::ArchiveDB()
        : db_(openArchiveDatabase())
    {
    }

    UserServerInfoSet ArchiveDB::initializeServers(const std::string &userId, const UserServerInfo &seed)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        SQLite::Statement existing(db_, "SELECT 1 FROM ChannelServer WHERE userId = ? LIMIT 1");
        existing.bind(1, userId);
        if(!existing.executeStep())
        {
            if(seed.channels_.empty() || seed.nicknames_.empty())
                throw std::invalid_argument("The initial IRC profile requires a channel and nickname");
            SQLite::Statement server(db_, "INSERT INTO ChannelServer(userId, serverName, initialChannel, displayName,"
                "host, port, encoding, nickname, tls, caFile, registrationTimeoutSec, desiredConnection, originalProfile)"
                " VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 1, 1)");
            server.bind(1, userId); server.bind(2, seed.name_); server.bind(3, seed.channels_.front());
            server.bind(4, seed.displayName_); server.bind(5, seed.host_); server.bind(6, static_cast<int>(seed.port_));
            server.bind(7, seed.encoding_); server.bind(8, seed.nicknames_.front()); server.bind(9, seed.ssl_ ? 1 : 0);
            if(seed.connectionOptions_.caFile_) server.bind(10, *seed.connectionOptions_.caFile_);
            else server.bind(10);
            server.bind(11, static_cast<int64_t>(seed.connectionOptions_.registrationTimeout_.count())); server.exec();
            SQLite::Statement channel(db_, "INSERT INTO Channel(userId, serverName, channel, desiredMembership, readPosition)"
                " VALUES(?, ?, ?, 1, 0)");
            channel.bind(1, userId); channel.bind(2, seed.name_); channel.bind(3, seed.channels_.front()); channel.exec();
        }

        UserServerInfoSet profiles;
        SQLite::Statement saved(db_, "SELECT serverName, displayName, host, port, encoding, nickname, tls, caFile,"
            "registrationTimeoutSec, desiredConnection, originalProfile, serverPassword, passwordRevision, nickServAccount, nickServPassword, nickServRevision, startupCommands"
            " FROM ChannelServer WHERE userId = ? ORDER BY serverName");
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
        SQLite::Statement update(db_, "UPDATE ChannelServer SET displayName = ? WHERE userId = ? AND serverName = ?");
        update.bind(1, displayName); update.bind(2, userId); update.bind(3, serverName);
        if(update.exec() != 1) throw std::out_of_range("Server profile not found");
    }

    void ArchiveDB::setServerConnection(const std::string &userId, const std::string &serverName, bool desired)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Statement update(db_, "UPDATE ChannelServer SET desiredConnection = ? WHERE userId = ? AND serverName = ?");
        update.bind(1, static_cast<int>(desired)); update.bind(2, userId); update.bind(3, serverName);
        if(update.exec() != 1) throw std::out_of_range("Server profile not found");
    }

    void ArchiveDB::addServer(const std::string &userId, const UserServerInfo &profile)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Statement insert(db_, "INSERT INTO ChannelServer(userId, serverName, initialChannel, displayName,"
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
        SQLite::Statement update(db_, "UPDATE ChannelServer SET host = ?, port = ?, tls = ?, nickname = ?, serverPassword = ?, passwordRevision = ?,"
            " nickServAccount = ?, nickServPassword = ?, nickServRevision = ?, startupCommands = ?"
            " WHERE userId = ? AND serverName = ?");
        update.bind(1, profile.host_); update.bind(2, profile.port_); update.bind(3, static_cast<int>(profile.ssl_)); update.bind(4, profile.nicknames_.front());
        update.bind(5, profile.connectionOptions_.serverPassword_); update.bind(6, profile.passwordRevision_);
        update.bind(7, profile.connectionOptions_.nickServ_.account); update.bind(8, profile.connectionOptions_.nickServ_.password);
        update.bind(9, profile.nickServRevision_); update.bind(10, profile.connectionOptions_.startupCommands_.text());
        update.bind(11, userId); update.bind(12, profile.name_);
        if(update.exec() != 1) throw std::out_of_range("Server profile not found");
    }

    ChannelCatalog ArchiveDB::loadChannels(const std::string &userId, const std::string &serverName)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        ChannelCatalog catalog;
        SQLite::Statement server(db_, "SELECT initialChannel FROM ChannelServer WHERE userId = ? AND serverName = ?");
        server.bind(1, userId); server.bind(2, serverName);
        if(!server.executeStep()) throw std::invalid_argument("Server profile not found");
        catalog.initialChannel_ = server.getColumn(0).getString();
        SQLite::Statement channels(db_, "SELECT idx, channel, desiredMembership, readPosition FROM Channel"
            " WHERE userId = ? AND serverName = ? ORDER BY idx");
        channels.bind(1, userId); channels.bind(2, serverName);
        while(channels.executeStep())
            catalog.channels_.push_back({channels.getColumn(0).getInt64(), channels.getColumn(1).getString(),
                channels.getColumn(2).getInt() != 0, channels.getColumn(3).getInt64()});
        transaction.commit();
        return catalog;
    }

    ChannelRecord ArchiveDB::selectChannel(const std::string &userId, const std::string &serverName, const std::string &channel,
        const std::string &key)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        SQLite::Statement select(db_, "SELECT idx, readPosition FROM Channel WHERE userId = ? AND serverName = ? AND channel = ?");
        select.bind(1, userId); select.bind(2, serverName); select.bind(3, channel);
        ChannelRecord record{0, channel, true, 0};
        bool created = false;
        if(select.executeStep())
        {
            record.id_ = select.getColumn(0).getInt64();
            record.readPosition_ = select.getColumn(1).getInt64();
            SQLite::Statement update(db_, "UPDATE Channel SET desiredMembership = 1 WHERE idx = ? AND userId = ? AND serverName = ?");
            update.bind(1, record.id_); update.bind(2, userId); update.bind(3, serverName); update.exec();
        }
        else
        {
            SQLite::Statement insert(db_, "INSERT INTO Channel(userId, serverName, channel, desiredMembership, readPosition) VALUES(?, ?, ?, 1, 0)");
            insert.bind(1, userId); insert.bind(2, serverName); insert.bind(3, channel); insert.exec();
            record.id_ = db_.getLastInsertRowid();
            created = true;
        }
        if(key.empty())
        {
            SQLite::Statement erase(db_, "DELETE FROM ChannelKey WHERE channelId = ?");
            erase.bind(1, record.id_); erase.exec();
        }
        else
        {
            SQLite::Statement save(db_, "INSERT INTO ChannelKey(channelId, key) VALUES(?, ?)"
                " ON CONFLICT(channelId) DO UPDATE SET key = excluded.key");
            save.bind(1, record.id_); save.bind(2, key); save.exec();
        }
        transaction.commit();
        if(created) ++unreadRevision_;
        return record;
    }

    ChannelRecord ArchiveDB::deselectChannel(const std::string &userId, const std::string &serverName, int64_t channelId,
        const std::deque<CollectionTransition> &pending)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        SQLite::Statement select(db_, "SELECT channel, readPosition FROM Channel WHERE idx = ? AND userId = ? AND serverName = ?");
        select.bind(1, channelId); select.bind(2, userId); select.bind(3, serverName);
        if(!select.executeStep()) throw std::invalid_argument("Channel not found");
        ChannelRecord record{channelId, select.getColumn(0).getString(), false, select.getColumn(1).getInt64()};
        for(const auto &transition : pending)
            updateCollectionInTransaction(userId, serverName, record.channel_, transition);
        const auto now = std::chrono::system_clock::now();
        updateCollectionInTransaction(userId, serverName, record.channel_, {false, now, std::nullopt, now, true});
        SQLite::Statement update(db_, "UPDATE Channel SET desiredMembership = 0 WHERE idx = ? AND userId = ? AND serverName = ?");
        update.bind(1, channelId); update.bind(2, userId); update.bind(3, serverName); update.exec();
        SQLite::Statement erase(db_, "DELETE FROM ChannelKey WHERE channelId = ?");
        erase.bind(1, channelId); erase.exec();
        transaction.commit();
        return record;
    }

    std::map<std::string, std::string> ArchiveDB::channelKeys(const std::string &userId, const std::string &serverName)
    {
        std::lock_guard<std::mutex> lock(lock_);
        // Keys never enter the browser catalog, and an identity from another account or server cannot select them.
        SQLite::Statement query(db_, "SELECT Channel.channel, ChannelKey.key FROM ChannelKey"
            " JOIN Channel ON Channel.idx = ChannelKey.channelId"
            " WHERE Channel.userId = ? AND Channel.serverName = ? AND Channel.desiredMembership = 1");
        query.bind(1, userId); query.bind(2, serverName);
        std::map<std::string, std::string> keys;
        while(query.executeStep()) keys.emplace(query.getColumn(0).getString(), query.getColumn(1).getString());
        return keys;
    }

    std::vector<ChannelUnread> ArchiveDB::readUnreadCounts(const std::string &userId, const std::optional<std::string> &serverName,
        std::optional<int64_t> channelId)
    {
        SQLite::Statement query(db_, "SELECT saved.idx, saved.readPosition, (SELECT COUNT(*) FROM Log message"
            " WHERE message.userId = saved.userId AND message.serverName = saved.serverName AND message.channel = saved.channel"
            " AND message.idx > saved.readPosition AND message.logType = ? AND message.incoming = 1"
            " AND NOT EXISTS (SELECT 1 FROM OutgoingSubmission outgoing WHERE outgoing.userId = message.userId"
            " AND outgoing.serverName = message.serverName AND outgoing.channel = message.channel AND outgoing.archiveId = message.idx))"
            " FROM Channel saved WHERE saved.userId = ?" + std::string(serverName ? " AND saved.serverName = ?" : "") +
            std::string(channelId ? " AND saved.idx = ?" : "") + " ORDER BY saved.idx");
        query.bind(1, LogLine::PRIVMSG); query.bind(2, userId);
        int next = 3;
        if(serverName) query.bind(next++, *serverName);
        if(channelId) query.bind(next, *channelId);
        std::vector<ChannelUnread> counts;
        while(query.executeStep())
            counts.push_back({query.getColumn(0).getInt64(), query.getColumn(1).getInt64(), query.getColumn(2).getInt64()});
        return counts;
    }

    UnreadSnapshot ArchiveDB::unreadCounts(const std::string &userId)
    {
        std::lock_guard<std::mutex> lock(lock_);
        return {unreadRevision_, readUnreadCounts(userId, std::nullopt)};
    }

    MentionSnapshot ArchiveDB::unreadMentions(const std::string &userId, size_t count, std::optional<int64_t> beforeId)
    {
        std::lock_guard<std::mutex> lock(lock_);
        return readUnreadMentions(userId, count, beforeId);
    }

    AccountUnreadSnapshot ArchiveDB::unreadState(const std::string &userId, size_t count, std::optional<int64_t> beforeId)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        AccountUnreadSnapshot snapshot{{unreadRevision_, readUnreadCounts(userId, std::nullopt)},
            readUnreadMentions(userId, count, beforeId)};
        SQLite::Statement boundary(db_, "SELECT COALESCE(MAX(idx), 0) FROM Log WHERE userId = ?");
        boundary.bind(1, userId); boundary.executeStep(); snapshot.mentionThrough_ = boundary.getColumn(0).getInt64();
        transaction.commit();
        return snapshot;
    }

    MentionChanges ArchiveDB::mentionChanges(const std::string &userId, size_t count, std::optional<int64_t> afterId)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        MentionChanges changes;
        SQLite::Statement boundary(db_, "SELECT COALESCE(MAX(idx), 0) FROM Log WHERE userId = ?");
        boundary.bind(1, userId); boundary.executeStep(); changes.through_ = boundary.getColumn(0).getInt64();
        if(afterId && count)
        {
            count = std::min(count, size_t(100));
            SQLite::Statement query(db_, "SELECT message.idx, saved.idx, saved.serverName, saved.channel,"
                " message.nickname, message.message FROM Log message JOIN Channel saved"
                " ON saved.userId = message.userId AND saved.serverName = message.serverName AND saved.channel = message.channel"
                " JOIN ChannelServer profile ON profile.userId = saved.userId AND profile.serverName = saved.serverName"
                " WHERE message.userId = ? AND message.mention = 1 AND message.incoming = 1 AND message.logType = 5"
                " AND message.idx > ?"
                " AND NOT EXISTS (SELECT 1 FROM OutgoingSubmission outgoing WHERE outgoing.userId = message.userId"
                " AND outgoing.serverName = message.serverName AND outgoing.channel = message.channel AND outgoing.archiveId = message.idx)"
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
            " saved.channel, message.nickname, message.message FROM Log message"
            " JOIN Channel saved ON saved.userId = message.userId AND saved.serverName = message.serverName"
            " AND saved.channel = message.channel"
            " JOIN ChannelServer profile ON profile.userId = saved.userId AND profile.serverName = saved.serverName"
            " WHERE message.userId = ? AND message.mention = 1 AND message.incoming = 1 AND message.logType = 5"
            " AND message.idx > saved.readPosition"
            " AND NOT EXISTS (SELECT 1 FROM OutgoingSubmission outgoing WHERE outgoing.userId = message.userId"
            " AND outgoing.serverName = message.serverName AND outgoing.channel = message.channel AND outgoing.archiveId = message.idx)" +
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
        int64_t channelId, int64_t displayedId, bool &advanced)
    {
        advanced = false;
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        SQLite::Statement previous(db_, "SELECT readPosition FROM Channel WHERE idx = ? AND userId = ? AND serverName = ?");
        previous.bind(1, channelId); previous.bind(2, userId); previous.bind(3, serverName);
        if(!previous.executeStep()) return std::nullopt;
        const auto before = previous.getColumn(0).getInt64();
        // Validate a real displayed conversation row, rather than accepting a sparse or another channel's ID.
        SQLite::Statement update(db_, "UPDATE Channel SET readPosition = MAX(readPosition, ?)"
            " WHERE idx = ? AND userId = ? AND serverName = ? AND EXISTS (SELECT 1 FROM Log message"
            " WHERE message.idx = ? AND message.userId = Channel.userId AND message.serverName = Channel.serverName"
            " AND message.channel = Channel.channel AND message.logType = ?)");
        update.bind(1, displayedId); update.bind(2, channelId); update.bind(3, userId); update.bind(4, serverName);
        update.bind(5, displayedId); update.bind(6, LogLine::PRIVMSG);
        if(displayedId <= 0 || update.exec() != 1) return std::nullopt;
        auto result = readUnreadCounts(userId, serverName, channelId);
        transaction.commit();
        advanced = before < displayedId;
        if(advanced) ++unreadRevision_;
        return UnreadSnapshot{unreadRevision_, std::move(result)};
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
            "SELECT idx, userId, serverName, channel, logTime, nickname, logType, message, incoming, mention FROM Log"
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
            LogLine message{std::chrono::system_clock::now(), nickname, LogLine::PRIVMSG, existing->text_};
            message.incoming_ = false;
            archiveId = insertLogInTransaction(userId, serverName, channel, message);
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
        const std::string &attempt, const std::string &text, const std::string &verifiedSubmission)
    {
        std::lock_guard<std::mutex> lock(lock_);
        SQLite::Transaction transaction(db_);
        SQLite::Statement query(db_, std::string("SELECT sendOrder, submissionId, nickname FROM OutgoingEcho") +
            " WHERE userId = ? AND serverName = ? AND channel = ? AND attempt = ? AND " +
            (verifiedSubmission.empty() ? "text = ?" : "submissionId = ?") + " ORDER BY sendOrder LIMIT 1");
        query.bind(1, userId); query.bind(2, serverName); query.bind(3, channel); query.bind(4, attempt);
        query.bind(5, verifiedSubmission.empty() ? text : verifiedSubmission);
        if(!query.executeStep()) return {};
        const auto order = query.getColumn(0).getInt64();
        const auto id = query.getColumn(1).getString();
        const auto nickname = query.getColumn(2).getString();
        auto submission = readSubmission(userId, serverName, channel, id);
        if(!submission || (verifiedSubmission.empty() && submission->text_ != text) || submission->state_ == Submission::Failed) return {};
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
            "SELECT idx, userId, serverName, channel, logTime, nickname, logType, message, incoming, mention FROM Log"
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
        return fetchMessagesInTransaction(userId, serverName, channel, count, beforeId, afterId);
    }

    std::optional<std::vector<LogLine>> ArchiveDB::fetchMessageContext(const std::string &userId, const std::string &serverName,
        const std::string &channel, int64_t messageId, size_t beforeCount, size_t afterCount)
    {
        std::lock_guard<std::mutex> lock(lock_);
        if(messageId <= 0) return std::nullopt;
        SQLite::Transaction transaction(db_);
        auto target = fetchMessagesInTransaction(userId, serverName, channel, 1, std::nullopt, std::nullopt, messageId);
        if(target.empty()) return std::nullopt;
        auto context = fetchMessagesInTransaction(userId, serverName, channel, std::min(beforeCount, size_t(100)),
            messageId, std::nullopt);
        context.push_back(std::move(target.front()));
        auto following = fetchMessagesInTransaction(userId, serverName, channel, std::min(afterCount, size_t(100)),
            std::nullopt, messageId);
        for(auto &line : following) context.push_back(std::move(line));
        transaction.commit();
        return context;
    }

    std::vector<LogLine> ArchiveDB::fetchMessagesInTransaction(const std::string &userId, const std::string &serverName,
        const std::string &channel, size_t count, std::optional<int64_t> beforeId, std::optional<int64_t> afterId,
        std::optional<int64_t> messageId)
    {
        if(count == 0 || (beforeId && *beforeId <= 0))
            return {};

        SQLite::Statement query(db_,
            "SELECT Log.idx, Log.userId, Log.serverName, Log.channel, Log.logTime, Log.nickname, Log.logType, Log.message,"
            " outgoing.submissionId, outgoing.state AS sendState, outgoing.error AS sendError, Log.incoming, Log.mention FROM Log"
            " LEFT JOIN OutgoingSubmission outgoing ON outgoing.userId = Log.userId AND outgoing.serverName = Log.serverName"
            " AND outgoing.channel = Log.channel AND outgoing.archiveId = Log.idx"
            " WHERE Log.userId = @userId AND Log.serverName = @serverName AND Log.channel = @channel"
            " AND Log.logType = @messageType" + std::string(messageId ? " AND Log.idx = @messageId" : "") +
            std::string(beforeId ? " AND Log.idx < @beforeId" : "") +
            std::string(afterId ? " AND Log.idx > @afterId ORDER BY Log.idx ASC" : " ORDER BY Log.idx DESC") + " LIMIT @count");
        query.bind("@userId", userId);
        query.bind("@serverName", serverName);
        query.bind("@channel", channel);
        query.bind("@messageType", static_cast<int>(LogLine::PRIVMSG));
        query.bind("@count", static_cast<int64_t>(count));
        if(beforeId) query.bind("@beforeId", *beforeId);
        if(afterId) query.bind("@afterId", *afterId);
        if(messageId) query.bind("@messageId", *messageId);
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
            line.incoming_ = query.getColumn(11).getInt() != 0;
            line.mention_ = query.getColumn(12).getInt() != 0;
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
            logs.back().incoming_ = query.getColumn("incoming").getInt() != 0;
            logs.back().mention_ = query.getColumn("mention").getInt() != 0;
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
        if(id && logLine.incoming_ && logLine.logType_ == LogLine::PRIVMSG) ++unreadRevision_;
        return id;
    }

    std::optional<int64_t> ArchiveDB::insertLogInTransaction(const std::string &userId, const std::string &serverName,
        const std::string &channel, const LogLine &logLine)
    {
        time_t epoch = std::chrono::system_clock::to_time_t(logLine.time_);
        SQLite::Statement query(db_,
            "INSERT INTO Log (userId, serverName, channel, logTime, nickname, logType, message, incoming, mention)"
            " VALUES (@userId, @serverName, @channel, @logTime, @nickname, @logType, @message, @incoming, @mention)"
            );

        query.bind("@userId", userId);
        query.bind("@serverName", serverName);
        query.bind("@channel", channel);
        query.bind("@logTime", epoch);
        query.bind("@nickname", logLine.nickname_);
        query.bind("@logType", logLine.logType_);
        query.bind("@message", logLine.message_);
        query.bind("@incoming", logLine.incoming_ ? 1 : 0);
        query.bind("@mention", logLine.incoming_ && logLine.logType_ == LogLine::PRIVMSG && logLine.mention_ ? 1 : 0);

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
        updateCollectionInTransaction(userId, serverName, channel, transition);
        transaction.commit();
    }

    void ArchiveDB::updateCollectionInTransaction(const std::string &userId, const std::string &serverName,
        const std::string &channel, const CollectionTransition &transition)
    {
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
        if(transition.deliberate_ || (state == CollectionInfo::Collecting && (!active || !*active)))
        {
            SQLite::Statement gap(db_, "INSERT OR IGNORE INTO CollectionGap"
                " (userId, serverName, channel, afterMessageId, stoppedAt, uncertainStart, reason, leftAt)"
                " SELECT @user, @server, @channel, COALESCE(MAX(idx), 0), @stopped, @uncertain, @reason, @left FROM Log"
                " WHERE userId = @user AND serverName = @server AND channel = @channel AND logType = @messageType"
                " AND (@before IS NULL OR idx < @before)");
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
                " WHERE userId = @user AND serverName = @server AND channel = @channel AND resumedAt IS NULL");
            bindKey(leave);
            leave.bind("@now", now);
            leave.exec();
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
            transition.deliberate_ || state == CollectionInfo::Absent ? CollectionInfo::Absent :
            state == CollectionInfo::Waiting ? CollectionInfo::Waiting : CollectionInfo::Interrupted;
        SQLite::Statement update(db_, "UPDATE CollectionState SET state = @state, lastActivityTime = @now"
            " WHERE userId = @user AND serverName = @server AND channel = @channel");
        bindKey(update);
        update.bind("@state", next);
        update.bind("@now", std::chrono::system_clock::to_time_t(transition.lastActivity_));
        update.exec();
    }

    CollectionInfo ArchiveDB::collectionInfo(const std::string &userId, const std::string &serverName,
        const std::string &channel, std::optional<int64_t> afterGapId, bool recent)
    {
        std::lock_guard<std::mutex> lock(lock_);
        CollectionInfo result;
        SQLite::Statement state(db_, "SELECT state FROM CollectionState WHERE userId = ? AND serverName = ? AND channel = ?");
        state.bind(1, userId);
        state.bind(2, serverName);
        state.bind(3, channel);
        if(state.executeStep()) result.state_ = static_cast<CollectionInfo::State>(state.getColumn(0).getInt());
        SQLite::Statement gaps(db_, "SELECT idx, afterMessageId, stoppedAt, resumedAt, uncertainStart, reason, leftAt FROM CollectionGap"
            " WHERE userId = ? AND serverName = ? AND channel = ?" +
            std::string(afterGapId ? " AND idx >= ? ORDER BY idx LIMIT 101" : recent ? " ORDER BY idx DESC LIMIT 100" : " ORDER BY idx"));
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
                gaps.getColumn(4).getInt() != 0, static_cast<CollectionGap::Reason>(gaps.getColumn(5).getInt()),
                gaps.isColumnNull(6) ? std::nullopt : std::optional(std::chrono::system_clock::from_time_t(gaps.getColumn(6).getInt64()))});
        }
        if(recent && !afterGapId) std::reverse(result.gaps_.begin(), result.gaps_.end());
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
