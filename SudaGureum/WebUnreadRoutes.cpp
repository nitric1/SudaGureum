#include "Common.h"

#include "WebUnreadRoutes.h"

#include "HttpServer.h"
#include "User.h"
#include "WebChannelRoutes.h"
#include "WebConversation.h"
#include "WebRequests.h"
#include "WebResponses.h"
#include "WebServerRoutes.h"
#include "WebTemplates.h"

namespace SudaGureum
{
    namespace
    {
        TemplateData unreadRowData(const User::Server &server, const ChannelRecord &channel, int64_t unread)
        {
            TemplateData view("server_key", server.name_);
            view.set("server_label", server.label_);
            view.set("channel_id", std::to_string(channel.id_));
            view.set("channel_name", channel.channel_);
            view.set("history_url", historyUrl(channel.id_));
            view.set("unread", std::to_string(unread));
            return view;
        }

        struct UnreadListRow
        {
            ConversationUnread unread_;
            TemplateData view_;
        };

        std::vector<UnreadListRow> unreadListRows(const User::ServerSet &servers, const UnreadSnapshot &snapshot)
        {
            std::unordered_map<int64_t, const ConversationUnread *> counts;
            for(const auto &unread : snapshot.conversations_)
                if(unread.count_ > 0) counts.emplace(unread.conversationId_, &unread);
            std::vector<UnreadListRow> rows;
            rows.reserve(counts.size());
            for(const auto &server : servers)
            {
                for(const auto &channel : server.catalog_.channels_)
                {
                    const auto count = counts.find(channel.id_);
                    if(count != counts.end())
                        rows.push_back({*count->second, unreadRowData(server, channel, count->second->count_)});
                }
            }
            return rows;
        }

        TemplateData unreadListData(User &user, const UserContext &context)
        {
            TemplateData view("user_id", context.userId());
            view.set("unread_scope", context.unreadScope());
            const auto snapshot = user.archive().unreadCounts();
            view.set("unread_revision", std::to_string(snapshot.revision_));
            const auto unreadRows = unreadListRows(user.servers(), snapshot);
            TemplateData rows(TemplateData::type::list);
            for(const auto &row : unreadRows) rows.push_back(row.view_);
            view.set("channels", rows);
            view.set("has_unread", !unreadRows.empty());
            return view;
        }

        void writeUnreadListSnapshot(rapidjson::Writer<rapidjson::StringBuffer> &json, User &user,
            const UserContext &context, const UnreadSnapshot &snapshot, const WebTemplates &templates)
        {
            const auto servers = user.servers();
            json.Key("unread_scope"); json.String(context.unreadScope());
            json.Key("unread_revision"); json.String(std::to_string(snapshot.revision_));
            json.Key("channels"); json.StartArray();
            for(const auto &row : unreadListRows(servers, snapshot))
            {
                json.StartObject();
                json.Key("channel"); json.String(std::to_string(row.unread_.conversationId_));
                json.Key("read_position"); json.String(std::to_string(row.unread_.readPosition_));
                json.Key("unread"); json.String(std::to_string(row.unread_.count_));
                json.Key("row_html"); json.String(templates.render("unread_row", row.view_));
                json.EndObject();
            }
            json.EndArray();
            json.Key("server_names"); json.StartArray();
            for(const auto &server : servers)
            {
                json.StartObject();
                writeServerLabel(json, server);
                json.EndObject();
            }
            json.EndArray();
        }

