#pragma once

namespace SudaGureum
{
    class HttpServer;
    class WebTemplates;

    void registerMentionRoutes(HttpServer &server, const WebTemplates &templates);
}
