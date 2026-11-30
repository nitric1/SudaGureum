#include "Common.h"

#include "Session.h"
#include "HttpParser.h"
#include "Utility.h"

namespace SudaGureum
{
    std::string sessionKeyFromRequest(const HttpRequest &request)
    {
        auto header = request.headers_.find("Cookie");
        if(header == request.headers_.end()) return {};
        std::vector<std::string> cookies;
        boost::split(cookies, header->second, boost::is_any_of(";"));
        std::string result;
        for(auto &cookie : cookies)
        {
            boost::trim(cookie);
            auto equal = cookie.find('=');
            if(cookie.substr(0, equal) != "__Host-SudaGureumSession") continue;
            if(!result.empty() || equal == std::string::npos) return {};
            result = cookie.substr(equal + 1);
            if(result.size() != 64 || !std::ranges::all_of(result, [](char c)
                { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }))
                return {};
        }
        return result;
    }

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
        std::optional<UserSession> result;
        std::vector<std::function<void()>> callbacks;
        {
            std::lock_guard<std::mutex> lock(sessionsLock_);
            auto it = sessions_.find(sessionKey);
            if(it != sessions_.end())
            {
                if(it->expiresAt_ <= clock_()) revoke(sessionKey, callbacks);
                else result = *it;
            }
        }
        for(auto &callback : callbacks) callback();
        return result;
    }

    bool UserSessions::remove(const std::string &sessionKey)
    {
        std::vector<std::function<void()>> callbacks;
        bool removed;
        {
            std::lock_guard<std::mutex> lock(sessionsLock_);
            removed = revoke(sessionKey, callbacks);
        }
        for(auto &callback : callbacks) callback();
        return removed;
    }

    bool UserSessions::revoke(const std::string &sessionKey, std::vector<std::function<void()>> &callbacks)
    {
        const bool removed = sessions_.erase(sessionKey) != 0;
        auto observers = observers_.find(sessionKey);
        if(observers != observers_.end())
        {
            for(auto &[id, callback] : observers->second) callbacks.push_back(std::move(callback));
            observers_.erase(observers);
        }
        return removed;
    }

    void UserSessions::expire()
    {
        std::vector<std::function<void()>> callbacks;
        {
            std::lock_guard<std::mutex> lock(sessionsLock_);
            const auto now = clock_();
            std::vector<std::string> expired;
            for(const auto &session : sessions_)
                if(session.expiresAt_ <= now) expired.push_back(session.sessionKey_);
            for(const auto &key : expired) revoke(key, callbacks);
        }
        for(auto &callback : callbacks) callback();
    }

    uint64_t UserSessions::observeRevocation(const std::string &sessionKey, std::function<void()> callback)
    {
        std::lock_guard<std::mutex> lock(sessionsLock_);
        auto it = sessions_.find(sessionKey);
        if(it == sessions_.end() || it->expiresAt_ <= clock_()) return 0;
        const auto id = ++nextObserver_;
        observers_[sessionKey].emplace(id, std::move(callback));
        return id;
    }

    void UserSessions::detach(const std::string &sessionKey, uint64_t observer)
    {
        std::lock_guard<std::mutex> lock(sessionsLock_);
        auto it = observers_.find(sessionKey);
        if(it == observers_.end()) return;
        it->second.erase(observer);
        if(it->second.empty()) observers_.erase(it);
    }
}
