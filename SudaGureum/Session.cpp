#include "Common.h"

#include "Session.h"
#include "Utility.h"

namespace SudaGureum
{
    UserSessions::UserSessions(Clock clock) : clock_(std::move(clock)) {}

    void UserSessions::setLifetime(std::chrono::seconds lifetime)
    {
        if(lifetime <= std::chrono::seconds::zero() || lifetime > std::chrono::hours(24 * 365))
            throw std::invalid_argument("web_session_lifetime_sec must be between 1 and 31536000");
        std::lock_guard<std::mutex> lock(sessionsLock_);
        lifetime_ = lifetime;
    }

    std::string UserSessions::generateSessionKey()
    {
        std::string key;
        do
        {
            std::array<uint8_t, 32> bytes;
            if(!fillSecureRandomBytes(bytes))
                throw std::runtime_error("Cannot generate a session key");
            key.clear();
            for(auto byte : bytes)
                key += std::format("{:02x}", byte);
        }
        while(sessions_.find(key) != sessions_.end());
        return key;
    }

    UserSession UserSessions::alloc(std::string userId)
    {
        std::lock_guard<std::mutex> lock(sessionsLock_);
        UserSession session = {generateSessionKey(), std::move(userId), generateSessionKey(), generateSessionKey(), clock_() + lifetime_};
        auto res = sessions_.insert(session);
        if(!res.second)
        {
            throw std::runtime_error("Cannot allocate a session");
        }
        return *res.first;
    }

    std::optional<UserSession> UserSessions::get(const std::string &sessionKey)
    {
        std::lock_guard<std::mutex> lock(sessionsLock_);
        auto it = sessions_.find(sessionKey);
        if(it == sessions_.end())
            return std::nullopt;
        if(it->expiresAt_ <= clock_())
        {
            revoke(sessionKey);
            return std::nullopt;
        }
        return *it;
    }

    bool UserSessions::remove(const std::string &sessionKey)
    {
        std::lock_guard<std::mutex> lock(sessionsLock_);
        return revoke(sessionKey);
    }

    bool UserSessions::revoke(const std::string &sessionKey)
    {
        return sessions_.erase(sessionKey) != 0;
    }

    void UserSessions::expire()
    {
        std::lock_guard<std::mutex> lock(sessionsLock_);
        const auto now = clock_();
        std::vector<std::string> expired;
        for(const auto &session : sessions_)
            if(session.expiresAt_ <= now) expired.push_back(session.sessionKey_);
        for(const auto &key : expired) revoke(key);
    }
}
