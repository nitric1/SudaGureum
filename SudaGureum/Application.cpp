#include "Common.h"

#include "Application.h"

#include "Archive.h"
#include "Configure.h"
#include "Default.h"
#include "DB.h"
#include "IrcClient.h"
#include "Log.h"
#include "SCrypt.h"
#include "Session.h"
#include "User.h"
#include "Utility.h"
#include "HttpServer.h"
#include "WebAssets.h"
#include "WebChannelRoutes.h"
#include "WebConversation.h"
#include "WebHistoryRoutes.h"
#include "WebMentionRoutes.h"
#include "WebRequests.h"
#include "WebResponses.h"
#include "WebSendRoutes.h"
#include "WebServerRoutes.h"
#include "WebSessionRoutes.h"
#include "WebTemplates.h"
#include "WebUnreadRoutes.h"

namespace SudaGureum
{
    Application::Application()
        : daemonized_(false)
    {
    }

    namespace
    {
        std::filesystem::path webDirectory()
        {
            const auto setting = Configure::instance().get("web_path");
            if(!setting || setting->empty())
                throw std::invalid_argument("Missing or empty web_path: select the web resource directory");
            const std::filesystem::path directory = std::u8string(setting->begin(), setting->end());
            std::error_code error;
            if(!std::filesystem::is_directory(directory, error))
                throw std::runtime_error("Invalid web_path directory: " + *setting);
            return directory;
        }

        void writeTopic(rapidjson::Writer<rapidjson::StringBuffer> &json, const User::TopicInfo &topic)
        {
            json.StartObject();
            json.Key("state"); json.String(HistoryView::topicState(topic));
            json.Key("text");
            if(topic.text_) json.String(*topic.text_); else json.Null();
            json.Key("revision"); json.String(std::to_string(topic.revision_));
            json.EndObject();
        }

        std::string readPassword(const char *prompt)
        {
            std::cout << prompt << std::flush;
#ifdef _WIN32
            HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
            DWORD mode;
            if(GetConsoleMode(input, &mode))
            {
                if(!SetConsoleMode(input, mode & ~ENABLE_ECHO_INPUT))
                    throw std::runtime_error("Cannot disable password echo");
                Finally restore([input, mode]() { SetConsoleMode(input, mode); std::cout << '\n'; });
                std::wstring password;
                wchar_t character;
                DWORD read;
                while(ReadConsoleW(input, &character, 1, &read, nullptr) && read == 1)
                {
                    if(character == L'\n')
                    {
                        if(!password.empty() && password.back() == L'\r') password.pop_back();
                        return encodeUtf8(password);
                    }
                    password += character;
                    if(password.size() > 4096) break;
                }
                throw std::runtime_error("Password input was interrupted or too long");
            }
#else
            termios mode{};
            bool terminal = isatty(STDIN_FILENO);
            if(terminal && (tcgetattr(STDIN_FILENO, &mode) != 0))
                throw std::runtime_error("Cannot read terminal settings");
            auto hidden = mode;
            hidden.c_lflag &= ~ECHO;
            if(terminal && tcsetattr(STDIN_FILENO, TCSAFLUSH, &hidden) != 0)
                throw std::runtime_error("Cannot disable password echo");
            Finally restore([terminal, mode]() { if(terminal) { tcsetattr(STDIN_FILENO, TCSAFLUSH, &mode); std::cout << '\n'; } });
#endif
            // Redirected standard input is supported for local automation; never use arguments.
            std::string password;
            if(!std::getline(std::cin, password) || password.size() > 4096)
                throw std::runtime_error("Password input was interrupted or too long");
            if(!password.empty() && password.back() == '\r') password.pop_back();
            return password;
        }

