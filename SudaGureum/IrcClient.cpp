#include "Common.h"

#include "IrcClient.h"

#include "AsioHelper.h"
#include "Configure.h"
#include "Default.h"
#include "Log.h"
#include "Socket.h"
#include "Utility.h"

namespace SudaGureum
{
    namespace
    {
        void print(const std::wstring &wstr)
        {
#ifdef _WIN32
            size_t len = static_cast<size_t>(WideCharToMultiByte(CP_ACP, 0, wstr.c_str(), -1, nullptr, 0, nullptr, nullptr));
            std::vector<char> buf(len);
            WideCharToMultiByte(CP_ACP, 0, wstr.c_str(), -1, buf.data(), static_cast<int>(len), nullptr, nullptr);
            std::cout << buf.data();
#else
            std::cout << boost::locale::conv::from_utf(wstr, std::locale());
#endif
        }

        std::string encodeMessage(const IrcMessage &message)
        {
            std::string line;

            if(!message.prefix_.empty())
            {
                line = ":";
                line += message.prefix_;
                line += " ";
            }

            line += message.command_;

            if(!message.params_.empty())
            {
                for(auto it = message.params_.begin(); it != message.params_.end() - 1; ++ it)
                {
                    line += " ";
                    line += *it;
                }

                line += " :";
                line += message.params_.back();
            }

            return line;
        }

        static size_t participantModeFromPermission(char permission)
        {
            switch(permission)
            {
            case 'q':
                return IrcClient::Participant::Owner;
            case 'a':
                return IrcClient::Participant::Admin;
            case 'o':
                return IrcClient::Participant::Op;
            case 'h':
                return IrcClient::Participant::HalfOp;
            case 'v':
                return IrcClient::Participant::Voice;
            }
            return std::numeric_limits<size_t>::max();
        }
    }

    const IrcClient::NicknamePrefixMap IrcClient::DefaultNicknamePrefixMap =
    {
        {'~', 'q'}, {'&', 'a'}, {'@', 'o'}, {'%', 'h'}, {'+', 'v'}
    };

    struct IrcClient::Attempt
    {
        asio::ip::tcp::resolver resolver_;
        std::shared_ptr<SocketBase> socket_;
        IrcParser parser_;
        std::array<char, 65536> buffer_{};

        Attempt(asio::io_context &ioc, bool ssl)
            : resolver_(ioc)
            , socket_(ssl ? std::shared_ptr<SocketBase>(std::make_shared<TcpSslSocket>(ioc)) :
                std::shared_ptr<SocketBase>(std::make_shared<TcpSocket>(ioc)))
        {
        }
    };

    std::string IrcClient::getNicknameFromPrefix(std::string prefix)
    {
        size_t userPrefixPos = prefix.find("!");
        if(userPrefixPos != std::string::npos)
        {
            return std::move(prefix.erase(userPrefixPos, std::string::npos));
        }

        size_t hostPrefixPos = prefix.find("@");
        if(hostPrefixPos != std::string::npos)
        {
            return std::move(prefix.erase(hostPrefixPos, std::string::npos));
        }

        return prefix;
    }

    IrcClient::IrcClient(IrcClientPool &pool, size_t connectionId)
        : pool_(pool)
        , connectionId_(connectionId)
        , ioc_(pool.ioc_)
        , inWrite_(false)
        , nicknamePrefixMap_(DefaultNicknamePrefixMap)
        , connectBeginning_(false)
        , currentNicknameIndex_(0)
        , quitReady_(false)
        , connected_(false)
        , closed_(true)
        , closeTimer_(ioc_)
        , retryTimer_(ioc_)
    {
    }

    size_t IrcClient::connectionId() const
    {
        return connectionId_;
    }

