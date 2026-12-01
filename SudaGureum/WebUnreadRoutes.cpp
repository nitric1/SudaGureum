#include "Common.h"

#include "WebUnreadRoutes.h"

#include "HttpServer.h"
#include "User.h"
#include "WebChannelRoutes.h"
#include "WebRequests.h"
#include "WebResponses.h"
#include "WebServerRoutes.h"
#include "WebTemplates.h"

namespace SudaGureum
{
    namespace
    {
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
    }

    void registerUnreadRoutes(HttpServer &server, const WebTemplates &templates)
    {
        server.registerResourceProcessor("/unread", std::bind_front(showUnreadCatalog, std::cref(templates)));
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
