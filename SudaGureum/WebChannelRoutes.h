#pragma once

#include "User.h"
#include "WebTemplates.h"

namespace SudaGureum
{
    class HttpServer;
    class UserContext;

    void registerChannelRoutes(HttpServer &server, const WebTemplates &templates);
    std::string historyUrl(std::optional<int64_t> channel, std::optional<int64_t> before = std::nullopt);
    std::string membershipStatusText(const User::MembershipInfo &info);
    TemplateData channelListData(User &user, const UserContext &context);
    std::string channelListRowHtml(const UserContext &context, const User::Server &server,
        const ChannelRecord &channel, int64_t unread, const User::MembershipInfo &membership, const WebTemplates &templates);
}