    bool IrcClient::sameChannel(std::string_view lhs, std::string_view rhs) const
    {
        auto option = serverOptions_.find("CASEMAPPING");
        std::string_view mapping = option == serverOptions_.end() ? std::string_view("rfc1459") : option->second;
        if(mapping != "ascii" && mapping != "rfc1459" &&
            mapping != "rfc1459-strict" && mapping != "strict-rfc1459")
        {
            return lhs == rhs;
        }
        auto fold = [mapping](unsigned char c)
        {
            if(c >= 'A' && c <= 'Z')
                return static_cast<unsigned char>(c + ('a' - 'A'));
            if(mapping != "ascii")
            {
                if(c == '[' || c == ']' || c == '\\')
                    return static_cast<unsigned char>(c + ('{' - '['));
                if(mapping == "rfc1459" && c == '^')
                    return static_cast<unsigned char>('~');
            }
            return c;
        };
        return std::ranges::equal(lhs, rhs, [&fold](unsigned char a, unsigned char b)
        {
            return fold(a) == fold(b);
        });
    }

    // self
    void IrcClient::nickname(const std::string &nickname)
    {
        nickname_ = nickname;

        sendMessage(IrcMessage("NICK", {nickname}));
    }

    void IrcClient::mode(const std::string &modifier)
    {
        sendMessage(IrcMessage("MODE", {nickname_, modifier}));
    }

    // channel-specific
    void IrcClient::join(const std::string &channel)
    {
        sendMessage(IrcMessage("JOIN", {channel}));
    }

    void IrcClient::join(const std::string &channel, const std::string &key)
    {
        sendMessage(IrcMessage("JOIN", {channel, key}));
    }

    void IrcClient::part(const std::string &channel, const std::string &message)
    {
        sendMessage(IrcMessage("PART", {channel, message}));
    }

    void IrcClient::mode(const std::string &channel, const std::string &nickname, const std::string &modifier)
    {
        sendMessage(IrcMessage("MODE", {channel, nickname, modifier}));
    }

    void IrcClient::privmsg(const std::string &target, const std::string &message)
    {
        sendMessage(IrcMessage("PRIVMSG", {target, message}));
    }

    void IrcClient::connect(const std::string &host, uint16_t port, std::string encoding,
        std::vector<std::string> nicknames, bool ssl)
    {
        if(nicknames.empty() || nicknames[0].empty())
        {
            return;
        }

        encoding_ = std::move(encoding);
        nicknameCandidates_ = std::move(nicknames);
        host_ = host;
        port_ = port;
        ssl_ = ssl;
        startAttempt();
    }

    void IrcClient::startAttempt()
    {
        if(quitReady_ || !closed_) return;
        closed_ = false;
        connected_ = false;
        connectBeginning_ = false;
        currentNicknameIndex_ = 0;
        nickname_.clear();
        serverOptions_.clear();
        channelModes_ = {};
        channelTypes_.clear();
        nicknamePrefixMap_ = DefaultNicknamePrefixMap;
        channels_.clear();
        {
            std::lock_guard<std::mutex> lock(bufferWriteLock_);
            bufferToWrite_.clear();
        }
        inWrite_ = false;
        auto attempt = std::make_shared<Attempt>(ioc_, ssl_);
        attempt_ = attempt;

        attempt->resolver_.async_resolve(host_, fmt::format_int(port_).str(),
            [self = shared_from_this(), attempt](const std::error_code &ec, asio::ip::tcp::resolver::results_type endpoints)
            {
                if(self->attempt_ != attempt || self->closed_) return;
                if(ec)
                {
                    Log::instance().warn("IrcClient[{}]: resolve failed: {}", static_cast<void *>(self.get()), ec.message());
                    self->forceClose();
                    return;
                }
                attempt->socket_->asyncConnect(std::move(endpoints),
                    [self, attempt](const std::error_code &connectError, asio::ip::tcp::endpoint)
                    {
                        if(self->attempt_ != attempt || self->closed_) return;
                        if(connectError)
                        {
                            Log::instance().warn("IrcClient[{}]: connect failed: {}", static_cast<void *>(self.get()), connectError.message());
                            self->forceClose();
                            return;
                        }
                        self->connected_ = true;
                        self->connectBeginning_ = true;
                        self->sendMessage(IrcMessage("USER", {self->nicknameCandidates_[0], "0", "*", self->nicknameCandidates_[0]}));
                        self->nickname(self->nicknameCandidates_[0]);
                        self->read();
                    });
            });
    }

    void IrcClient::tryNextNickname()
    {
        ++ currentNicknameIndex_;
        if(nicknameCandidates_.size() <= currentNicknameIndex_)
        {
            forceClose();
            // XXX: or random nickname?
            return;
        }

        nickname(nicknameCandidates_[currentNicknameIndex_]);
    }

