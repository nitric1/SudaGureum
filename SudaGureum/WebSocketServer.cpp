#include "Common.h"
#include "WebSocketServer.h"
#include "Configure.h"
#include "Default.h"
#include "Log.h"
#include "User.h"

namespace SudaGureum
{
    namespace
    {
        std::vector<uint8_t> encodeFrame(WebSocketFrameOpcode opcode, const std::vector<uint8_t> &payload)
        {
            std::vector<uint8_t> frame{uint8_t(128 | static_cast<uint8_t>(opcode))};
            if(payload.size() < 126) frame.push_back(static_cast<uint8_t>(payload.size()));
            else
            {
                const size_t count = payload.size() <= 65535 ? 2 : 8;
                frame.push_back(count == 2 ? 126 : 127);
                const uint64_t length = payload.size();
                for(size_t index = count; index; --index) frame.push_back(uint8_t(length >> ((index - 1) * 8)));
            }
            frame.insert(frame.end(), payload.begin(), payload.end());
            return frame;
        }
    }

    WebSocketConnection::WebSocketConnection(asio::strand<asio::io_context::executor_type> strand,
        std::shared_ptr<BufferedWriterSocketBase> socket, UserSession session)
        : strand_(std::move(strand)), socket_(std::move(socket)), session_(std::move(session)), closeTimer_(strand_) {}

    WebSocketConnection::~WebSocketConnection()
    {
        UserSessions::instance().detach(session_.sessionKey_, observer_);
    }

    void WebSocketConnection::start(std::vector<uint8_t> initial)
    {
        const std::weak_ptr<WebSocketConnection> weak = shared_from_this();
        observer_ = UserSessions::instance().observeRevocation(session_.sessionKey_, [weak]
        {
            if(auto connection = weak.lock()) connection->revoke();
        });
        if(!observer_ || !validSession()) { stop(); return; }
        if(!initial.empty() && !parser_.parse(initial,
            [this](const auto &request) { control(request); }, [this](const auto &request) { dispatch(request); }))
            close(parser_.errorCode());
        if(!stopped_ && !closeReceived_) read();
    }

    bool WebSocketConnection::validSession()
    {
        if(stopped_ || revoked_) return false;
        const auto current = UserSessions::instance().get(session_.sessionKey_);
        if(current && current->userId_ == session_.userId_) return true;
        revoke();
        return false;
    }

    void WebSocketConnection::revoke()
    {
        revoked_ = true;
        asio::dispatch(strand_, [self = shared_from_this()] { self->stop(); });
    }

    void WebSocketConnection::stop()
    {
        if(stopped_) return;
        stopped_ = true;
        output_.clear();
        pendingBytes_ = 0;
        closeTimer_.cancel();
        UserSessions::instance().detach(session_.sessionKey_, observer_);
        observer_ = 0;
        socket_->abort();
    }

    void WebSocketConnection::read()
    {
        socket_->asyncReadSome(asio::buffer(input_), [self = shared_from_this()](const auto &ec, size_t bytes)
        {
            self->receive(ec, bytes);
        });
    }

    void WebSocketConnection::receive(const std::error_code &ec, size_t bytes)
    {
        if(stopped_) return;
        if(ec) { stop(); return; }
        if(!parser_.parse(std::vector<uint8_t>(input_.begin(), input_.begin() + bytes),
            [this](const auto &request) { control(request); }, [this](const auto &request) { dispatch(request); }))
            close(parser_.errorCode());
        if(!stopped_ && !closeReceived_) read();
    }

    void WebSocketConnection::close(uint16_t code, const std::vector<uint8_t> &payload)
    {
        if(stopped_ || closing_) return;
        closing_ = true;
        std::vector<uint8_t> data = payload;
        if(data.empty()) data = {uint8_t(code >> 8), uint8_t(code)};
        queue(WebSocketFrameOpcode::Close, std::move(data));
        closeTimer_.expires_after(std::chrono::seconds(Configure::instance().getAs(
            "websocket_server_close_timeout_sec", DefaultConfigureValue::WebSocketServerCloseTimeoutSec)));
        closeTimer_.async_wait([self = shared_from_this()](const auto &ec) { if(!ec) self->stop(); });
    }

