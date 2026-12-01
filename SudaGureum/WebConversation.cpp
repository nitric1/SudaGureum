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

        auto catalog = user.servers();
        for(auto server = catalog.begin(); server != catalog.end(); ++server)
        {
            if(!selected && !server->originalProfile_) continue;
            const auto channel = std::ranges::find_if(server->catalog_.channels_, [&](const ChannelRecord &record)
                { return selected ? record.id_ == selected : record.channel_ == server->catalog_.initialChannel_; });
            if(channel == server->catalog_.channels_.end()) continue;

            auto record = *channel;
            // The snapshot owns the selected server, including its catalog. Move it into the result.
            auto node = catalog.extract(server);
            return Conversation{std::move(node.value()), std::move(record)};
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