    void IrcClient::read()
    {
        auto attempt = attempt_;
        if(!attempt || closed_) return;
        attempt->socket_->asyncReadSome(asio::buffer(attempt->buffer_),
            [self = shared_from_this(), attempt](const std::error_code &ec, size_t count)
            {
                self->handleRead(attempt, ec, count);
            });
    }

    void IrcClient::sendMessage(const IrcMessage &message)
    {
        if(closed_ || !attempt_) return;
        {
            std::string encoded = encodeMessage(message);
            Log::instance().info("{}>>> {}", nickname_, encoded);

            std::lock_guard<std::mutex> lock(bufferWriteLock_);
            bufferToWrite_.push_back(std::move(encoded) + "\r\n");
            // print(decodeUtf8(nickname_ + ">>> " + bufferToWrite_.back()));
        }
        write();
    }

    void IrcClient::write()
    {
        std::lock_guard<std::mutex> lock(writeLock_);
        auto attempt = attempt_;
        if(closed_ || !attempt) return;

        if(inWrite_.exchange(true))
        {
            return;
        }

        std::string message;
        {
            std::lock_guard<std::mutex> lock(bufferWriteLock_);
            if(!bufferToWrite_.empty())
            {
                message = std::move(bufferToWrite_.front());
                bufferToWrite_.pop_front();
            }
        }

        if(!message.empty())
        {
            auto messagePtr = std::make_shared<std::string>(std::move(message));

            attempt->socket_->asyncWrite(
                asio::buffer(*messagePtr, messagePtr->size()),
                [self = shared_from_this(), attempt, messagePtr](const std::error_code &ec, size_t count)
                {
                    self->handleWrite(attempt, ec, count);
                }
            );
        }
        else
        {
            inWrite_ = false;
        }
    }

    void IrcClient::close()
    {
        if(quitReady_)
            return;
        quitReady_ = true;
        retryTimer_.cancel();
        if(!connected_)
        {
            forceClose();
            return;
        }
        sendMessage(IrcMessage("QUIT", {"Bye!"}));
        closeTimer_.expires_after(std::chrono::seconds(
            Configure::instance().getAs("irc_client_close_timeout_sec", DefaultConfigureValue::IrcClientCloseTimeoutSec)
        ));
        closeTimer_.async_wait(std::bind(
            std::mem_fn(&IrcClient::handleCloseTimeout),
            shared_from_this(),
            StdAsioPlaceholders::error
        ));
    }

    void IrcClient::forceClose()
    {
        if(closed_)
            return;
        closed_ = true;
        connected_ = false;
        closeTimer_.cancel();
        if(attempt_)
        {
            attempt_->resolver_.cancel();
            attempt_->socket_->abort();
            attempt_.reset();
        }
        onDisconnect(shared_from_this());
        pool_.closed(shared_from_this());
    }

    bool IrcClient::isMyPrefix(const std::string &prefix) const
    {
        return nickname_ == getNicknameFromPrefix(prefix);
    }

    bool IrcClient::isChannel(const std::string &str) const
    {
        if(str.empty())
            return false;
        return std::find(channelTypes_.begin(), channelTypes_.end(), str[0]) != channelTypes_.end();
    }

    IrcClient::Participant IrcClient::parseParticipant(const std::string &nicknameWithPrefix) const
    {
        Participant participant;
        if(nicknameWithPrefix.empty())
        {
            return participant;
        }

        auto it = nicknamePrefixMap_.find(nicknameWithPrefix[0]);
        if(it != nicknamePrefixMap_.end())
        {
            participant.modes_.set(participantModeFromPermission(it->second));
            participant.nickname_ = nicknameWithPrefix.substr(1);
        }
        else
        {
            participant.nickname_ = nicknameWithPrefix;
        }
        return participant;
    }

