#pragma once

#include "WebAssets.h"

namespace SudaGureum
{
    void registerWebRoutes(HttpServer &server, const WebAssets &webAssets, const WebTemplates &templates);
}