        bool showUnreadCatalog(const WebTemplates &templates, HttpConnection &, const HttpRequest &request, HttpResponse &response)
        {
            if(!allowMethod(request, response, templates, HttpRequest::Method::GET)) return true;
            UserContext context;
            if(!context.authorize(sessionKeyFromRequest(request)))
            {
                jsonErrorResponse(response, 401, "Sign in to continue."); return true;
            }
            int64_t knownThrough = 0, knownServers = 0;
            const auto settings = request.queries_.find("settings");
            if(!onlyParameters(request.queries_, {"known_through", "known_servers", "settings"}) ||
                (settings != request.queries_.end() && settings->second != "1") ||
                !knownBoundary(request.queries_, "known_through", knownThrough) ||
                !knownBoundary(request.queries_, "known_servers", knownServers))
            {
                jsonErrorResponse(response, 400, "Invalid channel list boundary."); return true;
            }
            try
            {
                auto user = Users::instance().user(context.userId());
                const auto snapshot = user->archive().unreadState(0);
                rapidjson::StringBuffer buffer;
                rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
                json.StartObject();
                writeUnreadSnapshot(json, *user, context, snapshot, knownThrough, templates);
                writeServerNames(json, *user, context, templates, knownServers, settings != request.queries_.end());
                json.Key("error"); json.String(""); json.EndObject();
                jsonResponse(response, 200, {buffer.GetString(), buffer.GetSize()});
            }
            catch(const std::exception &)
            { jsonErrorResponse(response, 503, "Channel counts are temporarily unavailable."); }
            return true;
        }

        bool showUnreadChannels(const WebTemplates &templates, HttpConnection &, const HttpRequest &request, HttpResponse &response)
        {
            if(!allowMethod(request, response, templates, HttpRequest::Method::GET)) return true;
            UserContext context;
            if(!context.authorize(sessionKeyFromRequest(request)))
            {
                redirect(response, templates, "/login"); return true;
            }
            if(!request.queries_.empty())
            {
                feedbackResponse(response, templates, 400, "This unread channel list link is invalid."); return true;
            }
            auto user = Users::instance().user(context.userId());
            templateResponse(response, templates, 200, "unread_channels", unreadListData(*user, context));
            response.headers_["Content-Security-Policy"] = "default-src 'none'; script-src 'self'; connect-src 'self';"
                " form-action 'self'; frame-ancestors 'none'; base-uri 'none'";
            return true;
        }

        bool showUnreadChannelUpdates(const WebTemplates &templates, HttpConnection &, const HttpRequest &request, HttpResponse &response)
        {
            if(!allowMethod(request, response, templates, HttpRequest::Method::GET)) return true;
            UserContext context;
            if(!context.authorize(sessionKeyFromRequest(request)))
            {
                jsonErrorResponse(response, 401, "Sign in to continue."); return true;
            }
            if(!request.queries_.empty())
            {
                jsonErrorResponse(response, 400, "This unread channel list link is invalid."); return true;
            }
            try
            {
                auto user = Users::instance().user(context.userId());
                const auto snapshot = user->archive().unreadCounts();
                rapidjson::StringBuffer buffer;
                rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
                json.StartObject();
                writeUnreadListSnapshot(json, *user, context, snapshot, templates);
                json.Key("error"); json.String(""); json.EndObject();
                jsonResponse(response, 200, {buffer.GetString(), buffer.GetSize()});
            }
            catch(const std::exception &)
            { jsonErrorResponse(response, 503, "Unread channels are temporarily unavailable."); }
            return true;
        }

        bool acknowledgeRead(const WebTemplates &templates, HttpConnection &, const HttpRequest &request, HttpResponse &response)
        {
            if(!allowMethod(request, response, templates, HttpRequest::Method::POST)) return true;
            UserContext context;
            if(!context.authorize(sessionKeyFromRequest(request)))
            {
                jsonErrorResponse(response, 401, "Sign in to continue."); return true;
            }
            if(!request.queries_.empty() || !onlyParameters(request.form_, {"conversation", "displayed", "csrf"}) ||
                request.form_.count("conversation") != 1 || request.form_.count("displayed") != 1 || request.form_.count("csrf") != 1)
            {
                jsonErrorResponse(response, 400, "Provide one conversation and displayed message boundary."); return true;
            }
            if(request.form_.find("csrf")->second != context.csrfToken())
            {
                jsonErrorResponse(response, 403, "The page has expired. Refresh and try again."); return true;
            }
            int64_t displayed = 0;
            if(!positiveBoundary(request.form_, "displayed", displayed))
            {
                jsonErrorResponse(response, 400, "Invalid displayed message boundary."); return true;
            }
            try
            {
                auto user = Users::instance().user(context.userId());
                const auto conversation = resolveJsonConversation(*user, request.form_, response);
                if(!conversation) return true;
                const auto saved = user->archive().acknowledgeRead(conversation->server_.name_, conversation->record_.id_, displayed);
                if(!saved)
                {
                    jsonErrorResponse(response, 400, "The displayed message does not belong to this conversation."); return true;
                }
                rapidjson::StringBuffer buffer;
                rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
                json.StartObject();
                const auto &channel = saved->conversations_.front();
                json.Key("unread_scope"); json.String(context.unreadScope());
                json.Key("conversation"); json.String(std::to_string(channel.conversationId_));
                json.Key("read_position"); json.String(std::to_string(channel.readPosition_));
                json.Key("unread"); json.String(std::to_string(channel.count_));
                json.Key("unread_revision"); json.String(std::to_string(saved->revision_));
                json.Key("error"); json.String(""); json.EndObject();
                jsonResponse(response, 200, {buffer.GetString(), buffer.GetSize()});
            }
            catch(const std::exception &)
            { jsonErrorResponse(response, 503, "Reading progress could not be saved. Try again."); }
            return true;
        }
    }