    void WebSocketConnection::queue(WebSocketFrameOpcode opcode, std::vector<uint8_t> payload)
    {
        if(stopped_ || revoked_) return;
        auto frame = encodeFrame(opcode, payload);
        if(writing_ && (pendingBytes_ > MaxPendingBytes || frame.size() > MaxPendingBytes - pendingBytes_)) { stop(); return; }
        pendingBytes_ += frame.size();
        output_.push_back(std::move(frame));
        writeNext();
    }

    void WebSocketConnection::writeNext()
    {
        if(stopped_ || writing_ || output_.empty()) return;
        if(!validSession()) { stop(); return; }
        writing_ = true;
        auto frame = std::move(output_.front());
        output_.pop_front();
        pendingBytes_ -= frame.size();
        socket_->asyncWrite(std::move(frame), [self = shared_from_this()](const auto &ec, size_t)
        {
            self->writing_ = false;
            if(self->stopped_) return;
            if(ec || (self->closing_ && self->closeReceived_ && self->output_.empty())) { self->stop(); return; }
            self->writeNext();
        });
    }

    void WebSocketConnection::control(const WebSocketRequest &request)
    {
        if(stopped_ || revoked_) return;
        if(request.command_ == WebSocketRequest::Command::Ping)
        {
            if(!closing_) queue(WebSocketFrameOpcode::Pong, request.rawData_);
            return;
        }
        closeReceived_ = true;
        if(closing_) { stop(); return; }
        close(1000, request.rawData_);
    }

    void WebSocketConnection::dispatch(const SudaGureumRequest &request)
    {
        if(closing_ || !validSession()) return;
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
        json.StartObject();
        const char *error = !request.valid_ ? "invalid_request" : request.operation_ != "catalog.list" ? "unknown_operation" : nullptr;
        json.Key("type"); json.String(error ? "error" : "result");
        json.Key("id"); if(request.id_) json.String(*request.id_); else json.Null();
        if(!error)
        {
            try
            {
                const auto user = Users::instance().user(session_.userId_);
                const auto servers = user->servers();
                json.Key("data"); json.StartObject();
                json.Key("servers"); json.StartArray();
                for(const auto &server : servers)
                {
                    json.StartObject();
                    json.Key("key"); json.String(server.name_);
                    json.Key("name"); json.String(server.displayName_);
                    json.Key("channels"); json.StartArray();
                    for(const auto &channel : server.catalog_.channels_)
                    {
                        json.StartObject();
                        json.Key("id"); json.String(std::to_string(channel.id_));
                        json.Key("name"); json.String(channel.channel_);
                        json.EndObject();
                    }
                    json.EndArray(); json.EndObject();
                }
                json.EndArray(); json.EndObject();
            }
            catch(const std::exception &)
            {
                // Neither request contents nor exceptions that may contain private values enter logs.
                Log::instance().warn("WebSocket catalog unavailable");
                rapidjson::StringBuffer failure;
                rapidjson::Writer<rapidjson::StringBuffer> result(failure);
                result.StartObject(); result.Key("type"); result.String("error");
                result.Key("id"); result.String(*request.id_);
                result.Key("error"); result.StartObject(); result.Key("code"); result.String("unavailable");
                result.EndObject(); result.EndObject();
                if(validSession()) queue(WebSocketFrameOpcode::Text, std::vector<uint8_t>(failure.GetString(), failure.GetString() + failure.GetSize()));
                return;
            }
        }
        else
        {
            json.Key("error"); json.StartObject(); json.Key("code"); json.String(error); json.EndObject();
        }
        json.EndObject();
        if(validSession()) queue(WebSocketFrameOpcode::Text, std::vector<uint8_t>(buffer.GetString(), buffer.GetString() + buffer.GetSize()));
    }
}
