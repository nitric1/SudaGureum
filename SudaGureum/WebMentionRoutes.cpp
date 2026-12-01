#include "Common.h"

#include "WebMentionRoutes.h"

#include "HttpServer.h"
#include "IrcParser.h"
#include "User.h"
#include "WebChannelRoutes.h"
#include "WebRequests.h"
#include "WebResponses.h"
#include "WebTemplates.h"

namespace SudaGureum
{
    namespace
    {
        bool mentionList(const HttpRequest &request, HttpResponse &response, const WebTemplates &templates, bool updates)
        {
            if(!allowMethod(request, response, templates, HttpRequest::Method::GET)) return true;
            UserContext context;
            if(!context.authorize(sessionKeyFromRequest(request)))
            {
                if(updates) jsonErrorResponse(response, 401, "Sign in to continue.");
                else redirect(response, templates, "/login");
                return true;
            }
            int64_t before = 0;
            if(!onlyParameters(request.queries_, {"before"}) || !positiveBoundary(request.queries_, "before", before))
            {
                if(updates) jsonErrorResponse(response, 400, "Invalid mention cursor.");
                else feedbackResponse(response, templates, 400, "Invalid mention cursor.", "/mentions", "Unread mentions");
                return true;
            }
            const auto user = Users::instance().user(context.userId());
            const auto snapshot = user->archive().unreadMentions(50,
                before ? std::optional(before) : std::nullopt);
            const auto servers = user->servers();
            TemplateData rows(TemplateData::type::list);
            for(const auto &mention : snapshot.mentions_)
            {
                const auto server = servers.find(mention.serverName_);
                if(server == servers.end()) continue;
                const auto id = std::to_string(mention.id_);
                const auto channel = std::to_string(mention.conversationId_);
                const auto action = ircActionText(mention.message_);
                TemplateData row("message_id", id);
                row.set("conversation_id", channel);
                row.set("history_url", historyUrl(mention.conversationId_) + "&message=" + id + "#message-" + id);
                row.set("server_label", server->label_);
                row.set("channel_name", mention.channel_);
                row.set("nickname", mention.nickname_);
                row.set("action", action.has_value());
                row.set("message", action ? std::string(*action) : mention.message_);
                rows.push_back(row);
            }
            const std::string older = snapshot.more_ ? "/mentions?before=" + std::to_string(snapshot.mentions_.back().id_) : "";
            TemplateData view("user_id", context.userId());
            view.set("unread_scope", context.unreadScope());
            view.set("unread_revision", std::to_string(snapshot.revision_));
            view.set("mentions", rows);
            view.set("has_mentions", !rows.is_empty_list());
            view.set("earlier", before != 0);
            view.set("older", older);
            view.set("has_older", !older.empty());
            if(updates)
            {
                rapidjson::StringBuffer buffer;
                rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
                json.StartObject();
                json.Key("unread_scope"); json.String(context.unreadScope());
                json.Key("unread_revision"); json.String(std::to_string(snapshot.revision_));
                json.Key("rows_html"); json.String(rows.is_empty_list() ? std::string{} : templates.render("mention_rows", view));
                json.Key("older"); json.String(older);
                json.EndObject();
                jsonResponse(response, 200, {buffer.GetString(), buffer.GetSize()});
            }
            else
            {
                templateResponse(response, templates, 200, "mentions", view);
                response.headers_["Content-Security-Policy"] = "default-src 'none'; script-src 'self'; connect-src 'self';"
                    " form-action 'self'; frame-ancestors 'none'; base-uri 'none'";
            }
            return true;
        }
    }

    void registerMentionRoutes(HttpServer &server, const WebTemplates &templates)
    {
        server.registerResourceProcessor("/mentions",
            [&templates](HttpConnection &, const HttpRequest &request, HttpResponse &response) { return mentionList(request, response, templates, false); });
        server.registerResourceProcessor("/mentions/updates",
            [&templates](HttpConnection &, const HttpRequest &request, HttpResponse &response) { return mentionList(request, response, templates, true); });
    }
}
