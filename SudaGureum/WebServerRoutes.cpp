#include "Common.h"

#include "WebServerRoutes.h"
#include "HttpServer.h"
#include "WebRequests.h"
#include "WebResponses.h"

namespace SudaGureum
{
    namespace
    {
        const char *serverConnectionState(const IrcClient::ConnectionInfo &info)
        {
            switch(info.state_)
            {
            case IrcClient::ConnectionInfo::Stopped: return "stopped";
            case IrcClient::ConnectionInfo::Connecting: return "connecting";
            case IrcClient::ConnectionInfo::Connected: return "connected";
            case IrcClient::ConnectionInfo::WaitingToRetry: return "waiting_to_retry";
            default: return "needs_attention";
            }
        }

        const char *serverConnectionStatus(const IrcClient::ConnectionInfo &info)
        {
            switch(info.state_)
            {
            case IrcClient::ConnectionInfo::Stopped: return "Stopped";
            case IrcClient::ConnectionInfo::Connecting: return "Connecting";
            case IrcClient::ConnectionInfo::Connected: return "Connected";
            case IrcClient::ConnectionInfo::WaitingToRetry: return "Waiting to retry";
            default: return "Needs attention";
            }
        }

        TemplateData serverRowData(const User::Server &server, const UserContext &context)
        {
            auto view = serverIdentityData(server, context);
            view.set("edit_revision", server.editRevision_);
            view.set("display_name", server.displayName_);
            view.set("host", server.host_);
            view.set("port", std::to_string(server.port_));
            view.set("tls", server.ssl_);
            view.set("nickname", server.nicknames_.front());
            view.set("desired_connection", server.desiredConnection_);
            view.set("original_profile", server.originalProfile_);
            view.set("connection_state", serverConnectionState(server.connectionInfo_));
            view.set("connection_status", serverConnectionStatus(server.connectionInfo_));
            view.set("connection_diagnostic", server.connectionInfo_.diagnostic_);
            view.set("can_retry", server.desiredConnection_ && !server.connectionInfo_.retryToken_.empty());
            view.set("retry_token", server.connectionInfo_.retryToken_);
            view.set("editing", true);
            // Passwords never enter template data, including for customized deployed templates.
            view.set("password_set", !server.connectionOptions_.serverPassword_.empty());
            view.set("password_revision", server.passwordRevision_);
            view.set("nickserv_account", server.connectionOptions_.nickServ_.account);
            view.set("nickserv_password_set", !server.connectionOptions_.nickServ_.password.empty());
            view.set("nickserv_revision", server.nickServRevision_);
            view.set("startup_commands", server.connectionOptions_.startupCommands_.text());
            view.set("startup_revision", server.connectionOptions_.startupCommands_.revision());
            return view;
        }

        TemplateData serverListData(const User &user, const UserContext &context)
        {
            TemplateData view("user_id", context.userId());
            view.set("csrf", context.csrfToken());
            view.set("unread_scope", context.unreadScope());
            TemplateData rows(TemplateData::type::list);
            for(const auto &server : user.servers()) rows.push_back(serverRowData(server, context));
            view.set("servers", rows);
            TemplateData defaults("port", "6697");
            defaults.set("tls", true);
            view.set("add_server", defaults);
            return view;
        }

        bool showServers(const WebTemplates &templates, HttpConnection &, const HttpRequest &request, HttpResponse &response)
        {
            if(!allowMethod(request, response, templates, HttpRequest::Method::GET)) return true;
            UserContext context;
            if(!context.authorize(sessionKeyFromRequest(request)))
            {
                redirect(response, templates, "/login"); return true;
            }
            if(!request.queries_.empty())
            {
                feedbackResponse(response, templates, 400, "This server list link is invalid."); return true;
            }
            const auto user = Users::instance().user(context.userId());
            templateResponse(response, templates, 200, "servers", serverListData(*user, context));
            response.headers_["Content-Security-Policy"] = "default-src 'none'; script-src 'self'; connect-src 'self';"
                " form-action 'self'; frame-ancestors 'none'; base-uri 'none'";
            return true;
        }

