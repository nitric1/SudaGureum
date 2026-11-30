#pragma once

#include "Utility.h"

namespace SudaGureum
{
    enum class WebSocketFrameOpcode : uint8_t
    {
        Continuation = 0, Text = 1, Binary = 2, Close = 8, Ping = 9, Pong = 10
    };

    struct WebSocketRequest
    {
        enum class Command { Close, Ping };
        Command command_;
        std::vector<uint8_t> rawData_;
    };

    struct SudaGureumRequest
    {
        std::optional<std::string> id_;
        std::string operation_;
        std::string parameters_; // Empty without params; otherwise original envelope, parsed iteratively by the operation.
        bool valid_ = false;
    };

    class WebSocketParser
    {
    public:
        static constexpr size_t MaxMessageBytes = 65536;
        bool parse(const std::vector<uint8_t> &data,
            std::function<void(const WebSocketRequest &)> control,
            std::function<void(const SudaGureumRequest &)> application);
        uint16_t errorCode() const { return errorCode_; }

    private:
        bool finishFrame(const std::function<void(const WebSocketRequest &)> &control,
            const std::function<void(const SudaGureumRequest &)> &application);
        bool fail(uint16_t code) { errorCode_ = code; return false; }
        std::vector<uint8_t> header_, payload_, message_;
        size_t headerSize_ = 2;
        uint64_t payloadSize_ = 0;
        uint8_t opcode_ = 0;
        bool final_ = false, fragmented_ = false, readingPayload_ = false;
        std::array<uint8_t, 4> mask_{};
        uint16_t errorCode_ = 0;
    };
}