        int setupAccount(const std::string &userId)
        {
            UserDB::checkExistingSchema();
            auto &db = UserDB::instance();
            if(db.hasAccount())
            {
                std::cout << "An account already exists; it was left unchanged.\n";
                return EXIT_SUCCESS;
            }
            auto password = readPassword("Password: ");
            auto confirm = readPassword("Confirm password: ");
            if(password.size() > 4096 || confirm.size() > 4096)
                throw std::runtime_error("Password must be at most 4096 UTF-8 bytes; no account was created");
            decodeUtf8(password);
            decodeUtf8(confirm);
            if(password.empty() || password != confirm)
                throw std::runtime_error("Passwords must be nonempty and match; no account was created");
            auto hash = Scrypt::crypt(password);
            if(hash.empty())
                throw std::runtime_error("Password hashing failed; no account was created");
            if(db.initializeAccount(userId, hash))
                std::cout << "Account created. Start the server without --setup-account to sign in.\n";
            else
                std::cout << "An account already exists; it was left unchanged.\n";
            return EXIT_SUCCESS;
        }

        UserEntry configuredUserEntry(const Configure &configure)
        {
            auto required = [&configure](const std::string &name)
            {
                auto value = configure.get(name);
                if(!value || value->empty())
                    throw std::runtime_error(std::format("Missing required configuration value: {}", name));
                return *value;
            };
            auto token = [&required](const std::string &name)
            {
                auto value = required(name);
                if(std::ranges::any_of(value, [](unsigned char c) { return c <= ' ' || c == 127; }))
                    throw std::runtime_error(std::format("Invalid configuration value: {} must be a single token", name));
                return value;
            };

            UserEntry entry;
            entry.userId_ = required("user_id");
            if(entry.userId_.size() > 256)
                throw std::runtime_error("Invalid user_id: expected at most 256 UTF-8 bytes");
            decodeUtf8(entry.userId_);
            UserServerInfo info;
            info.name_ = required("irc_server_name");
            info.displayName_ = info.name_;
            info.host_ = required("irc_host");
            auto nickname = required("irc_nickname");
            info.port_ = validateIrcConnectionSettings(info.host_, required("irc_port"), nickname);

            auto tls = required("irc_tls");
            if(tls != "true" && tls != "false")
                throw std::runtime_error("Invalid irc_tls: expected true or false");
            info.ssl_ = (tls == "true");
            info.encoding_ = "UTF-8";
            info.connectionOptions_.caFile_ = configure.get("irc_ca_file");
            if(auto timeout = configure.get("irc_connect_timeout_sec"))
            {
                unsigned int seconds = 0;
                const auto end = timeout->data() + timeout->size();
                const auto [next, error] = std::from_chars(timeout->data(), end, seconds);
                if(error != std::errc{} || next != end || !seconds)
                    throw std::runtime_error("Invalid irc_connect_timeout_sec: expected a positive number of seconds");
                info.connectionOptions_.registrationTimeout_ = std::chrono::seconds(seconds);
            }

            info.nicknames_ = {std::move(nickname)};

            auto channel = token("irc_channel");
            if(channel.size() < 2 || std::string_view("#&+!").find(channel.front()) == std::string_view::npos ||
                channel.find_first_of(",:") != std::string::npos)
                throw std::runtime_error("Invalid irc_channel: expected one IRC channel, such as #sudagureum");
            info.channels_ = {std::move(channel)};
            entry.servers_.insert(std::move(info));
            return entry;
        }

        void setupLogger()
        {
            Log::instance();
        }

        std::string exceptionErrorMessage()
        {
            try
            {
                throw;
            }
            catch(const std::system_error &e)
            {
                return std::format("System error: {}", e.what());
            }
            catch(const std::runtime_error &e)
            {
                return std::format("Runtime error: {}", e.what());
            }
            catch(const std::exception &e)
            {
                return std::format("Exception: {}", e.what());
            }
            catch(...)
            {
                return "Unexpected exception caught.";
            }

            return {};
        }
    }

    static void registerHttpResourceProcessors(HttpServer &server, const WebAssets &webAssets, const WebTemplates &templates);

