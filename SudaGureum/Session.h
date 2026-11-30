#pragma once

#include "Singleton.h"

namespace SudaGureum
{
    struct HttpRequest;
    std::string sessionKeyFromRequest(const HttpRequest &request);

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
        uint64_t observeRevocation(const std::string &sessionKey, std::function<void()> callback);
        void detach(const std::string &sessionKey, uint64_t observer);

    private:
        bool revoke(const std::string &sessionKey, std::vector<std::function<void()>> &callbacks); // Caller holds sessionsLock_.
        std::mutex sessionsLock_;
        UserSessionSet sessions_;
        Clock clock_;
        std::chrono::seconds lifetime_{std::chrono::hours(24)};
        std::map<std::string, std::map<uint64_t, std::function<void()>>> observers_;
        uint64_t nextObserver_ = 0;

        friend class Singleton<UserSessions>;
    };
}
