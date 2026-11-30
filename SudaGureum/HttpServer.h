#pragma once

#include "HttpParser.h"
#include "MtIoService.h"
#include "Socket.h"
#include "Session.h"

namespace SudaGureum
{
    class HttpServer;

    // TODO: context, HTTP pipelining
    class HttpConnection : public std::enable_shared_from_this<HttpConnection>
    {
    private:
        static const std::string WebSocketKeyConcatMagic;

    private:
        HttpConnection(const HttpConnection &) = delete;
        HttpConnection &operator =(const HttpConnection &) = delete;

    public:
        HttpConnection(HttpServer &server, bool ssl);

    public:
        ~HttpConnection();

    private:
        void startSsl();
        void read();
        void sendRaw(std::vector<uint8_t> data);
        void sendString(const std::string &str);
        void close(bool tlsCloseReceived = false);
        void finishWebSocketUpgrade();
        void setKeepAliveTimeout();
        void cancelKeepAliveTimeout();

    private:
        void sendHttpResponse(HttpResponse &&response);
        void sendHttpResponse(const HttpRequest &request, HttpResponse &&response);
        void sendBadRequestResponse();

    private:
        void handleHandshake(const std::error_code &ec);
        void handleRead(const std::error_code &ec, size_t bytesTransferred);
        void handleWrite(const std::error_code &ec, size_t bytesTransferred);
        void handleKeepAliveTimeout(const std::error_code &ec);
        bool procHttpRequest(const HttpRequest &request);

    private:
        HttpServer &server_;
        asio::io_context &ioc_;
        asio::strand<asio::io_context::executor_type> strand_;
        std::shared_ptr<BufferedWriterSocketBase> socket_;

        HttpParser parser_;
        std::atomic<bool> continueRead_;
        std::array<uint8_t, 65536> bufferToRead_;

        bool upgradeWebSocket_;
        std::optional<UserSession> webSocketSession_;
        std::string webSocketUpgradeResponse_;
        std::vector<uint8_t> webSocketInitial_;
        bool upgradePending_ = false;
        size_t pendingWrites_ = 0;

        std::atomic<size_t> keepAliveCount_;
        asio::basic_waitable_timer<std::chrono::steady_clock> keepAliveTimer_;

        friend class HttpServer;
    };

    class HttpServer : public MtIoService
    {
    public:
        typedef std::function<bool(HttpConnection &, const HttpRequest &, HttpResponse &)> ResourceProcessorFunc;

    private:
        static std::string handleGetPassword(size_t maxLength, asio::ssl::context::password_purpose purpose);

    private:
        HttpServer(const HttpServer &) = delete;
        HttpServer &operator =(const HttpServer &) = delete;

    public:
        HttpServer(uint16_t port, bool ssl);

    public:
        bool registerResourceProcessor(std::string path, ResourceProcessorFunc fn);

    private:
        const ResourceProcessorFunc &getResourceProcessor(const std::string &path) const;

    private:
        void acceptNext();
        void acceptNextSsl();
        void scheduleSessionExpiry();

    private:
        void handleAccept(const std::error_code &ec);
        void handleAcceptSsl(const std::error_code &ec);

    private:
        bool ssl_;
        asio::ip::tcp::acceptor acceptor_;
        std::shared_ptr<asio::ssl::context> ctx_;
        std::shared_ptr<HttpConnection> nextConn_;
        std::unordered_map<std::string, ResourceProcessorFunc> processors_;
        asio::steady_timer sessionExpiryTimer_;

        friend class HttpConnection;
        friend class WebSocketConnection;
    };
}
