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

namespace SudaGureum
{
    Application::Application()
        : daemonized_(false)
    {
    }

    namespace
    {
        constexpr std::string_view SessionCookie = "__Host-SudaGureumSession";

        void webResponse(HttpResponse &response, uint16_t status, const std::string &body)
        {
            response.status_ = status;
            response.headers_ = {{"Content-Type", "text/html; charset=UTF-8"},
                {"Cache-Control", "no-store"}, {"Referrer-Policy", "no-referrer"},
                {"Content-Security-Policy", "default-src 'none'; form-action 'self'; frame-ancestors 'none'; base-uri 'none'"},
                {"X-Content-Type-Options", "nosniff"}};
            const auto page = "<!doctype html><html lang=\"en\"><meta charset=\"utf-8\">"
                "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
                "<title>SudaGureum</title><body><h1>SudaGureum</h1>" + body + "</body></html>";
            response.body_.assign(page.begin(), page.end());
        }

        void redirect(HttpResponse &response, const char *target)
        {
            webResponse(response, 303, "<p>Continue using the page link.</p>");
            response.headers_.emplace("Location", target);
        }

        void signInPage(HttpResponse &response, uint16_t status = 200, bool failed = false)
        {
            webResponse(response, status, std::string(failed ? "<p>Incorrect user ID or password.</p>" : "") +
                "<h2>Sign in</h2><form method=\"post\" action=\"/login\">"
                "<p><label>User ID <input name=\"user_id\" autocomplete=\"username\" required></label></p>"
                "<p><label>Password <input type=\"password\" name=\"password\" autocomplete=\"current-password\" required></label></p>"
                "<button type=\"submit\">Sign in</button></form>");
        }

        std::string requestSession(const HttpRequest &request)
        {
            auto header = request.headers_.find("Cookie");
            if(header == request.headers_.end()) return {};
            std::vector<std::string> cookies;
            boost::split(cookies, header->second, boost::is_any_of(";"));
            std::string result;
            for(auto &cookie : cookies)
            {
                boost::trim(cookie);
                auto equal = cookie.find('=');
                if(cookie.substr(0, equal) != SessionCookie) continue;
                if(!result.empty() || equal == std::string::npos) return {};
                result = cookie.substr(equal + 1);
                if(result.size() != 64 || !std::ranges::all_of(result, [](char c)
                    { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }))
                    return {};
            }
            return result;
        }

        bool allowMethod(const HttpRequest &request, HttpResponse &response, HttpRequest::Method method)
        {
            if(request.method_ == method) return true;
            webResponse(response, 405, "<p>Method not allowed.</p>");
            response.headers_.emplace("Allow", method == HttpRequest::Method::GET ? "GET" : "POST");
            return false;
        }

        std::string htmlText(std::string_view text)
        {
            std::string escaped;
            for(char character : text)
            {
                switch(character)
                {
                case '&': escaped += "&amp;"; break;
                case '<': escaped += "&lt;"; break;
                case '>': escaped += "&gt;"; break;
                case '"': escaped += "&quot;"; break;
                case '\'': escaped += "&#39;"; break;
                default: escaped += character;
                }
            }
            return escaped;
        }

        void submissionResponse(HttpResponse &response, uint16_t status, const std::optional<Submission> &submission,
            const std::string &error = "")
        {
            rapidjson::StringBuffer buffer;
            rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
            json.StartObject();
            json.Key("error"); json.String(error);
            if(submission)
            {
                const auto &value = *submission;
                json.Key("id"); json.String(value.id_);
                json.Key("text"); json.String(value.text_);
                json.Key("state"); json.String(value.state_ == Submission::Pending ? "pending" :
                    value.state_ == Submission::Sent ? "sent" : value.state_ == Submission::Failed ? "failed" : "unknown");
                json.Key("detail"); json.String(value.error_);
                json.Key("archive_id");
                if(value.archiveId_) json.String(std::to_string(*value.archiveId_)); else json.Null();
            }
            json.EndObject();
            webResponse(response, status, "");
            response.headers_["Content-Type"] = "application/json; charset=UTF-8";
            response.body_.assign(buffer.GetString(), buffer.GetString() + buffer.GetSize());
        }