    void IrcClient::handleRead(const std::shared_ptr<Attempt> &attempt, const std::error_code &ec, size_t bytesTransferred)
    {
        if(attempt_ != attempt || closed_) return;
        if(ec)
        {
            if(!quitReady_)
            {
                Log::instance().warn("IrcClient[{}]: read failed: {}", static_cast<void *>(this), ec.message());
            }
            forceClose();
            return;
        }

        if(!attempt->parser_.parse(std::string(attempt->buffer_.begin(), attempt->buffer_.begin() + bytesTransferred),
            [this, &attempt](const IrcMessage &message)
            {
                if(attempt_ == attempt && !closed_) procMessage(message);
            }))
        {
            Log::instance().warn("IrcClient[{}]: invalid message received", static_cast<void *>(this));
            forceClose();
            return;
        }

        if(connected_)
        {
            read();
        }
    }

    void IrcClient::handleWrite(const std::shared_ptr<Attempt> &attempt, const std::error_code &ec, size_t bytesTransferred)
    {
        if(attempt_ != attempt || closed_) return;
        inWrite_ = false;

        if(ec)
        {
            if(!quitReady_)
            {
                Log::instance().warn("IrcClient[{}]: write failed: {}", static_cast<void *>(this), ec.message());
            }
            forceClose();
            return;
        }

        write();
    }

    void IrcClient::handleCloseTimeout(const std::error_code &ec)
    {
        if(!ec)
        {
            // TODO: error message (close timeout)
            forceClose();
        }
    }

