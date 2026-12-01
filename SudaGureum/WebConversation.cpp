#include "Common.h"

#include "WebConversation.h"
#include "WebRequests.h"
#include "WebResponses.h"

namespace SudaGureum
{
    ConversationSelection resolveConversation(const User &user, const HttpRequest::Queries &parameters)
    {
        int64_t selected = 0;
        if(!positiveBoundary(parameters, "channel", selected))
            return ConversationError::InvalidReference;

        const auto catalog = user.servers();
        for(const auto &server : catalog)
        {
            if(!selected && !server.originalProfile_) continue;
            for(const auto &channel : server.catalog_.channels_)
                if(selected ? channel.id_ == selected : channel.channel_ == server.catalog_.initialChannel_)
                    return Conversation{server, channel};
        }
        return ConversationError::NotFound;
    }

    uint16_t conversationErrorStatus(ConversationError error)
    {
        return error == ConversationError::InvalidReference ? 400 : 404;
    }

    std::optional<Conversation> resolveJsonConversation(const User &user, const HttpRequest::Queries &parameters,
        HttpResponse &response)
    {
        auto selection = resolveConversation(user, parameters);
        if(auto conversation = std::get_if<Conversation>(&selection)) return std::move(*conversation);

        const auto error = std::get<ConversationError>(selection);
        jsonErrorResponse(response, conversationErrorStatus(error),
            error == ConversationError::InvalidReference ? "Invalid channel reference." : "Channel not found.");
        return std::nullopt;
    }
}