    int Application::run(int argc, native_char_t **argv)
    {
        UserEntry userEntry;
        WebAssets webAssets;
        std::unique_ptr<WebTemplates> templates;
        try // before logger setup
        {
            namespace boostpo = boost::program_options;

#ifndef _WIN32
            std::locale loc = boost::locale::generator()("");
            std::locale::global(loc);
#endif

            boostpo::options_description desc("Generic options");
            desc.add_options()
                ("help,h", "show help message")
                ("version,V", "show version info")
                ("config,c", boostpo::wvalue<std::wstring>(), "specify configure file")
                ("setup-account", "initialize the configured user's local web account and exit")
#ifndef _WIN32
                ("daemon,d", "run as daemonized mode")
#endif
                ;

            boostpo::variables_map vm;
            try
            {
                boostpo::store(boostpo::parse_command_line(argc, argv, desc), vm);
                boostpo::notify(vm);
            }
            catch(const boostpo::error &ex)
            {
                std::cerr << ex.what() << std::endl;
                return EXIT_FAILURE;
            }

            if(vm.find("help") != vm.end())
            {
                std::cout << desc << std::endl;
                return EXIT_SUCCESS;
            }

            if(vm.find("config") == vm.end())
            {
                std::cerr << "A configuration file is required; use --config <file>." << std::endl;
                return EXIT_FAILURE;
            }
            else
            {
                if(!Configure::instance().load(std::filesystem::path(vm["config"].as<std::wstring>())))
                {
                    std::cerr << "Failed to load the configuration file." << std::endl;
                    return EXIT_FAILURE;
                }
            }

            userEntry = configuredUserEntry(Configure::instance());

            if(vm.find("setup-account") != vm.end())
                return setupAccount(userEntry.userId_);

            const auto directory = webDirectory();
            webAssets = loadWebAssets(directory);
            templates = std::make_unique<WebTemplates>(directory);
            daemonized_ = (vm.find("daemon") != vm.end());

            setupLogger();
        }
        catch(...)
        {
            std::cerr << exceptionErrorMessage() << std::endl;
            return EXIT_FAILURE;
        }

        try // after logger setup
        {
            UserDB::checkExistingSchema();
            ArchiveDB::instance();
            IrcClientPool pool;
            UserSessions::instance().setLifetime(std::chrono::seconds(
                Configure::instance().getAs<int64_t>("web_session_lifetime_sec", 86400)));
            HttpServer server(44444, true);
            registerHttpResourceProcessors(server, webAssets, *templates);

            Users::instance().load(pool, userEntry);

            Finally stopWorkers([&pool, &server]()
            {
                pool.stop();
                server.stop();
                pool.join();
                server.join();
            });

            // Keep IRC state changes and signal-triggered shutdown on one worker.
            pool.run(1);
            server.run(4);
            pool.join();
        }
        catch(...)
        {
            Log::instance().error(exceptionErrorMessage());
            return EXIT_FAILURE;
        }

        return EXIT_SUCCESS;
    }

