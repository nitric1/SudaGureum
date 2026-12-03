#include "Common.h"

#include "WebChannelRoutes.h"

#include "HttpServer.h"
#include "Session.h"
#include "WebConversation.h"
#include "WebRequests.h"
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

        bool joinChannel(const WebTemplates &templates, HttpConnection &, const HttpRequest &request, HttpResponse &response)
        {
            if(!allowMethod(request, response, templates, HttpRequest::Method::POST)) return true;
            UserContext context;
            if(!context.authorize(sessionKeyFromRequest(request)))
            {
                feedbackResponse(response, templates, 401, "Sign in to join a channel."); return true;
            }
            const auto mode = request.form_.find("mode");
            const bool composer = mode != request.form_.end();
            if(!request.queries_.empty() || !onlyParameters(request.form_, {"server", "name", "key", "csrf", "mode"}) ||
                (composer && (mode->second != "composer" || !request.form_.count("server") || request.form_.count("key"))) ||
                request.form_.count("name") != 1 || request.form_.count("csrf") != 1)
            {
                feedbackResponse(response, templates, 400, "Provide one channel name.", "/channels", "Channels"); return true;
            }
            if(request.form_.find("csrf")->second != context.csrfToken())
            {
                feedbackResponse(response, templates, 403, "The join form has expired. Refresh and try again."); return true;
            }
            try
            {
                auto user = Users::instance().user(context.userId());
                const auto key = request.form_.find("key");
                const auto target = request.form_.find("server");
                std::string serverName;
                if(target == request.form_.end())
                {
                    const auto profiles = user->servers();
                    if(profiles.size() != 1)
                    {
                        feedbackResponse(response, templates, 400, "Choose an IRC server to join this channel.", "/channels", "Channels");
                        return true;
                    }
                    serverName = profiles.begin()->name_;
                }
                else serverName = target->second;
                const auto channel = user->joinServerChannel(serverName, request.form_.find("name")->second,
                    key == request.form_.end() ? std::string{} : key->second,
                    composer ? User::JoinMode::Composer : User::JoinMode::ProtectedForm);
                redirect(response, templates, historyUrl(channel.id_).c_str());
            }
            catch(const User::ChannelJoinRequiresForm &required)
            {
                const auto target = required.retry_ ? "/channels#retry-join-" + std::to_string(required.channelId_) :
                    historyUrl(required.channelId_) + "#rejoin-channel";
                feedbackResponse(response, templates, 409, "Use the protected channel form to retry or rejoin this channel.",
                    target, required.retry_ ? "Open retry form" : "Open rejoin form");
            }
            catch(const std::out_of_range &)
            {
                feedbackResponse(response, templates, 404, "Server not found.", "/servers", "Servers");
            }
            catch(const std::domain_error &)
            {
                feedbackResponse(response, templates, 409, "The previous departure is still awaiting IRC confirmation. Try joining again after it finishes.", "/channels", "Channels");
            }
            catch(const std::invalid_argument &)
            {
                feedbackResponse(response, templates, 400, composer ?
                    "Enter one valid channel name within this server's IRC byte limit. Use the protected Join form to enter a key." :
                    "Enter one valid UTF-8 channel name and optional key within the IRC byte limit, without spaces, commas, or protocol delimiters.",
                    "/channels", "Channels");
            }
            catch(const std::exception &)
            {
                feedbackResponse(response, templates, 503, "The channel could not be selected. Refresh the channel list and try again.", "/channels", "Channels");
            }
            return true;
        }

        bool rejoinChannel(const WebTemplates &templates, HttpConnection &, const HttpRequest &request, HttpResponse &response)
        {
            if(!allowMethod(request, response, templates, HttpRequest::Method::POST)) return true;
            UserContext context;
            if(!context.authorize(sessionKeyFromRequest(request)))
            {
                feedbackResponse(response, templates, 401, "Sign in to rejoin a channel."); return true;
            }
            if(!request.queries_.empty() || !onlyParameters(request.form_, {"channel", "key", "csrf"}) ||
                request.form_.count("channel") != 1 || request.form_.count("csrf") != 1)
            {
                feedbackResponse(response, templates, 400, "Provide one channel reference and an optional key."); return true;
            }
            if(request.form_.find("csrf")->second != context.csrfToken())
            {
                feedbackResponse(response, templates, 403, "The rejoin form has expired. Refresh and try again."); return true;
            }
            auto user = Users::instance().user(context.userId());
            const auto conversation = resolveJsonChannel(*user, request.form_, response);
            if(!conversation) return true;
            try
            {
                const auto key = request.form_.find("key");
                const auto channel = user->rejoinChannel(conversation->server_.name_, conversation->record_.id_,
                    key == request.form_.end() ? std::string{} : key->second);
                redirect(response, templates, historyUrl(channel.id_).c_str());
            }
            catch(const std::domain_error &)
            {
                feedbackResponse(response, templates, 409, "This channel or an equivalent membership is still selected or awaiting departure confirmation.", "/channels", "Channels");
            }
            catch(const std::invalid_argument &)
            {
                feedbackResponse(response, templates, 400, "The saved channel or supplied key cannot be used with this server.");
            }
            catch(const std::exception &)
            {
                feedbackResponse(response, templates, 503, "The channel could not be selected. Refresh and try again.");
            }
            return true;
        }

        bool partChannel(const WebTemplates &templates, HttpConnection &, const HttpRequest &request, HttpResponse &response)
        {
            if(!allowMethod(request, response, templates, HttpRequest::Method::POST)) return true;
            UserContext context;
            if(!context.authorize(sessionKeyFromRequest(request)))
            {
                feedbackResponse(response, templates, 401, "Sign in to leave a channel."); return true;
            }
            const auto mode = request.form_.find("mode");
            const auto revision = request.form_.find("membership_revision");
            const bool composer = mode != request.form_.end();
            if(!request.queries_.empty() || !onlyParameters(request.form_, {"channel", "csrf", "mode", "membership_revision"}) ||
                request.form_.count("channel") != 1 || request.form_.count("csrf") != 1 ||
                (composer ? (request.form_.count("mode") != 1 || mode->second != "composer" ||
                    request.form_.count("membership_revision") != 1 || revision->second.empty()) : revision != request.form_.end()))
            {
                feedbackResponse(response, templates, 400, "Provide one channel reference."); return true;
            }
            if(request.form_.find("csrf")->second != context.csrfToken())
            {
                feedbackResponse(response, templates, 403, "The leave form has expired. Refresh and try again."); return true;
            }
            auto user = Users::instance().user(context.userId());
            const auto conversation = resolveJsonChannel(*user, request.form_, response);
            if(!conversation) return true;
            try
            {
                const auto channel = user->partChannel(conversation->server_.name_, conversation->record_.id_,
                    composer ? std::optional(revision->second) : std::nullopt);
                if(composer) responseHeaders(response, 204, "text/html; charset=UTF-8");
                else redirect(response, templates, historyUrl(channel.id_).c_str());
            }
            catch(const std::domain_error &)
            {
                feedbackResponse(response, templates, 409, "The saved channel membership has changed. Review the current channel state before leaving.");
            }
            catch(const std::invalid_argument &)
            {
                feedbackResponse(response, templates, 404, "Channel not found.");
            }
            catch(const std::exception &)
            {
                feedbackResponse(response, templates, 503, "The channel could not be left. Refresh the channel and try again.");
            }
            return true;
        }
    }

    void registerChannelRoutes(HttpServer &server, const WebTemplates &templates)
    {
        server.registerResourceProcessor("/channels", std::bind_front(showChannels, std::cref(templates)));
        server.registerResourceProcessor("/join", std::bind_front(joinChannel, std::cref(templates)));
        server.registerResourceProcessor("/rejoin", std::bind_front(rejoinChannel, std::cref(templates)));
        server.registerResourceProcessor("/part", std::bind_front(partChannel, std::cref(templates)));
    }

    std::string historyUrl(std::optional<int64_t> channel, std::optional<int64_t> before)
    {
        std::string target = "/history";
        if(before) target += "?before=" + std::to_string(*before);
        if(channel) target += std::string(before ? "&" : "?") + "conversation=" + std::to_string(*channel);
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
        TemplateData rows(TemplateData::type::list), joins(TemplateData::type::list), peers(TemplateData::type::list);
        const auto snapshot = user.archive().unreadState(0);
        view.set("unread_revision", std::to_string(snapshot.unread_.revision_));
        for(const auto &server : user.servers())
        {
            for(const auto &channel : server.catalog_.channels_)
            {
                const auto unread = std::ranges::find(snapshot.unread_.conversations_, channel.id_, &ConversationUnread::conversationId_);
                rows.push_back(channelRowData(context, server, channel, unread == snapshot.unread_.conversations_.end() ? 0 : unread->count_,
                    user.membershipInfo(server.name_, channel.channel_)));
            }
            for(const auto &record : snapshot.catalog_)
                if(record.serverName_ == server.name_ && record.kind_ == ConversationKind::Peer)
                {
                    auto peer = serverIdentityData(server, context);
                    peer.set("conversation_id", std::to_string(record.id_));
                    peer.set("conversation_target", record.target_);
                    peer.set("history_url", historyUrl(record.id_));
                    const auto unread = std::ranges::find(snapshot.unread_.conversations_, record.id_, &ConversationUnread::conversationId_);
                    peer.set("unread", std::to_string(unread == snapshot.unread_.conversations_.end() ? 0 : unread->count_));
                    peers.push_back(peer);
                }
            joins.push_back(serverIdentityData(server, context));
        }
        view.set("channels", rows);
        view.set("has_peers", !peers.is_empty_list());
        view.set("peers", peers);
        view.set("server_joins", joins);
        return view;
    }
}
