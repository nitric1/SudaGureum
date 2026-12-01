#include "Common.h"

#include "WebServerRoutes.h"
#include "HttpServer.h"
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
    }

    void registerServerRoutes(HttpServer &server, const WebTemplates &templates)
    {
        server.registerResourceProcessor("/servers", std::bind_front(showServers, std::cref(templates)));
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
