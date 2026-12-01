#include "Common.h"

#include "WebSendRoutes.h"

#include "HttpServer.h"
#include "RapidJson.h"
#include "User.h"
#include "WebConversation.h"
#include "WebRequests.h"
#include "WebResponses.h"

namespace SudaGureum
{
    namespace
    {
        bool sendAvailability(const WebTemplates &templates, const HttpRequest &request, HttpResponse &response)
        {
            if(!allowMethod(request, response, templates, HttpRequest::Method::GET)) return true;
            UserContext context;
            if(!context.authorize(sessionKeyFromRequest(request)))
            {
                jsonErrorResponse(response, 401, "Sign in to continue."); return true;
            }
            uint64_t after = 0;
            if(!onlyParameters(request.queries_, {"channel", "after"}) || !knownBoundary(request.queries_, "after", after))
            {
                jsonErrorResponse(response, 400, "Invalid send revision."); return true;
            }
            auto user = Users::instance().user(context.userId());
            const auto conversation = resolveJsonConversation(*user, request.queries_, response);
            if(!conversation) return true;
            const auto &server = conversation->server_;
            const auto &channel = conversation->channel_.channel_;
            rapidjson::StringBuffer buffer;
            rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
            json.StartObject();
            json.Key("available"); json.Bool(user->sendAvailable(server.name_, channel));
            json.Key("feedback"); json.String(user->sendFeedback(server.name_, channel));
            const auto [revision, changes] = user->sendChanges(server.name_, channel, after);
            json.Key("revision"); json.String(std::to_string(revision));
            json.Key("changed_ids"); json.StartArray();
            for(const auto &id : changes) json.String(id);
            json.EndArray();
            json.Key("error"); json.String(""); json.EndObject();
            jsonResponse(response, 200, {buffer.GetString(), buffer.GetSize()});
            return true;
        }
    }

    void registerSendRoutes(HttpServer &server, const WebTemplates &templates)
    {
        server.registerResourceProcessor("/send-availability",
            [&templates](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            { return sendAvailability(templates, request, response); });
    }
}