        bool renameServer(const WebTemplates &templates, HttpConnection &, const HttpRequest &request, HttpResponse &response)
        {
            if(!allowMethod(request, response, templates, HttpRequest::Method::POST)) return true;
            UserContext context;
            if(!context.authorize(sessionKeyFromRequest(request)))
            {
                feedbackResponse(response, templates, 401, "Sign in to rename a server."); return true;
            }
            if(!request.queries_.empty() || !onlyParameters(request.form_, {"server", "display_name", "csrf"}) ||
                request.form_.count("server") != 1 || request.form_.count("display_name") != 1 || request.form_.count("csrf") != 1)
            {
                feedbackResponse(response, templates, 400, "Provide one server and display name.", "/servers", "Servers"); return true;
            }
            if(request.form_.find("csrf")->second != context.csrfToken())
            {
                feedbackResponse(response, templates, 403, "The server form has expired. Refresh and try again."); return true;
            }
            try
            {
                const auto user = Users::instance().user(context.userId());
                user->renameServer(request.form_.find("server")->second, request.form_.find("display_name")->second);
                redirect(response, templates, "/servers");
            }
            catch(const std::out_of_range &)
            { feedbackResponse(response, templates, 404, "Server not found.", "/servers", "Servers"); }
            catch(const std::invalid_argument &)
            { feedbackResponse(response, templates, 400, "Enter a nonempty UTF-8 display name without control characters.", "/servers", "Servers"); }
            catch(const std::exception &)
            { feedbackResponse(response, templates, 503, "The server name could not be saved. Try again.", "/servers", "Servers"); }
            return true;
        }

        bool addServer(const WebTemplates &templates, HttpConnection &, const HttpRequest &request, HttpResponse &response)
        {
            if(!allowMethod(request, response, templates, HttpRequest::Method::POST)) return true;
            UserContext context;
            if(!context.authorize(sessionKeyFromRequest(request)))
            {
                feedbackResponse(response, templates, 401, "Sign in to add a server."); return true;
            }
            if(!request.queries_.empty() || !onlyParameters(request.form_, {"display_name", "host", "port", "tls", "nickname", "server_password", "nickserv_account", "nickserv_password", "startup_commands", "csrf"}) ||
                request.form_.count("display_name") != 1 || request.form_.count("host") != 1 ||
                request.form_.count("port") != 1 || request.form_.count("nickname") != 1 || request.form_.count("csrf") != 1 ||
                (request.form_.contains("tls") && request.form_.find("tls")->second != "1"))
            {
                feedbackResponse(response, templates, 400, "Provide one name, host, port, TLS choice and nickname.", "/servers", "Servers"); return true;
            }
            if(request.form_.find("csrf")->second != context.csrfToken())
            {
                feedbackResponse(response, templates, 403, "The server form has expired. Refresh and try again."); return true;
            }
            try
            {
                Users::instance().user(context.userId())->addServer(request.form_.find("display_name")->second,
                    request.form_.find("host")->second, request.form_.find("port")->second,
                    request.form_.contains("tls"), request.form_.find("nickname")->second,
                    request.form_.contains("server_password") ? request.form_.find("server_password")->second : "",
                    {request.form_.contains("nickserv_account") ? request.form_.find("nickserv_account")->second : "",
                     request.form_.contains("nickserv_password") ? request.form_.find("nickserv_password")->second : ""},
                    StartupCommands(request.form_.contains("startup_commands") ? request.form_.find("startup_commands")->second : ""));
                redirect(response, templates, "/servers");
            }
            catch(const StartupCommandError &error)
            { feedbackResponse(response, templates, 400, error.what(), "/servers", "Servers"); }
            catch(const std::invalid_argument &)
            { feedbackResponse(response, templates, 400, "Check the display name, host, port and nickname. A server password must be valid UTF-8, at most 504 bytes, without control characters. NickServ fields must be UTF-8 tokens without spaces or controls and fit one IRC line.", "/servers", "Servers"); }
            catch(const std::exception &)
            { feedbackResponse(response, templates, 503, "The server could not be added. Try again.", "/servers", "Servers"); }
            return true;
        }

