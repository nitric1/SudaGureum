#pragma once

#include "HttpParser.h"
#include "User.h"

namespace SudaGureum
{
    struct Conversation
    {
        User::Server server_;
        ConversationRecord record_;
    };

    enum class ConversationError { InvalidReference, NotFound };
    using ConversationSelection = std::variant<Conversation, ConversationError>;

    ConversationSelection resolveConversation(const User &user, const HttpRequest::Queries &parameters);
    std::optional<Conversation> resolveJsonChannel(const User &user, const HttpRequest::Queries &parameters,
        HttpResponse &response);
    uint16_t conversationErrorStatus(ConversationError error);
    std::optional<Conversation> resolveJsonConversation(const User &user, const HttpRequest::Queries &parameters,
        HttpResponse &response);
}
