#pragma once

namespace SudaGureum
{
    class HttpServer;
    class WebTemplates;

    void registerHistoryRoutes(HttpServer &server, const WebTemplates &templates);
}