        bool editServer(const WebTemplates &templates, HttpConnection &, const HttpRequest &request, HttpResponse &response)
        {
            if(!allowMethod(request, response, templates, HttpRequest::Method::POST)) return true;
            UserContext context;
            if(!context.authorize(sessionKeyFromRequest(request)))
            {
                feedbackResponse(response, templates, 401, "Sign in to edit a server."); return true;
            }
            const auto &form = request.form_;
            const auto originals = form.count("original_host") + form.count("original_port") +
                form.count("original_tls") + form.count("original_nickname");
            const auto password = form.find("server_password");
            const bool replace = password != form.end() && !password->second.empty();
            const bool clear = form.contains("clear_password");
            const auto account = form.find("nickserv_account"), originalAccount = form.find("original_nickserv_account");
            const auto secret = form.find("nickserv_password");
            const bool replaceNickServ = secret != form.end() && !secret->second.empty();
            const bool clearNickServ = form.contains("clear_nickserv_password");
            const bool editNickServ = replaceNickServ || clearNickServ ||
                (account != form.end() && originalAccount != form.end() && account->second != originalAccount->second);
            if(!request.queries_.empty() || !onlyParameters(form, {"server", "host", "port", "tls", "nickname", "csrf",
                "original_host", "original_port", "original_tls", "original_nickname", "server_password", "clear_password", "password_revision",
                "nickserv_account", "original_nickserv_account", "nickserv_password", "clear_nickserv_password", "nickserv_revision",
                "startup_commands", "startup_revision"}) ||
                (form.contains("startup_commands") != form.contains("startup_revision")) ||
                ((account == form.end()) != (originalAccount == form.end())) ||
                (clearNickServ && (replaceNickServ || form.find("clear_nickserv_password")->second != "1")) ||
                (editNickServ && (account == form.end() || !form.contains("nickserv_revision"))) ||
                (clear && (replace || form.find("clear_password")->second != "1")) ||
                ((replace || clear) && !form.contains("password_revision")) ||
                (originals != 0 && originals != 4) ||
                (form.contains("original_tls") && form.find("original_tls")->second != "0" && form.find("original_tls")->second != "1") ||
                request.form_.count("server") != 1 || request.form_.count("host") != 1 ||
                request.form_.count("port") != 1 || request.form_.count("nickname") != 1 || request.form_.count("csrf") != 1 ||
                (request.form_.contains("tls") && request.form_.find("tls")->second != "1"))
            {
                feedbackResponse(response, templates, 400, "Provide one server, host, port, TLS choice and nickname.", "/servers", "Servers"); return true;
            }
            if(request.form_.find("csrf")->second != context.csrfToken())
            {
                feedbackResponse(response, templates, 403, "The server form has expired. Refresh and try again."); return true;
            }
            try
            {
                std::optional<User::ConnectionSettings> original;
                if(originals) original = User::ConnectionSettings{form.find("original_host")->second, form.find("original_port")->second,
                    form.find("original_tls")->second == "1", form.find("original_nickname")->second};
                std::optional<User::PasswordEdit> passwordEdit;
                if(replace || clear) passwordEdit = User::PasswordEdit{replace ? password->second : "", form.find("password_revision")->second};
                std::optional<User::NickServEdit> nickServ;
                if(editNickServ)
                {
                    nickServ = User::NickServEdit{account->second, form.find("nickserv_revision")->second, std::nullopt};
                    if(clearNickServ || replaceNickServ) nickServ->password = replaceNickServ ? secret->second : "";
                }
                std::optional<User::StartupCommandsEdit> startup;
                if(form.contains("startup_commands"))
                {
                    StartupCommands commands(form.find("startup_commands")->second);
                    const auto &originalRevision = form.find("startup_revision")->second;
                    if(commands.revision() != originalRevision)
                        startup = User::StartupCommandsEdit{std::move(commands), originalRevision};
                }
                if(!Users::instance().user(context.userId())->editServer(form.find("server")->second,
                    {form.find("host")->second, form.find("port")->second, form.contains("tls"), form.find("nickname")->second},
                    std::move(original), std::move(passwordEdit), std::move(nickServ), std::move(startup)))
                {
                    feedbackResponse(response, templates, 409, "Another edit changed the same connection setting. Open the current settings before applying your change.", "/servers", "Servers");
                    return true;
                }
                redirect(response, templates, "/servers");
            }
            catch(const std::out_of_range &)
            { feedbackResponse(response, templates, 404, "Server not found.", "/servers", "Servers"); }
            catch(const StartupCommandError &error)
            { feedbackResponse(response, templates, 400, error.what(), "/servers", "Servers"); }
            catch(const std::invalid_argument &)
            { feedbackResponse(response, templates, 400, "Check the host, port and nickname. A server password must be valid UTF-8, at most 504 bytes, without control characters. NickServ fields must be UTF-8 tokens without spaces or controls and fit one IRC line.", "/servers", "Servers"); }
            catch(const std::exception &)
            { feedbackResponse(response, templates, 503, "The connection settings could not be saved. Try again.", "/servers", "Servers"); }
            return true;
        }

