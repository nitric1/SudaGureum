#include "Common.h"

#include "Session.h"
#include "Utility.h"

namespace SudaGureum
{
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
        UserSession session = {generateSessionKey(), std::move(userId), generateSessionKey(), generateSessionKey()};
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
        return *it;
    }

    bool UserSessions::remove(const std::string &sessionKey)
    {
        std::lock_guard<std::mutex> lock(sessionsLock_);
        return sessions_.erase(sessionKey) != 0;
    }
}
