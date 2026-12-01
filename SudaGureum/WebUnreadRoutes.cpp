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
            ChannelUnread unread_;
            TemplateData view_;
        };

        std::vector<UnreadListRow> unreadListRows(const User::ServerSet &servers, const UnreadSnapshot &snapshot)
        {
            std::unordered_map<int64_t, const ChannelUnread *> counts;
            for(const auto &unread : snapshot.channels_)
                if(unread.count_ > 0) counts.emplace(unread.channelId_, &unread);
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
                json.Key("channel"); json.String(std::to_string(row.unread_.channelId_));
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
                const auto snapshot = user->archive().unreadCounts();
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
            if(!request.queries_.empty() || !onlyParameters(request.form_, {"channel", "displayed", "csrf"}) ||
                request.form_.count("channel") != 1 || request.form_.count("displayed") != 1 || request.form_.count("csrf") != 1)
            {
                jsonErrorResponse(response, 400, "Provide one channel and displayed message boundary."); return true;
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
                const auto saved = user->archive().acknowledgeRead(conversation->server_.name_, conversation->channel_.id_, displayed);
                if(!saved)
                {
                    jsonErrorResponse(response, 400, "The displayed message does not belong to this channel."); return true;
                }
                rapidjson::StringBuffer buffer;
                rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
                json.StartObject();
                const auto &channel = saved->channels_.front();
                json.Key("unread_scope"); json.String(context.unreadScope());
                json.Key("channel"); json.String(std::to_string(channel.channelId_));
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
        const UserContext &context, const UnreadSnapshot &snapshot, int64_t knownThrough, const WebTemplates &templates)
    {
        const auto servers = user.servers();
        std::unordered_map<int64_t, std::pair<const User::Server *, const ChannelRecord *>> catalog;
        for(const auto &server : servers)
            for(const auto &channel : server.catalog_.channels_)
                catalog.emplace(channel.id_, std::pair(&server, &channel));
        json.Key("unread_scope"); json.String(context.unreadScope());
        json.Key("unread_revision"); json.String(std::to_string(snapshot.revision_));
        json.Key("channels"); json.StartArray();
        for(const auto &unread : snapshot.channels_)
        {
            json.StartObject();
            json.Key("channel"); json.String(std::to_string(unread.channelId_));
            json.Key("read_position"); json.String(std::to_string(unread.readPosition_));
            json.Key("unread"); json.String(std::to_string(unread.count_));
            if(auto found = catalog.find(unread.channelId_); found != catalog.end())
            {
                const auto [server, channel] = found->second;
                const auto membership = user.membershipInfo(server->name_, channel->channel_);
                json.Key("membership_status"); json.String(membershipStatusText(membership));
                json.Key("join_retry"); json.Bool(membership.state_ == User::MembershipInfo::Refused);
                if(unread.channelId_ > knownThrough)
                {
                    json.Key("row_html"); json.String(channelListRowHtml(context, *server, *channel, unread.count_, membership, templates));
                }
            }
            json.EndObject();
        }
        json.EndArray();
    }
}
