#include "Common.h"

#include "WebSendRoutes.h"

#include "HttpServer.h"
#include "RapidJson.h"
#include "User.h"
#include "Session.h"
#include "WebConversation.h"
#include "WebRequests.h"
#include "WebResponses.h"

namespace SudaGureum
{
    namespace
    {
        void submissionResponse(HttpResponse &response, uint16_t status, const std::optional<Submission> &submission,
            const std::string &error)
        {
            rapidjson::StringBuffer buffer;
            rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
            json.StartObject();
            json.Key("error"); json.String(error);
            if(submission) submission->writeResult(json);
            json.EndObject();
            jsonResponse(response, status, {buffer.GetString(), buffer.GetSize()});
        }

        bool sendAvailability(const WebTemplates &templates, const HttpRequest &request, HttpResponse &response)
        {
            if(!allowMethod(request, response, templates, HttpRequest::Method::GET)) return true;
            UserContext context;
            if(!context.authorize(sessionKeyFromRequest(request)))
            {
                jsonErrorResponse(response, 401, "Sign in to continue."); return true;
            }
            uint64_t after = 0;
            if(!onlyParameters(request.queries_, {"conversation", "after"}) || !knownBoundary(request.queries_, "after", after))
            {
                jsonErrorResponse(response, 400, "Invalid send revision."); return true;
            }
            auto user = Users::instance().user(context.userId());
            const auto conversation = resolveJsonConversation(*user, request.queries_, response);
            if(!conversation) return true;
            const auto &server = conversation->server_;
            const auto &channel = conversation->record_.target_;
            rapidjson::StringBuffer buffer;
            rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
            json.StartObject();
            json.Key("available"); json.Bool(user->sendAvailable(server.name_, conversation->record_.id_));
            json.Key("feedback"); json.String(user->sendFeedback(server.name_, conversation->record_.id_));
            const auto [revision, changes] = user->sendChanges(server.name_, conversation->record_.id_, after);
            json.Key("revision"); json.String(std::to_string(revision));
            json.Key("changed_ids"); json.StartArray();
            for(const auto &id : changes) json.String(id);
            json.EndArray();
            json.Key("error"); json.String(""); json.EndObject();
            jsonResponse(response, 200, {buffer.GetString(), buffer.GetSize()});
            return true;
        }

        bool sendMessage(const WebTemplates &templates, const HttpRequest &request, HttpResponse &response)
        {
            if(!allowMethod(request, response, templates, HttpRequest::Method::POST)) return true;
            UserContext context;
            if(!context.authorize(sessionKeyFromRequest(request)))
            {
                jsonErrorResponse(response, 401, "Sign in to send."); return true;
            }
            if(!request.queries_.empty() || !onlyParameters(request.form_, {"conversation", "id", "text", "csrf"}) ||
                request.form_.count("id") != 1 || request.form_.count("text") != 1 || request.form_.count("csrf") != 1)
            {
                jsonErrorResponse(response, 400, "Provide one message and submission ID."); return true;
            }
            if(request.form_.find("csrf")->second != context.csrfToken())
            {
                jsonErrorResponse(response, 403, "The send form has expired. Refresh and try again."); return true;
            }
            const auto &id = request.form_.find("id")->second;
            const auto &text = request.form_.find("text")->second;
            auto user = Users::instance().user(context.userId());
            const auto conversation = resolveJsonConversation(*user, request.form_, response);
            if(!conversation) return true;
            const auto &channel = conversation->record_.target_;
            if(!Submission::validId(id) || !Submission::validText(channel, text))
            {
                jsonErrorResponse(response, 400,
                    "Enter one nonempty UTF-8 line within the IRC byte limit, without protocol or CTCP delimiters."); return true;
            }
            try
            {
                const auto key = context.sessionKey(), owner = context.userId();
                const auto result = user->submit(conversation->server_, conversation->record_, id, text, [key, owner]
                {
                    const auto current = UserSessions::instance().get(key);
                    return current && current->userId_ == owner;
                });
                submissionResponse(response, result.conflict_ ? 409 : result.submission_.state_ == Submission::Pending ? 202 : 200,
                    result.submission_, result.conflict_ ? "This submission ID already belongs to different text." : "");
            }
            catch(const std::exception &)
            {
                jsonErrorResponse(response, 503, "The submission could not be reserved. Keep the draft and try again.");
            }
            return true;
        }

        bool findSubmission(const WebTemplates &templates, const HttpRequest &request, HttpResponse &response)
        {
            if(!allowMethod(request, response, templates, HttpRequest::Method::GET)) return true;
            UserContext context;
            if(!context.authorize(sessionKeyFromRequest(request)))
            {
                jsonErrorResponse(response, 401, "Sign in to read a send result."); return true;
            }
            if(!onlyParameters(request.queries_, {"conversation", "id"}) || request.queries_.count("id") != 1 ||
                !Submission::validId(request.queries_.find("id")->second))
            {
                jsonErrorResponse(response, 400, "Provide one submission ID."); return true;
            }
            auto user = Users::instance().user(context.userId());
            const auto conversation = resolveJsonConversation(*user, request.queries_, response);
            if(!conversation) return true;
            try
            {
                const auto result = user->submission(conversation->server_.name_, conversation->record_.id_,
                    request.queries_.find("id")->second);
                submissionResponse(response, result ? 200 : 404, result, result ? "" : "Submission not found.");
            }
            catch(const std::exception &) { jsonErrorResponse(response, 503, "Send outcome unknown"); }
            return true;
        }
    }

    void registerSendRoutes(HttpServer &server, const WebTemplates &templates)
    {
        server.registerResourceProcessor("/send-availability",
            [&templates](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            { return sendAvailability(templates, request, response); });
        server.registerResourceProcessor("/send",
            [&templates](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            { return sendMessage(templates, request, response); });
        server.registerResourceProcessor("/submission",
            [&templates](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            { return findSubmission(templates, request, response); });
    }
}