        bool validSubmissionId(const std::string &id)
        {
            return id.size() == 32 && std::ranges::all_of(id, [](char c)
                { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
        }

        const std::string HistoryScript = R"JS('use strict';
(() => {
  const form = document.getElementById('composer');
  if (!form) return;
  const draft = document.getElementById('draft');
  const send = document.getElementById('send');
  const feedback = document.getElementById('send-status');
  const availability = document.getElementById('send-availability');
  let pending = null;
  let stopped = false;
  let available = false;
  const updateSend = () => { send.disabled = stopped || !available || !!pending; };
  const show = value => { feedback.textContent = value; };
  const readResult = async response => {
    if (response.status === 401) {
      stopped = true; send.disabled = true;
      throw new Error('Session expired. Sign in again to send.');
    }
    const result = await response.json();
    if (!response.ok) {
      const error = new Error(result.error || 'The request was rejected.');
      error.status = response.status; throw error;
    }
    return result;
  };
  const follow = async () => {
    if (!pending || stopped) return;
    try {
      const result = await readResult(await fetch('/submission?id=' + pending.id, {cache: 'no-store'}));
      if (result.state === 'pending') { show('Sending…'); setTimeout(follow, 500); return; }
      if (result.state === 'sent') {
        if (draft.value === pending.text) draft.value = '';
        show('Sent. Refresh to read the latest history.');
      } else show(result.detail || 'Send outcome unknown');
      pending = null; updateSend();
    } catch (error) {
      if (error.status === 404) {
        show('Send outcome unknown. The draft is retained; send again only if you intend to retry.');
        pending = null; updateSend(); return;
      }
      show(error.message || 'Send outcome unknown');
      if (!stopped) setTimeout(follow, 2000);
    }
  };
  form.addEventListener('submit', async event => {
    event.preventDefault();
    if (pending || stopped || !available) return;
    const bytes = crypto.getRandomValues(new Uint8Array(16));
    pending = {id: Array.from(bytes, b => b.toString(16).padStart(2, '0')).join(''), text: draft.value};
    send.disabled = true; show('Sending…');
    try {
      await readResult(await fetch('/send', {method: 'POST', cache: 'no-store',
        body: new URLSearchParams({id: pending.id, text: pending.text, csrf: form.elements.csrf.value})}));
      follow();
    } catch (error) {
      show(error.message || 'Send outcome unknown');
      if (!stopped && error instanceof TypeError) { setTimeout(follow, 1000); return; }
      pending = null;
      updateSend();
    }
  });
  const checkAvailability = async () => {
    if (stopped) return;
    try {
      const result = await readResult(await fetch('/send-availability', {cache: 'no-store'}));
      available = result.available;
      availability.textContent = available ? 'Ready to send.' : 'Waiting for confirmed channel entry. Your draft remains editable.';
    } catch (error) {
      available = false;
      availability.textContent = stopped ? error.message : 'Connection status unavailable. Your draft remains editable.';
    }
    updateSend();
    if (!stopped) setTimeout(checkAvailability, 1500);
  };
  checkAvailability();
})();)JS";

        std::string historyMessageHtml(const LogLine &message)
        {
            std::string_view text = message.message_;
            if(!text.starts_with('\x01')) return htmlText(text);
            text.remove_prefix(1);
            // Accept a missing closing delimiter for truncated/split CTCP messages.
            if(text.ends_with('\x01')) text.remove_suffix(1);
            const auto space = text.find(' ');
            if(text.find('\x01') != std::string_view::npos ||
                !boost::iequals(text.substr(0, space), "ACTION"))
                return htmlText(message.message_);

            std::string action = "* " + message.nickname_;
            if(space != std::string_view::npos)
                action += " " + std::string(text.substr(space + 1));
            return "<em>" + htmlText(action) + "</em>";
        }

        std::string collectionHtml(const CollectionInfo &collection)
        {
            std::string body = "<section aria-label=\"Collection status\"><p>";
            switch(collection.state_)
            {
            case CollectionInfo::Waiting: body += "Waiting to join the channel for the first time."; break;
            case CollectionInfo::Collecting: body += "Collecting messages."; break;
            case CollectionInfo::Interrupted: body += "Collection stopped. Waiting to rejoin the channel."; break;
            default: body += "Collection status is unavailable. Check the server logs."; break;
            }
            body += "</p></section>";
            if(collection.gaps_.empty()) return body;
            auto utc = [](std::chrono::system_clock::time_point time)
            {
                return std::format("{:%F %T} UTC", std::chrono::floor<std::chrono::seconds>(time));
            };
            body += "<section aria-label=\"Collection interruptions\"><h3>Collection interruptions (UTC)</h3>"
                "<p>Messages sent while collection was stopped may be missing.</p><ol>";
            for(const auto &gap : collection.gaps_)
            {
                body += "<li>";
                if(gap.uncertainStart_)
                    body += "Last confirmed activity: " + utc(gap.stoppedAt_) + ". The interruption time is unknown. ";
                else
                    body += "Collection stopped: " + utc(gap.stoppedAt_) + ". ";
                body += gap.resumedAt_ ? "Resumed: " + utc(*gap.resumedAt_) + ". " : "Not yet resumed. ";
                if(gap.afterMessageId_ == 0)
                    body += "Before the first archived message.";
                else
                {
                    // Include the last pre-interruption message without overflowing an ID boundary.
                    const auto target = gap.afterMessageId_ == std::numeric_limits<int64_t>::max() ? std::string("/history") :
                        "/history?before=" + std::to_string(gap.afterMessageId_ + 1);
                    body += "<a href=\"" + target + "\">Messages before this interruption</a>";
                }
                body += "</li>";
            }
            return body + "</ol></section>";
        }

        void channelHistory(const UserContext &context, const HttpRequest &request, HttpResponse &response)
        {
            // History keys come only from the signed-in account and server configuration.
            auto user = Users::instance().user(context.userId());
            if(!user)
            {
                redirect(response, "/login");
                return;
            }
            std::optional<int64_t> beforeId;
            if(!request.queries_.empty())
            {
                constexpr auto invalidLink = "<p>This history link is invalid.</p>"
                    "<p><a href=\"/history\">Refresh to latest</a></p>";
                auto boundary = request.queries_.find("before");
                int64_t id = 0;
                if(request.queries_.size() != 1 || boundary == request.queries_.end() ||
                    boundary->second.empty() || !std::ranges::all_of(boundary->second,
                        [](char c) { return c >= '0' && c <= '9'; }))
                {
                    webResponse(response, 400, invalidLink);
                    return;
                }
                const auto &text = boundary->second;
                auto parsed = std::from_chars(text.data(), text.data() + text.size(), id);
                if(parsed.ec != std::errc() || parsed.ptr != text.data() + text.size() || id <= 0)
                {
                    webResponse(response, 400, invalidLink);
                    return;
                }
                beforeId = id;
            }
            const auto &server = *user->servers().begin();
            const auto &channel = server.channels_.front();
            // One extra matching row determines whether an earlier page exists.
            constexpr size_t pageSize = 100;
            auto messages = beforeId ? user->archive().readEarlierMessages(server.name_, channel, *beforeId, pageSize + 1) :
                user->archive().readRecentMessages(server.name_, channel, pageSize + 1);
            const bool hasEarlier = messages.size() > pageSize;
            if(hasEarlier) messages.erase(messages.begin());
            std::string body = "<p>Signed in as " + htmlText(context.userId()) + "</p><h2>" +
                htmlText(server.name_) + " / " + htmlText(channel) + "</h2>"
                "<p><a href=\"/history\">Refresh to latest</a></p>"
                "<form method=\"post\" action=\"/logout\"><button type=\"submit\">Sign out</button></form>";
            body += collectionHtml(user->collectionInfo(server.name_, channel));
            body += "<section aria-label=\"Send a message\"><h3>Send to " + htmlText(channel) + "</h3>"
                "<form id=\"composer\" method=\"post\" action=\"/send\">"
                "<input type=\"hidden\" name=\"csrf\" value=\"" + htmlText(context.csrfToken()) + "\">"
                "<p><label>Message <input id=\"draft\" name=\"text\" autocomplete=\"off\" required></label></p>"
                "<button id=\"send\" type=\"submit\" disabled>Send</button>"
                "<p id=\"send-availability\" role=\"status\">Checking channel availability…</p>"
                "<p id=\"send-status\" role=\"status\" aria-live=\"polite\"></p></form>"
                "<noscript><p>Enable JavaScript to send a message.</p></noscript></section>"
                "<script src=\"/history.js\" defer></script>";
            if(messages.empty())
                body += beforeId ? "<p>No earlier messages.</p>" : "<p>No messages have been received in this channel yet.</p>";
            else
            {
                body += std::string("<table><caption>") + (beforeId ? "Earlier messages" : "Recent messages") +
                    " (up to 100)</caption>"
                    "<thead><tr><th>Received (UTC)</th><th>Nickname</th><th>Message</th></tr></thead><tbody>";
                for(const auto &message : messages)
                    body += "<tr><td>" + std::format("{:%F %T}", std::chrono::floor<std::chrono::seconds>(message.time_)) +
                        "</td><td>" + htmlText(message.nickname_) + "</td><td><pre>" + historyMessageHtml(message) + "</pre></td></tr>";
                body += "</tbody></table>";
            }
            if(hasEarlier)
                body += "<p><a href=\"/history?before=" + std::to_string(messages.front().id_) + "\">Earlier messages</a></p>";
            webResponse(response, 200, body);
            response.headers_["Content-Security-Policy"] = "default-src 'none'; script-src 'self'; connect-src 'self';"
                " form-action 'self'; frame-ancestors 'none'; base-uri 'none'";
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
        server.registerResourceProcessor("/send-availability",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::GET)) return true;
                UserContext context;
                if(!context.authorize(requestSession(request)))
                    submissionResponse(response, 401, std::nullopt, "Sign in to continue.");
                else
                {
                    webResponse(response, 200, "");
                    response.headers_["Content-Type"] = "application/json; charset=UTF-8";
                    const std::string json = Users::instance().user(context.userId())->sendAvailable() ?
                        "{\"available\":true,\"error\":\"\"}" : "{\"available\":false,\"error\":\"\"}";
                    response.body_.assign(json.begin(), json.end());
                }
                return true;
            });
        server.registerResourceProcessor("/history.js",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::GET)) return true;
                UserContext context;
                if(!context.authorize(requestSession(request)))
                    submissionResponse(response, 401, std::nullopt, "Sign in to continue.");
                else
                {
                    webResponse(response, 200, "");
                    response.headers_["Content-Type"] = "text/javascript; charset=UTF-8";
                    response.body_.assign(HistoryScript.begin(), HistoryScript.end());
                }
                return true;
            });
        server.registerResourceProcessor("/send",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::POST)) return true;
                UserContext context;
                if(!context.authorize(requestSession(request)))
                {
                    submissionResponse(response, 401, std::nullopt, "Sign in to send."); return true;
                }
                if(!request.queries_.empty() || request.form_.size() != 3 || request.form_.count("id") != 1 ||
                    request.form_.count("text") != 1 || request.form_.count("csrf") != 1)
                {
                    submissionResponse(response, 400, std::nullopt, "Provide one message and submission ID."); return true;
                }
                if(request.form_.find("csrf")->second != context.csrfToken())
                {
                    submissionResponse(response, 403, std::nullopt, "The send form has expired. Refresh and try again."); return true;
                }
                const auto &id = request.form_.find("id")->second;
                const auto &text = request.form_.find("text")->second;
                auto user = Users::instance().user(context.userId());
                const auto &channel = user->servers().begin()->channels_.front();
                bool valid = validSubmissionId(id) && !text.empty() &&
                    text.find_first_of(std::string("\0\r\n\x01", 4)) == std::string::npos;
                try { decodeUtf8(text); } catch(const std::exception &) { valid = false; }
                if(!valid || std::string("PRIVMSG ").size() + channel.size() + 2 + text.size() + 2 > 512)
                {
                    submissionResponse(response, 400, std::nullopt,
                        "Enter one nonempty UTF-8 line within the IRC byte limit, without protocol or CTCP delimiters."); return true;
                }
                try
                {
                    const auto result = user->submit(id, text);
                    submissionResponse(response, result.conflict_ ? 409 : result.submission_.state_ == Submission::Pending ? 202 : 200,
                        result.submission_, result.conflict_ ? "This submission ID already belongs to different text." : "");
                }
                catch(const std::exception &)
                {
                    submissionResponse(response, 503, std::nullopt, "The submission could not be reserved. Keep the draft and try again.");
                }
                return true;
            });
        server.registerResourceProcessor("/submission",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::GET)) return true;
                UserContext context;
                if(!context.authorize(requestSession(request)))
                {
                    submissionResponse(response, 401, std::nullopt, "Sign in to read a send result."); return true;
                }
                if(request.queries_.size() != 1 || request.queries_.count("id") != 1 ||
                    !validSubmissionId(request.queries_.find("id")->second))
                {
                    submissionResponse(response, 400, std::nullopt, "Provide one submission ID."); return true;
                }
                auto user = Users::instance().user(context.userId());
                try
                {
                    auto result = user->submission(request.queries_.find("id")->second);
                    submissionResponse(response, result ? 200 : 404, result, result ? "" : "Submission not found.");
                }
                catch(const std::exception &) { submissionResponse(response, 503, std::nullopt, "Send outcome unknown"); }
                return true;
            });
        server.registerResourceProcessor("/",
            [](HttpConnection &conn, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::GET)) return true;
                UserContext context;
                if(!context.authorize(requestSession(request)))
                    signInPage(response);
                else
                    channelHistory(context, request, response);
                return true;
            });

        server.registerResourceProcessor("/history",
            [](HttpConnection &conn, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::GET)) return true;
                UserContext context;
                if(!context.authorize(requestSession(request)))
                    redirect(response, "/login");
                else
                    channelHistory(context, request, response);
                return true;
            });

        server.registerResourceProcessor("/login",
            [](HttpConnection &conn, const HttpRequest &request, HttpResponse &response)
            {
                if(request.method_ == HttpRequest::Method::GET)
                {
                    signInPage(response);
                    return true;
                }
                if(!allowMethod(request, response, HttpRequest::Method::POST)) return true;
                if(!request.queries_.empty() || request.form_.size() != 2 ||
                    request.form_.count("user_id") != 1 || request.form_.count("password") != 1)
                {
                    webResponse(response, 400, "<p>Provide one user ID and password in the sign-in form.</p>");
                    return true;
                }
                const auto &userId = request.form_.find("user_id")->second;
                const auto &password = request.form_.find("password")->second;
                if(userId.empty() || password.empty() || userId.size() > 256 || password.size() > 4096)
                {
                    signInPage(response, 401, true);
                    return true;
                }
                UserContext context;
                if(!context.authorize(userId, password))
                {
                    signInPage(response, 401, true);
                    return true;
                }
                UserSessions::instance().remove(requestSession(request));
                redirect(response, "/");
                response.headers_.emplace("Set-Cookie", std::string(SessionCookie) + "=" + context.sessionKey() +
                    "; Path=/; Secure; HttpOnly; SameSite=Strict");
                return true;
            });

        server.registerResourceProcessor("/logout",
            [](HttpConnection &conn, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::POST)) return true;
                UserSessions::instance().remove(requestSession(request));
                redirect(response, "/login");
                response.headers_.emplace("Set-Cookie", std::string(SessionCookie) +
                    "=; Path=/; Secure; HttpOnly; SameSite=Strict; Max-Age=0");
                return true;
            });
    }
}
