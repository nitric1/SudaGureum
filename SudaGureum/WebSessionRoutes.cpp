#include "Common.h"

#include "WebSessionRoutes.h"
#include "HttpServer.h"
#include "Session.h"
#include "User.h"
#include "WebResponses.h"

namespace SudaGureum
{
    namespace
    {
        constexpr std::string_view SessionCookie = "__Host-SudaGureumSession";
    }

    void signInPage(HttpResponse &response, const WebTemplates &templates, uint16_t status, bool failed)
    {
        templateResponse(response, templates, status, "login", {"failed", failed});
    }

    void registerWebSessionRoutes(HttpServer &server, const WebTemplates &templates)
    {
        server.registerResourceProcessor("/login",
            [&templates](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(request.method_ == HttpRequest::Method::GET)
                {
                    signInPage(response, templates);
                    return true;
                }
                if(!allowMethod(request, response, templates, HttpRequest::Method::POST)) return true;
                if(!request.queries_.empty() || request.form_.size() != 2 ||
                    request.form_.count("user_id") != 1 || request.form_.count("password") != 1)
                {
                    feedbackResponse(response, templates, 400, "Provide one user ID and password in the sign-in form.");
                    return true;
                }
                const auto &userId = request.form_.find("user_id")->second;
                const auto &password = request.form_.find("password")->second;
                if(userId.empty() || password.empty() || userId.size() > 256 || password.size() > 4096)
                {
                    signInPage(response, templates, 401, true);
                    return true;
                }
                UserContext context;
                if(!context.authorize(userId, password))
                {
                    signInPage(response, templates, 401, true);
                    return true;
                }
                UserSessions::instance().remove(sessionKeyFromRequest(request));
                redirect(response, templates, "/");
                response.headers_.emplace("Set-Cookie", std::string(SessionCookie) + "=" + context.sessionKey() +
                    "; Path=/; Secure; HttpOnly; SameSite=Strict");
                return true;
            });

        server.registerResourceProcessor("/logout",
            [&templates](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, templates, HttpRequest::Method::POST)) return true;
                UserSessions::instance().remove(sessionKeyFromRequest(request));
                redirect(response, templates, "/login");
                response.headers_.emplace("Set-Cookie", std::string(SessionCookie) +
                    "=; Path=/; Secure; HttpOnly; SameSite=Strict; Max-Age=0");
                return true;
            });

        server.registerResourceProcessor("/session",
            [&templates](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, templates, HttpRequest::Method::GET)) return true;
                UserContext context;
                responseHeaders(response, context.authorize(sessionKeyFromRequest(request)) ? 204 : 401,
                    "text/html; charset=UTF-8");
                return true;
            });
    }
}