    void IrcClient::procMessage(const IrcMessage &message)
    {
        if(closed_) return;
        // TODO: assertions (error and close) or fail-safe process

        //print(decodeUtf8(nickname_ + "<<< " + encodeMessage(message)) + L"\r\n");
        Log::instance().info("{}<<< {}", nickname_, encodeMessage(message));

        // Dictionary order; letters first.

        if(message.command_ == "ERROR")
        {
            forceClose();
        }
        else if(message.command_ == "JOIN")
        {
            const std::string &channel = message.params_.at(0);
            if(isMyPrefix(message.prefix_))
            {
                channels_.emplace(channel, Channel());
                onJoinChannel(JoinChannelArgs{shared_from_this(), channel, {}});

                // TODO: request channel modes
            }
            else
            {
                auto it = channels_.find(channel);
                if(it != channels_.end())
                {
                    std::string nickname = getNicknameFromPrefix(message.prefix_);
                    it->second.participants_.insert(Participant(nickname));
                    onJoinChannel(JoinChannelArgs{shared_from_this(), channel, nickname});
                }
            }
        }
        else if(message.command_ == "MODE")
        {
            const std::string &to = message.params_.at(0);
            if(to == nickname_)
            {
            }
            else
            {
                auto it = channels_.find(to);
                if(it != channels_.end())
                {
                    const std::string &modifier = message.params_.at(1);

                    size_t nextParamIdx = 2;
                    auto nextParam = [&message, &nextParamIdx]() { return message.params_.at(nextParamIdx ++); };

                    std::optional<bool> operation = std::nullopt;
                    // XXX: need to follow CHANMODES and PREFIX?
                    for(char ch: modifier)
                    {
                        switch(ch)
                        {
                        case '+':
                            operation = true;
                            continue;

                        case '-':
                            operation = false;
                            continue;
                        }

                        if(!operation.has_value()) // a +/- sign required for server response
                            continue;

                        switch(ch)
                        {
                        case 'O': // channel creator
                            break;

                        case 'q': // owner
                        case 'a': // admin
                        case 'o': // op
                        case 'h': // half-op
                        case 'v': // voice
                            if(operation.has_value())
                            {
                                auto partIt = it->second.participants_.find(nextParam());
                                if(partIt != it->second.participants_.end())
                                {
                                    it->second.participants_.modify(partIt, [operation, ch](Participant &p)
                                    {
                                        if(operation.value())
                                        {
                                            p.modes_.set(participantModeFromPermission(ch));
                                        }
                                        else
                                        {
                                            p.modes_.reset(participantModeFromPermission(ch));
                                        }
                                    });
                                }
                            }
                            break;

                            // TODO: implement below modes
                        case 'l': // limit
                            break;

                        case 'k': // key
                            break;

                        case 'b': // ban
                            break;

                        case 'e': // ban exception
                            break;

                        case 'I': // invitation mask
                            break;

                        default: // consume params
                            if(std::binary_search(channelModes_[0].begin(), channelModes_[0].end(), ch)) // mode A
                                nextParam();
                            else if(std::binary_search(channelModes_[1].begin(), channelModes_[1].end(), ch)) // mode B
                                nextParam();
                            else if(nicknamePrefixMap_.get<1>().find(ch) != nicknamePrefixMap_.get<1>().end()) // prefix; considered as mode B
                                nextParam();
                            else if(operation && std::binary_search(channelModes_[2].begin(), channelModes_[2].end(), ch)) // mode C
                                nextParam();
                            break;
                        }
                    }
                }
            }
        }
        else if(message.command_ == "NOTICE")
        {
            // TODO: can send notices personally?
            onChannelNotice(ChannelMessageArgs{shared_from_this(),
                message.params_[0], getNicknameFromPrefix(message.prefix_), message.params_[1]});
        }
        else if(message.command_ == "PART")
        {
            const std::string &channel = message.params_.at(0);
            if(isMyPrefix(message.prefix_))
            {
                channels_.erase(channel);
                onPartChannel(PartChannelArgs{shared_from_this(), channel, {}});
            }
            else
            {
                auto it = channels_.find(channel);
                if(it != channels_.end())
                {
                    it->second.participants_.erase(getNicknameFromPrefix(message.prefix_));
                }
            }
        }
        else if(message.command_ == "PING")
        {
            sendMessage(IrcMessage("PONG", message.params_));
        }
        else if(message.command_ == "PRIVMSG")
        {
            std::string channel = message.params_[0];
            if(channel == nickname_)
            {
                onPersonalMessage(PersonalMessageArgs{shared_from_this(),
                    getNicknameFromPrefix(message.prefix_), message.params_[1]});
            }
            else
            {
                onChannelMessage(ChannelMessageArgs{shared_from_this(),
                    message.params_[0], getNicknameFromPrefix(message.prefix_), message.params_[1]});
            }
        }
        else if(message.command_ == "001") // RPL_WELCOME
        {
            connectBeginning_ = false;

            onConnect(shared_from_this());
            onServerMessage(ServerMessageArgs{shared_from_this(), message.command_, message.params_[0]});
        }
        else if(message.command_ == "005") // RPL_ISUPPORT
        {
            std::string name, value;
            for(auto it = ++ message.params_.begin(), end = -- message.params_.end(); it != end; ++ it)
            {
                size_t equalPos = it->find("=");
                name = it->substr(0, equalPos);
                if(name.starts_with('-'))
                {
                    serverOptions_.erase(name.substr(1));
                    continue;
                }
                if(equalPos != std::string::npos)
                {
                    value = it->substr(equalPos + 1);
                }
                else
                {
                    value.clear();
                }
                serverOptions_.insert_or_assign(name, value);

                if(name == "CHANTYPES")
                {
                    channelTypes_ = std::move(value);
                    std::sort(channelTypes_.begin(), channelTypes_.end());
                }
                else if(name == "CHANMODES")
                {
                    std::vector<std::string> supportedModes;
                    boost::algorithm::split(supportedModes, value, boost::algorithm::is_any_of(","));
                    if(supportedModes.size() == 4)
                    {
                        for(size_t i = 0; i < 4; ++ i)
                        {
                            channelModes_[i] = std::move(supportedModes[i]);
                            std::sort(channelModes_[i].begin(), channelModes_[i].end());
                        }
                    }
                }
                else if(name == "PREFIX")
                {
                    static const std::regex PrefixRegex("\\(([A-Za-z]+)\\)(.+)",
                        std::regex::extended | std::regex::collate);
                    std::smatch matched;
                    if(std::regex_match(value, matched, PrefixRegex))
                    {
                        if(matched[1].length() == matched[2].length())
                        {
                            nicknamePrefixMap_.clear();
                            for(auto valueIt = matched[1].first, keyIt = matched[2].first;
                                valueIt != matched[1].second && keyIt != matched[2].second;
                                ++ valueIt, ++ keyIt)
                            {
                                nicknamePrefixMap_.insert(CcPair(*keyIt, *valueIt));
                            }
                        }
                    }
                }
            }
        }
        else if(message.command_ == "331") // RPL_NOTOPIC
        {
            auto it = channels_.find(message.params_.at(1));
            if(it != channels_.end())
            {
                it->second.topic_ = "";
                it->second.topicSetter_ = "";
                it->second.topicSetTime_ = std::chrono::system_clock::now();
            }
        }
        else if(message.command_ == "332") // RPL_TOPIC
        {
            auto it = channels_.find(message.params_.at(1));
            if(it != channels_.end())
            {
                it->second.topic_ = message.params_.at(2);
            }
        }
        else if(message.command_ == "333") // RPL_TOPICSETTER (tentative)
        {
            auto it = channels_.find(message.params_.at(1));
            if(it != channels_.end())
            {
                it->second.topicSetter_ = message.params_.at(2);
                it->second.topicSetTime_ = std::chrono::system_clock::from_time_t(
                    parseInteger<time_t>(message.params_.at(3)));
            }
        }
        else if(message.command_ == "353") // RPL_NAMREPLY
        {
            auto it = channels_.find(message.params_.at(2));
            if(it != channels_.end())
            {
                char accessivity = message.params_.at(1)[0];
                switch(accessivity)
                {
                case Channel::Public:
                case Channel::Private:
                case Channel::Secret:
                    // OK
                    break;

                default:
                    return;
                }

                it->second.accessivity_ = accessivity;

                std::vector<std::string> participantNicknames;
                boost::algorithm::split(participantNicknames, message.params_.at(3), boost::algorithm::is_space());
                for(std::string &nickname: participantNicknames)
                {
                    it->second.participants_.insert(parseParticipant(nickname));
                }
            }
        }
        else if(message.command_ == "366") // RPL_ENDOFNAMES
        {
            // join complete; you can see channel now
        }
        else if(message.command_ == "432") // ERR_ERRONEOUSNICKNAME
        {
            if(connectBeginning_)
            {
                tryNextNickname();
            }
        }
        else if(message.command_ == "433") // ERR_NICKNAMEINUSE
        {
            if(connectBeginning_)
            {
                tryNextNickname();
            }
        }
        else if(message.command_ == "436") // ERR_NICKCOLLISION
        {
            if(connectBeginning_)
            {
                tryNextNickname();
            }
        }
        else if(message.command_ == "437") // ERR_UNAVAILRESOURCE
        {
            if(connectBeginning_)
            {
                tryNextNickname();
            }
        }
    }

