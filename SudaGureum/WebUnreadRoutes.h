#pragma once

#include "RapidJson.h"

namespace SudaGureum
{
    class HttpServer;
    class User;
    class UserContext;
    class WebTemplates;
    struct AccountUnreadSnapshot;

    void registerUnreadRoutes(HttpServer &server, const WebTemplates &templates);
    void writeUnreadSnapshot(rapidjson::Writer<rapidjson::StringBuffer> &json, User &user,
        const UserContext &context, const AccountUnreadSnapshot &snapshot, int64_t knownThrough, const WebTemplates &templates);
}
