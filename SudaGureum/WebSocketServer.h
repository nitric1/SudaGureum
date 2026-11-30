#pragma once

#include "Session.h"
#include "Socket.h"
#include "WebSocketParser.h"

namespace SudaGureum
{
    class WebSocketConnection : public std::enable_shared_from_this<WebSocketConnection>
    {
    public:
        ~WebSocketConnection();

    private:
        WebSocketConnection(asio::strand<asio::io_context::executor_type> strand,
            std::shared_ptr<BufferedWriterSocketBase> socket, UserSession session);
        void start(std::vector<uint8_t> initial);
        void read();
        void receive(const std::error_code &ec, size_t bytes);
        bool validSession();
        void revoke();
        void stop();
        void close(uint16_t code, const std::vector<uint8_t> &payload = {});
        void queue(WebSocketFrameOpcode opcode, std::vector<uint8_t> payload);
        void writeNext();
        void control(const WebSocketRequest &request);
        void dispatch(const SudaGureumRequest &request);

        asio::strand<asio::io_context::executor_type> strand_;
        std::shared_ptr<BufferedWriterSocketBase> socket_;
        UserSession session_;
        uint64_t observer_ = 0;
        std::atomic<bool> revoked_{false};
        bool stopped_ = false, closing_ = false, closeReceived_ = false, writing_ = false;
        WebSocketParser parser_;
        std::array<uint8_t, 65536> input_{};
        asio::steady_timer closeTimer_;
        std::deque<std::vector<uint8_t>> output_;
        size_t pendingBytes_ = 0;
        static constexpr size_t MaxPendingBytes = 1024 * 1024;
        friend class HttpConnection;
    };
}
