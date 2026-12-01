#pragma once

namespace SudaGureum
{
    class HttpServer;
    struct HttpResponse;
    class WebTemplates;

    void signInPage(HttpResponse &response, const WebTemplates &templates, uint16_t status = 200, bool failed = false);
    void registerWebSessionRoutes(HttpServer &server, const WebTemplates &templates);
}