        bool setServerConnection(const WebTemplates &templates, bool desired, HttpConnection &, const HttpRequest &request, HttpResponse &response)
        {
            if(!allowMethod(request, response, templates, HttpRequest::Method::POST)) return true;
            UserContext context;
            if(!context.authorize(sessionKeyFromRequest(request)))
            {
                feedbackResponse(response, templates, 401, "Sign in to control a server connection."); return true;
            }
            if(!request.queries_.empty() || !onlyParameters(request.form_, {"server", "csrf"}) ||
                request.form_.count("server") != 1 || request.form_.count("csrf") != 1)
            {
                feedbackResponse(response, templates, 400, "Provide one server.", "/servers", "Servers"); return true;
            }
            if(request.form_.find("csrf")->second != context.csrfToken())
            {
                feedbackResponse(response, templates, 403, "The server form has expired. Refresh and try again."); return true;
            }
            try
            {
                Users::instance().user(context.userId())->setServerConnection(request.form_.find("server")->second, desired);
                redirect(response, templates, "/servers");
            }
            catch(const std::out_of_range &)
            { feedbackResponse(response, templates, 404, "Server not found.", "/servers", "Servers"); }
            catch(const std::exception &)
            { feedbackResponse(response, templates, 503, "The connection choice could not be applied. Refresh and try again.", "/servers", "Servers"); }
            return true;
        }

        bool retryServerConnection(const WebTemplates &templates, HttpConnection &, const HttpRequest &request, HttpResponse &response)
        {
            if(!allowMethod(request, response, templates, HttpRequest::Method::POST)) return true;
            UserContext context;
            if(!context.authorize(sessionKeyFromRequest(request)))
            {
                feedbackResponse(response, templates, 401, "Sign in to retry a server connection."); return true;
            }
            if(!request.queries_.empty() || !onlyParameters(request.form_, {"server", "csrf", "retry_token"}) ||
                request.form_.count("server") != 1 || request.form_.count("csrf") != 1 ||
                request.form_.count("retry_token") != 1 || request.form_.find("retry_token")->second.empty() ||
                request.form_.find("retry_token")->second.size() > 256)
            {
                feedbackResponse(response, templates, 400, "Provide one server and retry token.", "/servers", "Servers"); return true;
            }
            if(request.form_.find("csrf")->second != context.csrfToken())
            {
                feedbackResponse(response, templates, 403, "The server form has expired. Refresh and try again."); return true;
            }
            try
            {
                Users::instance().user(context.userId())->retryServerConnection(request.form_.find("server")->second,
                    request.form_.find("retry_token")->second);
                redirect(response, templates, "/servers");
            }
            catch(const std::out_of_range &)
            { feedbackResponse(response, templates, 404, "Server not found.", "/servers", "Servers"); }
            catch(const std::exception &)
            { feedbackResponse(response, templates, 503, "The retry could not be applied. Refresh and try again.", "/servers", "Servers"); }
            return true;
        }
    }

