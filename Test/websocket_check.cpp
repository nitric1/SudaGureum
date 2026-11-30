#include "Common.h"
#include "Session.h"
#include "WebSocketParser.h"

namespace
{
    using namespace SudaGureum;
    std::vector<uint8_t> frame(uint8_t opcode, const std::string &payload, bool final = true)
    {
        std::vector<uint8_t> result{uint8_t((final ? 128 : 0) | opcode)};
        if(payload.size() < 126) result.push_back(uint8_t(128 | payload.size()));
        else
        {
            const size_t count = payload.size() <= 65535 ? 2 : 8;
            result.push_back(count == 2 ? 254 : 255);
            for(size_t index = count; index; --index) result.push_back(uint8_t(uint64_t(payload.size()) >> ((index - 1) * 8)));
        }
        result.insert(result.end(), {1, 2, 3, 4});
        for(size_t index = 0; index < payload.size(); ++index) result.push_back(uint8_t(payload[index]) ^ uint8_t(index % 4 + 1));
        return result;
    }
    void check(bool condition, const char *message) { if(!condition) throw std::runtime_error(message); }
}

int main()
{
    try
    {
        using namespace SudaGureum;
        const std::string request = R"({"type":"request","id":"one","op":"catalog.list"})";
        size_t messages = 0, pings = 0, closes = 0;
        auto application = [&](const SudaGureumRequest &value)
        {
            check(value.valid_ && value.id_ == "one" && value.operation_ == "catalog.list", "Invalid parsed request");
            ++messages;
        };
        auto control = [&](const WebSocketRequest &value)
        {
            if(value.command_ == WebSocketRequest::Command::Ping) ++pings;
            else ++closes;
        };
        WebSocketParser parser;
        auto first = frame(1, request.substr(0, 11), false);
        auto ping = frame(9, "");
        auto second = frame(0, request.substr(11));
        first.insert(first.end(), ping.begin(), ping.end());
        first.insert(first.end(), second.begin(), second.end());
        for(const auto byte : first) check(parser.parse({byte}, control, application), "Fragment/control parsing failed");
        check(messages == 1 && pings == 1, "Interleaved control changed application delivery");
        check(parser.parse(frame(10, "pong"), control, application), "Pong rejected");
        check(parser.parse(frame(8, std::string("\x03\xe8", 2)), control, application) && closes == 1, "Normal close rejected");
        std::string padded = request;
        padded.resize(WebSocketParser::MaxMessageBytes, ' ');
        WebSocketParser boundary;
        check(boundary.parse(frame(1, padded), control, application) && messages == 2, "Exact input limit rejected");
        padded.push_back(' ');
        WebSocketParser larger;
        check(!larger.parse(frame(1, padded), control, application) && larger.errorCode() == 1009 && messages == 2,
            "Input bound did not stop parsing");
        WebSocketParser fragments;
        check(fragments.parse(frame(1, std::string(40000, ' '), false), control, application), "First bounded fragment failed");
        check(!fragments.parse(frame(0, std::string(30000, ' ')), control, application) && fragments.errorCode() == 1009,
            "Fragmented input bound failed");
        WebSocketParser invalid;
        check(invalid.parse(frame(1, "{}"), control, [&](const auto &value) { check(!value.valid_, "Invalid request accepted"); }),
            "Envelope failure closed supported text transport");
        const std::string open = R"({"type":"request","id":"open","op":"conversation.open","params":{"server":"a","channel":"1","generation":"v"}})";
        check(invalid.parse(frame(1, open), control, [&](const auto &value)
            { check(value.valid_ && value.parameters_ == open, "Operation parameters were lost"); }), "Parameterized request rejected");
        const std::string deep = R"({"type":"request","id":"open","op":"conversation.open","params":{"unused":)" +
            std::string(10000, '[') + "0" + std::string(10000, ']') + "}}";
        check(invalid.parse(frame(1, deep), control, [&](const auto &value)
            { check(value.valid_ && value.parameters_ == deep, "Nested request was not preserved iteratively"); }), "Nested JSON transport rejected");

        auto now = std::chrono::steady_clock::time_point{};
        UserSessions sessions([&] { return now; });
        sessions.setLifetime(std::chrono::seconds(10));
        const auto firstSession = sessions.alloc("owner");
        unsigned revoked = 0;
        const auto observer = sessions.observeRevocation(firstSession.sessionKey_, [&] { ++revoked; });
        const auto detached = sessions.observeRevocation(firstSession.sessionKey_, [&] { throw std::runtime_error("Detached observer fired"); });
        sessions.detach(firstSession.sessionKey_, detached);
        check(observer != 0, "Live session registration failed");
        now += std::chrono::seconds(10);
        check(!sessions.get(firstSession.sessionKey_) && revoked == 1, "Lookup did not revoke connected session");
        sessions.expire(); sessions.remove(firstSession.sessionKey_);
        check(revoked == 1 && !sessions.observeRevocation(firstSession.sessionKey_, [] {}), "Revocation registration/race failed");
        const auto other = sessions.alloc("owner");
        sessions.observeRevocation(other.sessionKey_, [&] { ++revoked; });
        now += std::chrono::seconds(10);
        sessions.expire();
        check(revoked == 2, "Idle timer did not revoke session");
        std::cout << "PASS: incremental fragmented text/control frames, input limits, typed envelope failure and session observers\n";
    }
    catch(const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