    void registerUnreadRoutes(HttpServer &server, const WebTemplates &templates)
    {
        server.registerResourceProcessor("/unread", std::bind_front(showUnreadCatalog, std::cref(templates)));
        server.registerResourceProcessor("/unread-channels", std::bind_front(showUnreadChannels, std::cref(templates)));
        server.registerResourceProcessor("/unread-channels/updates", std::bind_front(showUnreadChannelUpdates, std::cref(templates)));
        server.registerResourceProcessor("/read", std::bind_front(acknowledgeRead, std::cref(templates)));
    }

    void writeUnreadSnapshot(rapidjson::Writer<rapidjson::StringBuffer> &json, User &user,
        const UserContext &context, const AccountUnreadSnapshot &snapshot, int64_t knownThrough, const WebTemplates &templates)
    {
        const auto servers = user.servers();
        json.Key("unread_scope"); json.String(context.unreadScope());
        json.Key("unread_revision"); json.String(std::to_string(snapshot.unread_.revision_));
        json.Key("conversations"); json.StartArray();
        for(const auto &record : snapshot.catalog_)
        {
            const auto server = servers.find(record.serverName_);
            if(server == servers.end() || server->name_ != record.serverName_) continue;
            const auto unread = std::ranges::find(snapshot.unread_.conversations_, record.id_, &ConversationUnread::conversationId_);
            if(unread == snapshot.unread_.conversations_.end()) continue;
            json.StartObject();
            json.Key("server"); json.String(record.serverName_);
            json.Key("conversation"); json.String(std::to_string(record.id_));
            json.Key("kind"); json.String(record.kind_ == ConversationKind::Channel ? "channel" : "peer");
            json.Key("target"); json.String(record.target_);
            json.Key("read_position"); json.String(std::to_string(unread->readPosition_));
            json.Key("unread"); json.String(std::to_string(unread->count_));
            if(record.kind_ == ConversationKind::Channel)
            {
                const auto membership = user.membershipInfo(record.serverName_, record.target_);
                json.Key("membership_status"); json.String(membershipStatusText(membership));
                json.Key("join_retry"); json.Bool(membership.state_ == User::MembershipInfo::Refused);
                if(record.id_ > knownThrough)
                {
                    const ChannelRecord channel{record.id_, record.target_, *record.desiredMembership_, record.readPosition_};
                    json.Key("row_html"); json.String(channelListRowHtml(context, *server, channel, unread->count_, membership, templates));
                }
            }
            else if(record.id_ > knownThrough)
            {
                auto peer = serverIdentityData(*server, context);
                peer.set("conversation_id", std::to_string(record.id_));
                peer.set("conversation_target", record.target_);
                peer.set("history_url", historyUrl(record.id_));
                peer.set("unread", std::to_string(unread->count_));
                json.Key("row_html"); json.String(templates.render("peer_row", peer));
            }
            json.EndObject();
        }
        json.EndArray();
    }
}