    static void registerHttpResourceProcessors(HttpServer &server, const WebAssets &webAssets, const WebTemplates &templates)
    {
        registerWebAssets(server, webAssets, templates);
        registerWebSessionRoutes(server, templates);
        registerServerRoutes(server, templates);
        registerChannelRoutes(server, templates);
        registerUnreadRoutes(server, templates);
        registerMentionRoutes(server, templates);
        registerSendRoutes(server, templates);
        server.registerResourceProcessor("/updates",
            [&templates](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, templates, HttpRequest::Method::GET)) return true;
                UserContext context;
                if(!context.authorize(sessionKeyFromRequest(request)))
                {
                    jsonErrorResponse(response, 401, "Sign in to continue."); return true;
                }
                int64_t after = 0, revision = 0, collectionAfter = 0, knownThrough = 0, knownServers = 0;
                std::string pending;
                bool valid = request.queries_.contains("after") && request.queries_.contains("revision") &&
                    onlyParameters(request.queries_, {"channel", "after", "revision", "collection_after", "pending", "known_through", "known_servers"}) &&
                    knownBoundary(request.queries_, "known_through", knownThrough) &&
                    knownBoundary(request.queries_, "known_servers", knownServers);
                for(const auto &[key, value] : request.queries_)
                {
                    if(key == "channel" || key == "known_through" || key == "known_servers") continue;
                    if(key == "pending") { pending = value; valid = valid && Submission::validId(value); }
                    else if(key == "after" || key == "revision" || key == "collection_after")
                    {
                        auto &number = key == "after" ? after : key == "revision" ? revision : collectionAfter;
                        valid = valid && knownBoundary(request.queries_, key, number);
                    }
                    else valid = false;
                }
                if(!valid)
                {
                    jsonErrorResponse(response, 400, "Invalid history cursor."); return true;
                }
                try
                {
                    auto user = Users::instance().user(context.userId());
                    const auto conversation = resolveJsonConversation(*user, request.queries_, response);
                    if(!conversation) return true;
                    const auto &server = conversation->server_;
                    const auto &channel = conversation->channel_.channel_;
                    constexpr size_t pageSize = 100;
                    auto messages = user->archive().readLaterMessages(server.name_, channel, after, pageSize + 1);
                    const auto more = messages.size() > pageSize;
                    if(more) messages.pop_back();
                    auto changes = user->submissionChanges(server.name_, channel, revision, pageSize);
                    const auto pendingResult = pending.empty() ? std::optional<Submission>{} : user->submission(server.name_, channel, pending);
                    if(pendingResult)
                    {
                        auto found = std::ranges::find(changes.submissions_, pending, &Submission::id_);
                        if(found == changes.submissions_.end()) changes.submissions_.push_back(*pendingResult);
                        else *found = *pendingResult;
                    }
                    rapidjson::StringBuffer buffer;
                    rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
                    json.StartObject();
                    json.Key("channel"); json.String(std::to_string(conversation->channel_.id_));
                    writeUnreadSnapshot(json, *user, context, user->archive().unreadCounts(), knownThrough, templates);
                    writeServerNames(json, *user, context, templates, knownServers);
                    json.Key("topic"); writeTopic(json, user->topicInfo(server.name_, channel));
                    json.Key("messages"); json.StartArray();
                    for(const auto &message : messages)
                    {
                        json.StartObject(); json.Key("id"); json.String(std::to_string(message.id_));
                        json.Key("html"); json.String(templates.render("history_row", HistoryView::historyRowData(message))); json.EndObject();
                    }
                    json.EndArray();
                    json.Key("cursor"); json.String(std::to_string(messages.empty() ? after : messages.back().id_));
                    json.Key("more"); json.Bool(more);
                    json.Key("revision"); json.String(std::to_string(changes.revision_));
                    json.Key("attempts_more"); json.Bool(changes.more_);
                    json.Key("attempts"); json.StartArray();
                    for(const auto &attempt : changes.submissions_)
                    { json.StartObject(); attempt.writeResult(json); json.EndObject(); }
                    json.EndArray();
                    json.Key("pending_missing"); json.Bool(!pending.empty() && !pendingResult);
                    json.Key("available"); json.Bool(user->sendAvailable(server.name_, channel));
                    json.Key("feedback"); json.String(user->sendFeedback(server.name_, channel));
                    const auto membership = HistoryView::membershipView(user->membershipInfo(server.name_, channel));
                    json.Key("membership_status"); json.String(membership.status_);
                    json.Key("join_retry"); json.Bool(membership.joinRetry_);
                    json.Key("can_leave"); json.Bool(membership.canLeave_);
                    json.Key("leave_label"); json.String(membership.leaveLabel_);
                    json.Key("can_rejoin"); json.Bool(membership.canRejoin_);
                    const auto collection = user->collectionInfo(server.name_, channel, collectionAfter);
                    json.Key("collection_status"); json.String(HistoryView::collectionStatusText(collection.state_));
                    json.Key("gaps"); json.StartArray();
                    for(const auto &gap : collection.gaps_)
                    {
                        json.StartObject(); json.Key("id"); json.String(std::to_string(gap.id_));
                        json.Key("html"); json.String(templates.render("collection_gap", HistoryView::collectionGapData(gap,
                            request.queries_.contains("channel") ? std::optional(conversation->channel_.id_) : std::nullopt)));
                        json.EndObject();
                    }
                    json.EndArray();
                    json.Key("collection_cursor"); json.String(std::to_string(collection.gaps_.empty() ? collectionAfter : collection.gaps_.back().id_));
                    json.Key("collection_more"); json.Bool(collection.more_);
                    json.Key("error"); json.String(""); json.EndObject();
                    jsonResponse(response, 200, {buffer.GetString(), buffer.GetSize()});
                }
                catch(const std::exception &)
                { jsonErrorResponse(response, 503, "Live history is temporarily unavailable."); }
                return true;
            });
        registerHistoryPages(server, templates);
    }
}
