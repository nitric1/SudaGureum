#include "Common.h"

#include "WebResponses.h"
#include "RapidJson.h"

namespace SudaGureum
{
    void responseHeaders(HttpResponse &response, uint16_t status, const char *contentType)
    {
        response.status_ = status;
        response.headers_ = {{"Content-Type", contentType},
            {"Cache-Control", "no-store"}, {"Referrer-Policy", "no-referrer"},
            {"Content-Security-Policy", "default-src 'none'; form-action 'self'; frame-ancestors 'none'; base-uri 'none'"},
            {"X-Content-Type-Options", "nosniff"}};
    }

    void templateResponse(HttpResponse &response, const WebTemplates &templates, uint16_t status,
        const std::string &name, const TemplateData &view)
    {
        const auto page = templates.render(name, view);
        responseHeaders(response, status, "text/html; charset=UTF-8");
        response.body_.assign(page.begin(), page.end());
    }

    void feedbackResponse(HttpResponse &response, const WebTemplates &templates, uint16_t status,
        const std::string &message, const std::string &target, const std::string &label)
    {
        TemplateData view("message", message);
        if(!target.empty())
        {
            TemplateData link("target", target);
            link.set("label", label);
            TemplateData links(TemplateData::type::list);
            links.push_back(link);
            view.set("links", links);
        }
        templateResponse(response, templates, status, "feedback", view);
    }

    void redirect(HttpResponse &response, const WebTemplates &templates, const char *target)
    {
        templateResponse(response, templates, 303, "redirect");
        response.headers_.emplace("Location", target);
    }

    bool allowMethod(const HttpRequest &request, HttpResponse &response, const WebTemplates &templates, HttpRequest::Method method)
    {
        if(request.method_ == method) return true;
        templateResponse(response, templates, 405, "method_error");
        response.headers_.emplace("Allow", method == HttpRequest::Method::GET ? "GET" : "POST");
        return false;
    }

    void jsonResponse(HttpResponse &response, uint16_t status, std::string_view body)
    {
        responseHeaders(response, status, "application/json; charset=UTF-8");
        response.body_.assign(body.begin(), body.end());
    }

    void jsonErrorResponse(HttpResponse &response, uint16_t status, const std::string &error)
    {
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
        json.StartObject();
        json.Key("error"); json.String(error);
        json.EndObject();
        jsonResponse(response, status, {buffer.GetString(), buffer.GetSize()});
    }
}