    IrcClientPool::IrcClientPool()
        : signals_(ioc_)
        , nextConnectionId_(1)
    {
        signals_.add(SIGINT);
        signals_.add(SIGTERM);
#ifdef SIGQUIT
        signals_.add(SIGQUIT);
#endif
#ifdef SIGBREAK
        signals_.add(SIGBREAK);
#endif

        signals_.async_wait([this](const std::error_code &ec, int /*signo*/)
        {
            if(!ec)
                closeAll();
        });
    }

    std::weak_ptr<IrcClient> IrcClientPool::connect(const std::string &host, uint16_t port, std::string encoding,
        std::vector<std::string> nicknames, bool ssl, std::function<void (IrcClient &)> constructCb)
    {
        std::shared_ptr<IrcClient> client(new IrcClient(*this, nextConnectionId_ ++));
        if(constructCb)
        {
            constructCb(*client);
        }

        client->connect(host, port, std::move(encoding), std::move(nicknames), ssl);
        {
            std::lock_guard<std::mutex> lock(clientsLock_);
            clients_.emplace(client->connectionId_, client);
        }
        return client;
    }

    void IrcClientPool::closeAll()
    {
        signals_.cancel();
        decltype(clients_) clients;
        {
            std::lock_guard<std::mutex> lock(clientsLock_);
            stopping_ = true;
            clients.swap(clients_);
        }
        for(auto &p: clients)
        {
            p.second->close();
        }
    }

    void IrcClientPool::closed(const std::shared_ptr<IrcClient> &client)
    {
        std::lock_guard<std::mutex> lock(clientsLock_);
        auto it = clients_.find(client->connectionId_);
        if(it != clients_.end())
        {
            if(stopping_ || client->quitReady_)
            {
                clients_.erase(it);
                return;
            }
            // Retain one logical client; only its inactive attempt is replaced after the delay.
            client->retryTimer_.expires_after(std::chrono::seconds(3));
            client->retryTimer_.async_wait([this, client](const std::error_code &ec)
            {
                if(!ec && !stopping_ && !client->quitReady_) client->startAttempt();
            });
        }
    }
}