    void registerServerRoutes(HttpServer &server, const WebTemplates &templates)
    {
        server.registerResourceProcessor("/servers", std::bind_front(showServers, std::cref(templates)));
        server.registerResourceProcessor("/server/rename", std::bind_front(renameServer, std::cref(templates)));
        server.registerResourceProcessor("/server/add", std::bind_front(addServer, std::cref(templates)));
        server.registerResourceProcessor("/server/edit", std::bind_front(editServer, std::cref(templates)));
        server.registerResourceProcessor("/server/connect", std::bind_front(setServerConnection, std::cref(templates), true));
        server.registerResourceProcessor("/server/stop", std::bind_front(setServerConnection, std::cref(templates), false));
        server.registerResourceProcessor("/server/retry", std::bind_front(retryServerConnection, std::cref(templates)));
    }

    void writeServerLabel(rapidjson::Writer<rapidjson::StringBuffer> &json, const User::Server &server)
    {
        json.Key("key"); json.String(server.name_);
        json.Key("name"); json.String(server.displayName_);
        if(server.label_ != server.displayName_) { json.Key("label"); json.String(server.label_); }
    }

    TemplateData serverIdentityData(const User::Server &server, const UserContext &context)
    {
        TemplateData view("server_key", server.name_);
        view.set("server_label", server.label_);
        view.set("csrf", context.csrfToken());
        return view;
    }

    void writeServerNames(rapidjson::Writer<rapidjson::StringBuffer> &json, const User &user,
        const UserContext &context, const WebTemplates &templates, int64_t knownServers, bool includeSettings)
    {
        const auto servers = user.servers();
        json.Key("server_names"); json.StartArray();
        for(const auto &server : servers)
        {
            json.StartObject();
            writeServerLabel(json, server);
            json.Key("edit_revision"); json.String(server.editRevision_);
            if(includeSettings)
            {
                json.Key("settings"); json.StartObject();
                json.Key("host"); json.String(server.host_);
                json.Key("port"); json.String(std::to_string(server.port_));
                json.Key("tls"); json.String(server.ssl_ ? "1" : "0");
                json.Key("nickname"); json.String(server.nicknames_.front());
                json.EndObject();
                json.Key("password_set"); json.Bool(!server.connectionOptions_.serverPassword_.empty());
                json.Key("password_revision"); json.String(server.passwordRevision_);
                json.Key("nickserv_account"); json.String(server.connectionOptions_.nickServ_.account);
                json.Key("nickserv_password_set"); json.Bool(!server.connectionOptions_.nickServ_.password.empty());
                json.Key("nickserv_revision"); json.String(server.nickServRevision_);
                json.Key("startup_commands"); json.String(server.connectionOptions_.startupCommands_.text());
                json.Key("startup_revision"); json.String(server.connectionOptions_.startupCommands_.revision());
            }
            json.Key("desired_connection"); json.Bool(server.desiredConnection_);
            json.Key("connection_state"); json.String(serverConnectionState(server.connectionInfo_));
            json.Key("connection_status"); json.String(serverConnectionStatus(server.connectionInfo_));
            json.Key("connection_diagnostic"); json.String(server.connectionInfo_.diagnostic_);
            json.Key("retry_token"); json.String(server.connectionInfo_.retryToken_);
            if(static_cast<uint64_t>(knownServers) != servers.size())
            {
                json.Key("row_html"); json.String(templates.render("server_row", serverRowData(server, context)));
                json.Key("join_html"); json.String(templates.render("server_join", serverIdentityData(server, context)));
            }
            json.EndObject();
        }
        json.EndArray();
    }
}
