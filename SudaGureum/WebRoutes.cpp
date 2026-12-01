#include "Common.h"

#include "WebRoutes.h"
#include "WebChannelRoutes.h"
#include "WebHistoryRoutes.h"
#include "WebMentionRoutes.h"
#include "WebSendRoutes.h"
#include "WebServerRoutes.h"
#include "WebSessionRoutes.h"
#include "WebUnreadRoutes.h"

namespace SudaGureum
{
    void registerWebRoutes(HttpServer &server, const WebAssets &webAssets, const WebTemplates &templates)
    {
        registerWebAssets(server, webAssets, templates);
        registerWebSessionRoutes(server, templates);
        registerServerRoutes(server, templates);
        registerChannelRoutes(server, templates);
        registerUnreadRoutes(server, templates);
        registerMentionRoutes(server, templates);
        registerSendRoutes(server, templates);
        registerHistoryRoutes(server, templates);
    }
}
