#pragma once

#include "AsioHelper.h"

namespace SudaGureum
{
    class SocketBase
    {
    public:
        enum class ConnectFailure { Transport, TlsHandshake, Certificate };
        virtual ConnectFailure connectFailure() const { return ConnectFailure::Transport; }
        virtual void asyncHandshakeAsServer(std::function<void (const std::error_code &)> handler) = 0;
        virtual void asyncReadSome(const asio::mutable_buffer &buffer,
            std::function<void (const std::error_code &, size_t)> handler) = 0;
        virtual void asyncWrite(const asio::const_buffer &buffer,
            std::function<void (const std::error_code &, size_t)> handler) = 0;
        virtual void asyncWrite(const asio::mutable_buffer &buffer,
            std::function<void (const std::error_code &, size_t)> handler) = 0;
        virtual void asyncConnect(asio::ip::tcp::resolver::results_type endpoints,
            std::function<void (const std::error_code &, asio::ip::tcp::endpoint)> handler) = 0;
        virtual std::error_code close() = 0;
        virtual std::error_code abort() { return close(); }
    };

    class TcpSocket : public SocketBase
    {
    public:
        TcpSocket(asio::io_context &ioc);
        TcpSocket(asio::any_io_executor executor);

    public:
        virtual void asyncHandshakeAsServer(std::function<void (const std::error_code &)> handler);
        virtual void asyncReadSome(const asio::mutable_buffer &buffer,
            std::function<void (const std::error_code &, size_t)> handler);
        virtual void asyncWrite(const asio::const_buffer &buffer,
            std::function<void (const std::error_code &, size_t)> handler);
        virtual void asyncWrite(const asio::mutable_buffer &buffer,
            std::function<void (const std::error_code &, size_t)> handler);
        virtual void asyncConnect(asio::ip::tcp::resolver::results_type endpoints,
            std::function<void (const std::error_code &, asio::ip::tcp::endpoint)> handler);
        virtual std::error_code close();

    public:
        asio::ip::tcp::socket &socket();

    private:
        asio::ip::tcp::socket socket_;
    };

    class TcpSslSocket : public SocketBase
    {
    public:
        static std::shared_ptr<asio::ssl::context> clientContext(const std::optional<std::string> &caFile);
        TcpSslSocket(asio::io_context &ioc, std::shared_ptr<asio::ssl::context> context, const std::string &host);
        TcpSslSocket(asio::io_context &ioc, std::shared_ptr<asio::ssl::context> context);
        TcpSslSocket(asio::any_io_executor executor, std::shared_ptr<asio::ssl::context> context);

    public:
        virtual void asyncHandshakeAsServer(std::function<void (const std::error_code &)> handler);
        virtual void asyncReadSome(const asio::mutable_buffer &buffer,
            std::function<void (const std::error_code &, size_t)> handler);
        virtual void asyncWrite(const asio::const_buffer &buffer,
            std::function<void (const std::error_code &, size_t)> handler);
        virtual void asyncWrite(const asio::mutable_buffer &buffer,
            std::function<void (const std::error_code &, size_t)> handler);
        virtual void asyncConnect(asio::ip::tcp::resolver::results_type endpoints,
            std::function<void (const std::error_code &, asio::ip::tcp::endpoint)> handler);
        virtual std::error_code close();
        virtual std::error_code abort();
        virtual ConnectFailure connectFailure() const;

    public:
        asio::ssl::stream<asio::ip::tcp::socket>::lowest_layer_type &socket();

    private:
        std::shared_ptr<asio::ssl::context> ctx_;
        asio::ssl::stream<asio::ip::tcp::socket> stream_;
        ConnectFailure connectFailure_ = ConnectFailure::Transport;
        bool certificateRejected_ = false;
    };

    class BufferedWriterSocketBase : public SocketBase
    {
    public:
        using SocketBase::asyncWrite;

        virtual void asyncWrite(std::vector<uint8_t> data,
            std::function<void (const std::error_code &, size_t)> handler) = 0;
    };

    template<typename Socket>
    class BufferedWriterSocket : public BufferedWriterSocketBase, public std::enable_shared_from_this<BufferedWriterSocket<Socket>>
    {
    public:
        template<typename Executor, typename ...Args>
        BufferedWriterSocket(Executor &&executor, Args &&...args)
            : socket_(std::forward<Executor>(executor), std::forward<Args>(args)...)
            , inWrite_(false)
        {
        }

    public:
        virtual void asyncHandshakeAsServer(std::function<void (const std::error_code &)> handler)
        {
            socket_.asyncHandshakeAsServer(std::move(handler));
        }
        virtual void asyncReadSome(const asio::mutable_buffer &buffer,
            std::function<void (const std::error_code &, size_t)> handler)
        {
            socket_.asyncReadSome(buffer, std::move(handler));
        }
        virtual void asyncWrite(const asio::const_buffer &buffer,
            std::function<void (const std::error_code &, size_t)> handler)
        {
            socket_.asyncWrite(buffer, std::move(handler));
        }
        virtual void asyncWrite(const asio::mutable_buffer &buffer,
            std::function<void (const std::error_code &, size_t)> handler)
        {
            socket_.asyncWrite(buffer, std::move(handler));
        }
        virtual void asyncConnect(asio::ip::tcp::resolver::results_type endpoints,
            std::function<void (const std::error_code &, asio::ip::tcp::endpoint)> handler)
        {
            socket_.asyncConnect(endpoints, std::move(handler));
        }
        virtual std::error_code close()
        {
            return socket_.close();
        }
        virtual std::error_code abort()
        {
            return socket_.abort();
        }

        virtual void asyncWrite(std::vector<uint8_t> data,
            std::function<void (const std::error_code &, size_t)> handler)
        {
            {
                std::lock_guard<std::mutex> lock(bufferWriteLock_);
                bufferToWrite_.emplace_back(std::move(data), std::move(handler));
            }
            asyncWrite();
        }

    public:
        decltype(std::declval<Socket>().socket()) socket()
        {
            return socket_.socket();
        }

    private:
        void asyncWrite()
        {
            std::lock_guard<std::mutex> lock(writeLock_); // do I really need this?

            if(inWrite_.exchange(true))
            {
                return;
            }

            try
            {
                std::vector<uint8_t> *frame = nullptr;
                if(!bufferToWrite_.empty())
                {
                    frame = &bufferToWrite_.front().first;
                }

                if(frame && !frame->empty())
                {
                    socket_.asyncWrite(
                        asio::buffer(*frame, frame->size()),
                        std::bind(
                            std::mem_fn(&BufferedWriterSocket::handleWrite),
                            this->shared_from_this(),
                            StdAsioPlaceholders::error,
                            StdAsioPlaceholders::bytesTransferred));
                }
                else
                {
                    inWrite_ = false;
                }
            }
            catch(...)
            {
                inWrite_ = false;
                throw;
            }
        }

        void handleWrite(const std::error_code &ec, size_t bytesTransferred)
        {
            auto handler = std::move(bufferToWrite_.front().second);

            {
                std::lock_guard<std::mutex> lock(bufferWriteLock_);
                assert(!bufferToWrite_.empty());
                bufferToWrite_.pop_front();
            }

            inWrite_ = false;

            handler(ec, bytesTransferred);

            if(!ec)
            {
                asyncWrite();
            }
        }

    private:
        Socket socket_;
        std::mutex bufferWriteLock_;
        std::deque<std::pair<
            std::vector<uint8_t>, std::function<void (const std::error_code &, size_t)>>> bufferToWrite_;
        std::mutex writeLock_;
        std::atomic<bool> inWrite_;
    };
}
