#include "Common.h"

#include "WebConversation.h"
#include "WebRequests.h"
#include "WebResponses.h"

namespace SudaGureum
{
    namespace
    {
        ConversationSelection select(const User &user, const HttpRequest::Queries &parameters,
            const char *selector, std::optional<ConversationKind> kind, bool defaultChannel)
        {
            int64_t selected = 0;
            if(!positiveBoundary(parameters, selector, selected)) return ConversationError::InvalidReference;
            const auto servers = user.servers();
            if(selected)
            {
                const auto record = user.conversation(selected, kind);
                if(!record) return ConversationError::NotFound;
                const auto server = servers.find(record->serverName_);
                if(server == servers.end() || server->name_ != record->serverName_) return ConversationError::NotFound;
                return Conversation{*server, *record};
            }
            if(!defaultChannel) return ConversationError::InvalidReference;
            for(const auto &server : servers)
                if(server.originalProfile_)
                    for(const auto &channel : server.catalog_.channels_)
                        if(channel.channel_ == server.catalog_.initialChannel_)
                            if(auto record = user.conversation(server.name_, channel.id_, ConversationKind::Channel))
                                return Conversation{server, *record};
            return ConversationError::NotFound;
        }

        std::optional<Conversation> jsonSelection(ConversationSelection selection, HttpResponse &response)
        {
            if(auto conversation = std::get_if<Conversation>(&selection)) return std::move(*conversation);
            const auto error = std::get<ConversationError>(selection);
            jsonErrorResponse(response, conversationErrorStatus(error),
                error == ConversationError::InvalidReference ? "Invalid conversation reference." : "Conversation not found.");
            return std::nullopt;
        }
    }

    ConversationSelection resolveConversation(const User &user, const HttpRequest::Queries &parameters)
    {
        if(parameters.contains("channel")) return ConversationError::InvalidReference;
        return select(user, parameters, "conversation", std::nullopt, true);
    }

    uint16_t conversationErrorStatus(ConversationError error)
    {
        return error == ConversationError::InvalidReference ? 400 : 404;
    }

    std::optional<Conversation> resolveJsonConversation(const User &user, const HttpRequest::Queries &parameters,
        HttpResponse &response)
    {
        if(parameters.contains("channel"))
            return jsonSelection(ConversationError::InvalidReference, response);
        return jsonSelection(select(user, parameters, "conversation", std::nullopt, false), response);
    }

    std::optional<Conversation> resolveJsonChannel(const User &user, const HttpRequest::Queries &parameters,
        HttpResponse &response)
    {
        return jsonSelection(select(user, parameters, "channel", ConversationKind::Channel, false), response);
    }
}
