#pragma once

#include "Session.h"
#include "Socket.h"
#include "WebSocketParser.h"
#include "Archive.h"
#include "IrcClient.h"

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
        struct MembersScope
        {
            uint64_t subscription_, membership_, mappingGeneration_, availabilityGeneration_;
            std::string caseMapping_, requestId_, state_, cursor_;
        };
        struct WhoisDelivery
        {
            SudaGureumRequest request_;
            std::shared_ptr<IrcClient::WhoisScope> scope_;
            std::weak_ptr<IrcClient> client_;
            uint64_t subscription_ = 0;
            std::string server_, generation_;
            int64_t channelId_ = 0;
        };
        void whoisRequest(const SudaGureumRequest &request);
        bool currentWhois(const std::shared_ptr<WhoisDelivery> &delivery);
        const char *whoisFailure(const std::shared_ptr<WhoisDelivery> &delivery);
        void clearWhois();
        void checkWhois();
        void deliverWhois(const std::shared_ptr<WhoisDelivery> &delivery, Whois::Result result);
        struct ControlDelivery;
        struct PeerEnsureDelivery
        {
            SudaGureumRequest request_;
            std::weak_ptr<IrcClient> client_;
            IrcClient::PeerAvailability availability_;
            std::shared_ptr<IrcClient::WhoisScope> member_;
            int64_t channelId_ = 0;
            std::shared_ptr<std::atomic<bool>> current_;
            uint64_t subscription_ = 0;
            std::string server_, generation_;
        };
        void peerEnsureRequest(const SudaGureumRequest &request);
        bool currentPeerEnsure(const std::shared_ptr<PeerEnsureDelivery> &delivery);
        void queue(WebSocketFrameOpcode opcode, std::vector<uint8_t> payload, std::optional<MembersScope> members = std::nullopt, std::shared_ptr<WhoisDelivery> whois = {}, std::shared_ptr<ControlDelivery> interactive = {}, std::shared_ptr<PeerEnsureDelivery> peer = {});
        void writeNext();
        void control(const WebSocketRequest &request);
        void dispatch(const SudaGureumRequest &request);
        void openConversation(const SudaGureumRequest &request);
        void membersRequest(const SudaGureumRequest &request);
        void clearMembers();
        void pumpMembers();
        void releaseMembersCursor();
        void openAccount(const SudaGureumRequest &request);
        void noticeRequest(const SudaGureumRequest &request);
        void submissionRequest(const SudaGureumRequest &request);
        struct ControlDelivery
        {
            std::shared_ptr<IrcClient::ControlScope> scope_;
            SudaGureumRequest request_;
            std::string server_, generation_;
            int64_t channelId_ = 0;
        };
        std::string controlResult(const ControlDelivery &delivery, const std::string &state) const;
        void interactiveControl(const SudaGureumRequest &request);
        void clearControl();
        std::shared_ptr<IrcClient::ControlScope> interactiveControl_;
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
        void result(const SudaGureumRequest &request, const std::string &data, std::optional<MembersScope> members = std::nullopt, std::shared_ptr<WhoisDelivery> whois = {}, std::shared_ptr<ControlDelivery> interactive = {}, std::shared_ptr<PeerEnsureDelivery> peer = {});

        asio::strand<asio::io_context::executor_type> strand_;
        std::shared_ptr<BufferedWriterSocketBase> socket_;
        UserSession session_;
        uint64_t observer_ = 0;
        std::shared_ptr<class User> user_;
        uint64_t accountObserver_ = 0, accountSubscription_ = 0, accountRevision_ = 0;
        std::string accountGeneration_, lastAccountState_;
        std::optional<int64_t> mentionsBefore_;
        bool accountDirty_ = false;
        size_t subscriptionTurn_ = 0;
        uint64_t membersObserver_ = 0, membersRevision_ = 0;
        bool membersDirty_ = false;
        std::shared_ptr<const IrcClient::Roster> membersSnapshot_;
        size_t membersOffset_ = 0;
        std::string membersCursor_;
        std::chrono::steady_clock::time_point membersCursorExpires_;
        asio::steady_timer membersCursorTimer_, whoisTimer_;
        std::shared_ptr<WhoisDelivery> whois_;
        std::optional<Whois::Clock::time_point> lastWhois_;
        uint64_t conversationObserver_ = 0, subscription_ = 0;
        std::string server_, channel_, generation_;
        std::shared_ptr<std::atomic<bool>> selectionCurrent_ = std::make_shared<std::atomic<bool>>(false);
        int64_t conversationId_ = 0, channelId_ = 0, messageId_ = 0;
        ConversationKind conversationKind_ = ConversationKind::Channel;
        HistoryView historyView_ = HistoryView::Messages;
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
        struct Output { std::vector<uint8_t> frame_; std::optional<MembersScope> members_; std::shared_ptr<WhoisDelivery> whois_; std::shared_ptr<ControlDelivery> interactive_; std::shared_ptr<PeerEnsureDelivery> peer_; };
        std::deque<Output> output_;
        size_t pendingBytes_ = 0;
        static constexpr size_t MaxPendingBytes = 1024 * 1024;
        friend class HttpConnection;
        friend struct WebSocketConnectionTestAccess;
    };
}
