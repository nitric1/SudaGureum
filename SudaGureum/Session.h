#pragma once

#include "Singleton.h"

namespace SudaGureum
{
    struct UserSession
    {
        std::string sessionKey_;
        std::string userId_;
        std::string csrfToken_;
        std::string unreadScope_; // Public cross-tab scope; never accepted for authentication or mutations.
        std::chrono::steady_clock::time_point expiresAt_;
    };

    typedef boost::multi_index_container<
        UserSession,
        boost::multi_index::indexed_by<
            boost::multi_index::hashed_unique<
                boost::multi_index::member<UserSession, std::string, &UserSession::sessionKey_>
            >
        >
    > UserSessionSet;

    class UserSessions : public Singleton<UserSessions>
    {
    private:
        std::string generateSessionKey();

    public:
        using Clock = std::function<std::chrono::steady_clock::time_point()>;
        explicit UserSessions(Clock clock = [] { return std::chrono::steady_clock::now(); });
        void setLifetime(std::chrono::seconds lifetime);
        UserSession alloc(std::string userId);
        std::optional<UserSession> get(const std::string &sessionKey);
        bool remove(const std::string &sessionKey);
        void expire();

    private:
        bool revoke(const std::string &sessionKey); // Caller holds sessionsLock_.
        std::mutex sessionsLock_;
        UserSessionSet sessions_;
        Clock clock_;
        std::chrono::seconds lifetime_{std::chrono::hours(24)};

        friend class Singleton<UserSessions>;
    };
}
