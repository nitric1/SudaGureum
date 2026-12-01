#include "Common.h"

#include "WebChannelRoutes.h"

#include "HttpServer.h"
#include "Session.h"
#include "WebResponses.h"
#include "WebServerRoutes.h"

namespace SudaGureum
{
    namespace
    {
        TemplateData channelRowData(const UserContext &context, const User::Server &server,
            const ChannelRecord &channel, int64_t unread, const User::MembershipInfo &membership)
        {
            auto view = serverIdentityData(server, context);
            view.set("channel_id", std::to_string(channel.id_));
            view.set("channel_name", channel.channel_);
            view.set("history_url", historyUrl(channel.id_));
            view.set("unread", std::to_string(unread));
            view.set("membership_status", membershipStatusText(membership));
            view.set("join_retry", membership.state_ == User::MembershipInfo::Refused);
            return view;
        }

        bool showChannels(const WebTemplates &templates, HttpConnection &, const HttpRequest &request, HttpResponse &response)
        {
            if(!allowMethod(request, response, templates, HttpRequest::Method::GET)) return true;
            UserContext context;
            if(!context.authorize(sessionKeyFromRequest(request)))
            {
                redirect(response, templates, "/login"); return true;
            }
            if(!request.queries_.empty())
            {
                feedbackResponse(response, templates, 400, "This channel list link is invalid."); return true;
            }
            auto user = Users::instance().user(context.userId());
            templateResponse(response, templates, 200, "channels", channelListData(*user, context));
            response.headers_["Content-Security-Policy"] = "default-src 'none'; script-src 'self'; connect-src 'self';"
                " form-action 'self'; frame-ancestors 'none'; base-uri 'none'";
            return true;
        }
    }

    void registerChannelRoutes(HttpServer &server, const WebTemplates &templates)
    {
        server.registerResourceProcessor("/channels", std::bind_front(showChannels, std::cref(templates)));
    }

    std::string historyUrl(std::optional<int64_t> channel, std::optional<int64_t> before)
    {
        std::string target = "/history";
        if(before) target += "?before=" + std::to_string(*before);
        if(channel) target += std::string(before ? "&" : "?") + "channel=" + std::to_string(*channel);
        return target;
    }

    std::string membershipStatusText(const User::MembershipInfo &info)
    {
        switch(info.state_)
        {
        case User::MembershipInfo::Joined: return "Joined";
        case User::MembershipInfo::Refused: return "Join refused: " + info.reason_;
        case User::MembershipInfo::Leaving: return "Leaving";
        case User::MembershipInfo::Archived: return "Archived";
        case User::MembershipInfo::Stopped: return "Server stopped";
        default: return info.reason_.empty() ? "Joining" : "Joining: " + info.reason_ + " Retrying automatically.";
        }
    }

    std::string channelListRowHtml(const UserContext &context, const User::Server &server,
        const ChannelRecord &channel, int64_t unread, const User::MembershipInfo &membership, const WebTemplates &templates)
    {
        return templates.render("channel_row", channelRowData(context, server, channel, unread, membership));
    }

    TemplateData channelListData(User &user, const UserContext &context)
    {
        TemplateData view("user_id", context.userId());
        view.set("unread_scope", context.unreadScope());
        TemplateData rows(TemplateData::type::list), joins(TemplateData::type::list);
        const auto snapshot = user.archive().unreadCounts();
        view.set("unread_revision", std::to_string(snapshot.revision_));
        for(const auto &server : user.servers())
        {
            for(const auto &channel : server.catalog_.channels_)
            {
                const auto unread = std::ranges::find(snapshot.channels_, channel.id_, &ChannelUnread::channelId_);
                rows.push_back(channelRowData(context, server, channel, unread == snapshot.channels_.end() ? 0 : unread->count_,
                    user.membershipInfo(server.name_, channel.channel_)));
            }
            joins.push_back(serverIdentityData(server, context));
        }
        view.set("channels", rows);
        view.set("server_joins", joins);
        return view;
    }
}
