#pragma once

#include "User.h"
#include "WebTemplates.h"

namespace SudaGureum
{
    class HttpServer;

    void registerHistoryPages(HttpServer &server, const WebTemplates &templates);

    namespace HistoryView
    {
        struct MembershipView
        {
            std::string status_;
            const char *leaveLabel_;
            bool canLeave_;
            bool canRejoin_;
            bool joinRetry_;
        };

        const char *topicState(const User::TopicInfo &topic);
        TemplateData historyRowData(const LogLine &message);
        std::string collectionStatusText(CollectionInfo::State state);
        TemplateData collectionGapData(const CollectionGap &gap, std::optional<int64_t> channel);
        MembershipView membershipView(const User::MembershipInfo &membership);
    }
}
