#pragma once

namespace SudaGureum
{
    class HttpServer;
    class WebTemplates;

    void registerSendRoutes(HttpServer &server, const WebTemplates &templates);
}
