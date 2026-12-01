#pragma once

#include "RapidJson.h"
#include "User.h"
#include "WebTemplates.h"

namespace SudaGureum
{
    class HttpServer;
    class UserContext;

    void registerServerRoutes(HttpServer &server, const WebTemplates &templates);

    void writeServerLabel(rapidjson::Writer<rapidjson::StringBuffer> &json, const User::Server &server);
    TemplateData serverIdentityData(const User::Server &server, const UserContext &context);
    void writeServerNames(rapidjson::Writer<rapidjson::StringBuffer> &json, const User &user,
        const UserContext &context, const WebTemplates &templates, int64_t knownServers, bool includeSettings = false);
}
