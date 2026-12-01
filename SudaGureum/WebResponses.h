#pragma once

#include "HttpParser.h"
#include "WebTemplates.h"

namespace SudaGureum
{
    void responseHeaders(HttpResponse &response, uint16_t status, const char *contentType);
    void templateResponse(HttpResponse &response, const WebTemplates &templates, uint16_t status,
        const std::string &name, const TemplateData &view = {});
    void feedbackResponse(HttpResponse &response, const WebTemplates &templates, uint16_t status,
        const std::string &message, const std::string &target = {}, const std::string &label = {});
    void redirect(HttpResponse &response, const WebTemplates &templates, const char *target);
    bool allowMethod(const HttpRequest &request, HttpResponse &response, const WebTemplates &templates, HttpRequest::Method method);
    void jsonResponse(HttpResponse &response, uint16_t status, std::string_view body);
    void jsonErrorResponse(HttpResponse &response, uint16_t status, const std::string &error);
}
