#include "Common.h"
#include "Session.h"

int main()
{
    using namespace SudaGureum;
    auto now = std::chrono::steady_clock::time_point{};
    UserSessions sessions([&] { return now; });
    sessions.setLifetime(std::chrono::seconds(10));
    const auto first = sessions.alloc("owner");
    now += std::chrono::seconds(5);
    const auto other = sessions.alloc("owner");
    if(!sessions.get(first.sessionKey_)) return 1;
    now += std::chrono::seconds(5);
    // No timer has run: lookup must enforce the exact deadline itself.
    if(sessions.get(first.sessionKey_) || !sessions.get(other.sessionKey_)) return 2;
    if(sessions.remove(first.sessionKey_) || !sessions.remove(other.sessionKey_) || sessions.get(other.sessionKey_)) return 3;
    const auto renewed = sessions.alloc("owner");
    now += std::chrono::seconds(10);
    sessions.expire();
    if(sessions.get(renewed.sessionKey_)) return 4;
    std::cout << "PASS: controlled session time, lookup deadline, isolated expiry and logout\n";
}
