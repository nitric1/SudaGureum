#include "Common.h"

#include "Application.h"

#include "Archive.h"
#include "Configure.h"
#include "Default.h"
#include "DB.h"
#include "IrcClient.h"
#include "Log.h"
#include "SCrypt.h"
#include "User.h"
#include "Utility.h"
#include "HttpServer.h"

namespace SudaGureum
{
    Application::Application()
        : daemonized_(false)
    {
    }

    namespace
    {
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
            auto &db = UserDB::instance();
            if(db.hasAccount())
            {
                std::cout << "An account already exists; it was left unchanged.\n";
                return EXIT_SUCCESS;
            }
            auto password = readPassword("Password: ");
            auto confirm = readPassword("Confirm password: ");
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
            UserServerInfo info;
            info.name_ = required("irc_server_name");
            info.host_ = token("irc_host");

            auto portText = required("irc_port");
            unsigned int port = 0;
            auto result = std::from_chars(portText.data(), portText.data() + portText.size(), port);
            if(result.ec != std::errc() || result.ptr != portText.data() + portText.size() || port == 0 || port > 65535)
                throw std::runtime_error("Invalid irc_port: expected an integer from 1 to 65535");
            info.port_ = static_cast<uint16_t>(port);

            auto tls = required("irc_tls");
            if(tls != "true" && tls != "false")
                throw std::runtime_error("Invalid irc_tls: expected true or false");
            info.ssl_ = (tls == "true");
            info.encoding_ = "UTF-8";

            auto nickname = token("irc_nickname");
            if(nickname.find_first_of(",:") != std::string::npos)
                throw std::runtime_error("Invalid irc_nickname: expected one IRC nickname");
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

    int Application::run(int argc, native_char_t **argv)
    {
        UserEntry userEntry;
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
            IrcClientPool pool;
            HttpServer server(44444, true);
            registerHttpResourceProcessors(server);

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

    void Application::registerHttpResourceProcessors(HttpServer &server)
    {
        server.registerResourceProcessor("/",
            [](HttpConnection &conn, const HttpRequest &request, HttpResponse &response)
            {
                static const std::string Content = "Index page";
                response.body_.assign(Content.begin(), Content.end());
                return true;
            });

        server.registerResourceProcessor("/test",
            [](HttpConnection &conn, const HttpRequest &request, HttpResponse &response)
            {
                static const std::string Content = "Test page";
                response.body_.assign(Content.begin(), Content.end());
                return true;
            });
    }
}
