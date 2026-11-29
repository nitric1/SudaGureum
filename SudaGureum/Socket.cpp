#include "Common.h"

#include "Socket.h"

namespace SudaGureum
{
    TcpSocket::TcpSocket(asio::io_context &ioc)
        : TcpSocket(ioc.get_executor())
    {
    }

    TcpSocket::TcpSocket(asio::any_io_executor executor)
        : socket_(executor)
    {
    }

    void TcpSocket::asyncHandshakeAsServer(std::function<void (const std::error_code &)> handler)
    {
        throw(std::logic_error("asyncHandshakeAsServer is not implemented in TcpSocket"));
    }

    void TcpSocket::asyncReadSome(const asio::mutable_buffer &buffer,
        std::function<void (const std::error_code &, size_t)> handler)
    {
        socket_.async_read_some(buffer, std::move(handler));
    }

    void TcpSocket::asyncWrite(const asio::const_buffer &buffer,
        std::function<void (const std::error_code &, size_t)> handler)
    {
        asio::async_write(socket_, buffer, std::move(handler));
    }

    void TcpSocket::asyncWrite(const asio::mutable_buffer &buffer,
        std::function<void (const std::error_code &, size_t)> handler)
    {
        asio::async_write(socket_, buffer, std::move(handler));
    }

    void TcpSocket::asyncConnect(asio::ip::tcp::resolver::results_type endpoints,
        std::function<void (const std::error_code &, asio::ip::tcp::endpoint)> handler)
    {
        asio::async_connect(socket_, std::move(endpoints), std::move(handler));
    }

    std::error_code TcpSocket::close()
    {
        std::error_code ec;
        socket_.shutdown(asio::ip::tcp::socket::shutdown_both, ec);
        socket_.close(ec);
        return ec;
    }

    asio::ip::tcp::socket &TcpSocket::socket()
    {
        return socket_;
    }

    std::shared_ptr<asio::ssl::context> TcpSslSocket::clientContext(const std::optional<std::string> &caFile)
    {
        auto context = std::make_shared<asio::ssl::context>(asio::ssl::context::tls_client);
        context->set_verify_mode(asio::ssl::verify_peer);
        if(caFile)
            context->load_verify_file(*caFile);
        else
        {
            context->set_default_verify_paths();
#if defined(_WIN32) && OPENSSL_VERSION_NUMBER >= 0x30200000L
            if(SSL_CTX_load_verify_store(context->native_handle(), "org.openssl.winstore:") != 1)
                throw std::runtime_error("Cannot load Windows trusted roots for IRC TLS");
#endif
        }
        return context;
    }

    TcpSslSocket::TcpSslSocket(asio::io_context &ioc, std::shared_ptr<asio::ssl::context> context, const std::string &host)
        : TcpSslSocket(ioc, std::move(context))
    {
        stream_.set_verify_callback([this, verifyHost = asio::ssl::host_name_verification(host)]
            (bool preverified, asio::ssl::verify_context &context)
        {
            const bool accepted = verifyHost(preverified, context);
            if(!accepted) certificateRejected_ = true;
            return accepted;
        });
        std::error_code addressError;
        asio::ip::make_address(host, addressError);
        if(addressError && SSL_set_tlsext_host_name(stream_.native_handle(), host.c_str()) != 1)
            throw std::runtime_error("Cannot set the IRC TLS server name");
    }

    TcpSslSocket::TcpSslSocket(asio::io_context &ioc, std::shared_ptr<asio::ssl::context> context)
        : TcpSslSocket(ioc.get_executor(), std::move(context))
    {
    }

    TcpSslSocket::TcpSslSocket(asio::any_io_executor executor, std::shared_ptr<asio::ssl::context> context)
        : ctx_(std::move(context))
        , stream_(executor, *ctx_)
    {
    }

    void TcpSslSocket::asyncHandshakeAsServer(std::function<void (const std::error_code &)> handler)
    {
        stream_.async_handshake(asio::ssl::stream_base::server, handler);
    }

    void TcpSslSocket::asyncReadSome(const asio::mutable_buffer &buffer,
        std::function<void (const std::error_code &, size_t)> handler)
    {
        stream_.async_read_some(buffer, std::move(handler));
    }

    void TcpSslSocket::asyncWrite(const asio::const_buffer &buffer,
        std::function<void (const std::error_code &, size_t)> handler)
    {
        asio::async_write(stream_, buffer, std::move(handler));
    }

    void TcpSslSocket::asyncWrite(const asio::mutable_buffer &buffer,
        std::function<void (const std::error_code &, size_t)> handler)
    {
        asio::async_write(stream_, buffer, std::move(handler));
    }

    void TcpSslSocket::asyncConnect(asio::ip::tcp::resolver::results_type endpoints,
        std::function<void (const std::error_code &, asio::ip::tcp::endpoint)> handler)
    {
        asio::async_connect(stream_.lowest_layer(), std::move(endpoints),
            [this, handler](const std::error_code &ec, asio::ip::tcp::endpoint resolverIt)
            {
                if(ec)
                    handler(ec, resolverIt);
                else
                {
                    connectFailure_ = ConnectFailure::TlsHandshake;
                    stream_.async_handshake(asio::ssl::stream_base::client,
                        [this, handler, resolverIt](const std::error_code &error)
                        {
                            if(error && certificateRejected_) connectFailure_ = ConnectFailure::Certificate;
                            handler(error, resolverIt);
                        });
                }
            }
        );
    }

    SocketBase::ConnectFailure TcpSslSocket::connectFailure() const
    {
        return connectFailure_;
    }

    asio::ssl::stream<asio::ip::tcp::socket>::lowest_layer_type &TcpSslSocket::socket()
    {
        return stream_.lowest_layer();
    }

    std::error_code TcpSslSocket::close()
    {
        std::error_code ec;
        stream_.shutdown(ec);
        return abort();
    }

    std::error_code TcpSslSocket::abort()
    {
        // The IRC close timeout must not wait for the peer's TLS close_notify.
        std::error_code ec;
        socket().shutdown(asio::ip::tcp::socket::shutdown_both, ec);
        socket().close(ec);
        return ec;
    }
}
