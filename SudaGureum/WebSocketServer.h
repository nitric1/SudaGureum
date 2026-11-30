#pragma once

#include "Session.h"
#include "Socket.h"
#include "WebSocketParser.h"
#include "Archive.h"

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
        void openConversation(const SudaGureumRequest &request);
        void openAccount(const SudaGureumRequest &request);
        void submissionRequest(const SudaGureumRequest &request);
        void acknowledgeRead(const SudaGureumRequest &request);
        void mentionRequest(const SudaGureumRequest &request);
        void clearAccount();
        void pumpSubscriptions();
        void pumpAccount();
        std::string accountState();
        std::string accountData(const std::string &state);
        void clearConversation();
        void changed(uint64_t subscription);
        void pumpConversation();
        std::string conversationState();
        std::string conversationData(const std::vector<LogLine> &entries, const std::string &state);
        void error(const SudaGureumRequest &request, const char *code);
        void result(const SudaGureumRequest &request, const std::string &data);

        asio::strand<asio::io_context::executor_type> strand_;
        std::shared_ptr<BufferedWriterSocketBase> socket_;
        UserSession session_;
        uint64_t observer_ = 0;
        std::shared_ptr<class User> user_;
        uint64_t accountObserver_ = 0, accountSubscription_ = 0, accountRevision_ = 0;
        std::string accountGeneration_, lastAccountState_;
        std::optional<int64_t> mentionsBefore_;
        bool accountDirty_ = false, accountTurn_ = true;
        uint64_t conversationObserver_ = 0, subscription_ = 0;
        std::string server_, channel_, generation_;
        int64_t channelId_ = 0, messageId_ = 0;
        int64_t submissionRevision_ = 0, gapId_ = 0;
        uint64_t sendRevision_ = 0;
        std::string lastState_, stateFingerprint_;
        bool stateMore_ = false, stateChanged_ = false;
        bool recentCollection_ = false, batchMore_ = false;
        std::deque<Submission> initialSubmissions_;
        std::string mode_ = "snapshot", history_ = "recent", reset_;
        bool dirty_ = false;
        static constexpr size_t BatchSize = 50;
        std::atomic<bool> revoked_{false};
        bool stopped_ = false, closing_ = false, closeReceived_ = false, writing_ = false;
        WebSocketParser parser_;
        std::array<uint8_t, 65536> input_{};
        asio::steady_timer closeTimer_;
        std::deque<std::vector<uint8_t>> output_;
        size_t pendingBytes_ = 0;
        static constexpr size_t MaxPendingBytes = 1024 * 1024;
        friend class HttpConnection;
        friend struct WebSocketConnectionTestAccess;
    };
}
