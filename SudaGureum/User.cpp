#include "Common.h"

#include "User.h"

#include "DB.h"
#include "Configure.h"
#include "IrcClient.h"
#include "Log.h"
#include "SCrypt.h"
#include "Session.h"

namespace SudaGureum
{
    namespace
    {
        struct NotifyConversation
        {
            User &user;
            std::string server;
            std::string channel{};
            ~NotifyConversation() { try { user.publishChannelConversation(server, channel); } catch(...) {} }
        };
        struct NotifyStoredConversation
        {
            Archive &archive;
            std::string server;
            int64_t conversation;
            ~NotifyStoredConversation() { try { archive.publish(server, conversation); } catch(...) {} }
        };
        bool peerSendAvailable(const ConversationRecord &record, const IrcClient::PeerAvailability &scope)
        {
            const auto address = PeerAddress::from(record.target_, scope.caseMapping_);
            return scope.ready_ && address && record.caseMapping_ == address->caseMapping_ &&
                record.foldedNickname_ == address->foldedNickname_ &&
                ircNicknameKey(record.target_, scope.caseMapping_) != ircNicknameKey(scope.nickname_, scope.caseMapping_) &&
                scope.channelTypes_.find(record.target_.front()) == std::string::npos;
        }
        struct NotifyRoster
        {
            User &user;
            std::string server, channel;
            ~NotifyRoster() { try { user.publishRoster(server, channel); } catch(...) {} }
        };
        std::string newOpaqueToken()
        {
            std::array<uint8_t, 16> bytes;
            if(!fillSecureRandomBytes(bytes)) throw std::runtime_error("Cannot generate an opaque token");
            std::string token;
            for(const auto byte : bytes) token += std::format("{:02x}", byte);
            return token;
        }

        void validateServerDisplayName(std::string &displayName)
        {
            boost::trim(displayName);
            if(displayName.empty() || std::ranges::any_of(displayName, [](unsigned char c) { return c < ' ' || c == 127; }))
                throw std::invalid_argument("Enter a nonempty server display name without control characters");
            try { decodeUtf8(displayName); }
            catch(const std::exception &) { throw std::invalid_argument("The server display name must be valid UTF-8"); }
        }
    }

    User::User(std::string userId, IrcClientPool &ircClientPool, const UserServerInfoSet &servers)
        : userId_(std::move(userId))
        , ircClientPool_(ircClientPool)
        , archive_(userId_)
    {
        if(servers.empty()) return; // Archive-only callers do not seed or connect a server.
        for(const auto &info : ArchiveDB::instance().initializeServers(userId_, *servers.begin()))
        {
            Server server;
            server.editRevision_ = newOpaqueToken();
            *static_cast<UserServerInfo *>(&server) = info;
            server.catalog_ = archive_.loadChannels(info.name_);
            for(const auto &[channel, key] : archive_.channelKeys(info.name_))
                membershipKeys_[{info.name_, channel}] = key;
            server.channels_.clear();
            for(const auto &channel : server.catalog_.channels_)
            {
                server.channels_.push_back(channel.channel_);
                channelConversationIds_[{info.name_, channel.channel_}] = channel.id_;
                membershipRevisions_[{info.name_, channel.channel_}] = newOpaqueToken();
                memberships_[{info.name_, channel.channel_}] =
                    {channel.desiredMembership_ ? (info.desiredConnection_ ? MembershipInfo::Joining : MembershipInfo::Stopped) :
                        MembershipInfo::Archived, {}};
            }
            if(!servers_.insert(std::move(server)).second)
                throw std::runtime_error("Saved IRC profiles have duplicate server keys");
        }
    }

    User::User(const UserEntry &userEntry, IrcClientPool &ircClientPool)
        : User(userEntry.userId_, ircClientPool, userEntry.servers_)
    {
    }

    User::ServerSet User::servers() const
    {
        std::lock_guard<std::mutex> lock(serversLock_);
        auto snapshot = servers_;
        std::set<std::string> usedLabels, duplicates;
        for(const auto &server : snapshot)
            if(!usedLabels.insert(server.displayName_).second) duplicates.insert(server.displayName_);
        for(auto it = snapshot.begin(); it != snapshot.end(); ++it)
            snapshot.modify(it, [&](Server &server)
            {
                server.label_ = server.displayName_;
                if(duplicates.contains(server.displayName_))
                {
                    server.label_ += std::format(" ({}:{})", server.host_, server.port_);
                    // Profiles may even share an endpoint, or a user may have named another profile like this label.
                    while(!usedLabels.insert(server.label_).second) server.label_ += " [" + server.name_ + "]";
                }
                if(auto client = server.ircClient_.lock()) server.connectionInfo_ = client->connectionInfo();
                else server.connectionInfo_ = {server.desiredConnection_ ? IrcClient::ConnectionInfo::Connecting :
                    IrcClient::ConnectionInfo::Stopped, {}};
            });
        return snapshot;
    }

    void User::renameServer(const std::string &serverName, std::string displayName)
    {
        NotifyConversation notify{*this, serverName};
        std::lock_guard<std::mutex> lock(serversLock_);
        const auto server = servers_.find(serverName);
        if(server == servers_.end() || server->name_ != serverName)
            throw std::out_of_range("Server profile not found");
        if(displayName == server->displayName_) return;
        validateServerDisplayName(displayName);
        ArchiveDB::instance().renameServer(userId_, server->name_, displayName);
        [[maybe_unused]] const auto modified = servers_.modify(server, [&displayName](Server &profile) { profile.displayName_.swap(displayName); });
        assert(modified);
    }

    void User::setServerConnection(const std::string &serverName, bool desired)
    {
        auto completed = std::make_shared<std::promise<void>>();
        auto phase = std::make_shared<std::atomic<int>>(0);
        auto result = completed->get_future();
        ircClientPool_.dispatch([self = shared_from_this(), serverName, desired, completed, phase]
        {
            int queued = 0;
            if(!phase->compare_exchange_strong(queued, 1)) return;
            try
            {
                NotifyConversation notify{*self, serverName};
                Server profile;
                {
                    std::lock_guard<std::mutex> lock(self->serversLock_);
                    const auto server = self->servers_.find(serverName);
                    if(server == self->servers_.end() || server->name_ != serverName)
                        throw std::out_of_range("Server profile not found");
                    if(server->desiredConnection_ == desired && (desired ? !server->ircClient_.expired() : server->ircClient_.expired()))
                    {
                        completed->set_value();
                        return;
                    }
                    // No connection or cancellation work starts until the saved intent succeeds.
                    ArchiveDB::instance().setServerConnection(self->userId_, serverName, desired);
                    self->servers_.modify(server, [desired](Server &value) { value.desiredConnection_ = desired; });
                    profile = *server;
                }
                if(!desired)
                {
                    // Keep this client selected through disconnect so its outcomes and collection boundary settle once.
                    if(auto client = profile.ircClient_.lock()) self->ircClientPool_.disconnect(client);
                    {
                        std::lock_guard<std::mutex> lock(self->collectionStateLock_);
                        for(const auto &record : profile.catalog_.channels_)
                        {
                            self->sendAvailability_[{serverName, record.channel_}] = false;
                            self->memberships_[{serverName, record.channel_}] =
                                {record.desiredMembership_ ? MembershipInfo::Stopped : MembershipInfo::Archived, {}};
                            self->markTopicStale(serverName, record.channel_);
                        }
                    }
                    std::lock_guard<std::mutex> lock(self->serversLock_);
                    self->servers_.modify(self->servers_.find(serverName), [](Server &value) { value.ircClient_.reset(); });
                }
                else
                {
                    {
                        std::lock_guard<std::mutex> lock(self->collectionStateLock_);
                        for(const auto &record : profile.catalog_.channels_)
                            self->memberships_[{serverName, record.channel_}] =
                                {record.desiredMembership_ ? MembershipInfo::Joining : MembershipInfo::Archived, {}};
                    }
                    auto client = self->ircClientPool_.connect(profile.host_, profile.port_, profile.encoding_,
                        profile.nicknames_, profile.ssl_, profile.connectionOptions_,
                        [self](IrcClient &irc) { self->onIrcClientCreate(irc); });
                    std::lock_guard<std::mutex> lock(self->serversLock_);
                    self->servers_.modify(self->servers_.find(serverName), [&client](Server &value) { value.ircClient_ = client; });
                }
                completed->set_value();
            }
            catch(...) { completed->set_exception(std::current_exception()); }
        });
        if(result.wait_for(std::chrono::seconds(5)) != std::future_status::ready)
        {
            int queued = 0;
            if(phase->compare_exchange_strong(queued, 2))
                throw std::runtime_error("IRC connection request timed out");
        }
        result.get();
    }

    void User::retryServerConnection(const std::string &serverName, const std::string &token)
    {
        auto completed = std::make_shared<std::promise<void>>();
        auto phase = std::make_shared<std::atomic<int>>(0);
        auto result = completed->get_future();
        ircClientPool_.dispatch([self = shared_from_this(), serverName, token, completed, phase]
        {
            int queued = 0;
            if(!phase->compare_exchange_strong(queued, 1)) return;
            try
            {
                NotifyConversation notify{*self, serverName};
                std::shared_ptr<IrcClient> client;
                {
                    std::lock_guard<std::mutex> lock(self->serversLock_);
                    const auto server = self->servers_.find(serverName);
                    if(server == self->servers_.end() || server->name_ != serverName)
                        throw std::out_of_range("Server profile not found");
                    if(server->desiredConnection_) client = server->ircClient_.lock();
                }
                if(client) client->retryConnection(token);
                completed->set_value();
            }
            catch(...) { completed->set_exception(std::current_exception()); }
        });
        if(result.wait_for(std::chrono::seconds(5)) != std::future_status::ready)
        {
            int queued = 0;
            if(phase->compare_exchange_strong(queued, 2))
                throw std::runtime_error("IRC retry request timed out");
        }
        result.get();
    }

    void User::addServer(std::string displayName, std::string host, const std::string &port, bool tls, std::string nickname,
        std::string password, IrcClient::NickServSettings nickServ, StartupCommands startupCommands)
    {
        NotifyConversation notify{*this, {}};
        validateServerDisplayName(displayName);
        Server profile;
        profile.editRevision_ = newOpaqueToken();
        nickServ.validate();
        if(!nickServ.password.empty() || !nickServ.account.empty()) profile.nickServRevision_ = newOpaqueToken();
        profile.connectionOptions_.nickServ_ = std::move(nickServ);
        profile.connectionOptions_.startupCommands_ = std::move(startupCommands);
        validateIrcServerPassword(password);
        profile.connectionOptions_.serverPassword_ = std::move(password);
        if(!profile.connectionOptions_.serverPassword_.empty()) profile.passwordRevision_ = newOpaqueToken();
        profile.port_ = validateIrcConnectionSettings(host, port, nickname);
        profile.displayName_ = std::move(displayName); profile.host_ = std::move(host);
        profile.nicknames_ = {std::move(nickname)}; profile.ssl_ = tls;
        profile.encoding_ = "UTF-8"; profile.desiredConnection_ = false;
        std::lock_guard<std::mutex> lock(serversLock_);
        do
        {
            profile.name_ = newOpaqueToken();
        } while(servers_.find(profile.name_) != servers_.end());
        ArchiveDB::instance().addServer(userId_, profile);
        if(!servers_.insert(std::move(profile)).second) throw std::runtime_error("Server profile key is already in use");
    }

    bool User::editServer(const std::string &serverName, ConnectionSettings settings, std::optional<ConnectionSettings> original,
        std::optional<PasswordEdit> password, std::optional<NickServEdit> nickServ, std::optional<StartupCommandsEdit> startup)
    {
        auto completed = std::make_shared<std::promise<bool>>();
        auto phase = std::make_shared<std::atomic<int>>(0);
        auto result = completed->get_future();
        ircClientPool_.dispatch([self = shared_from_this(), serverName, settings = std::move(settings),
            original = std::move(original), password = std::move(password), nickServ = std::move(nickServ),
            startup = std::move(startup), completed, phase]() mutable
        {
            int queued = 0;
            if(!phase->compare_exchange_strong(queued, 1)) return;
            try
            {
                NotifyConversation notify{*self, serverName};
                std::lock_guard<std::mutex> lock(self->serversLock_);
                const auto server = self->servers_.find(serverName);
                if(server == self->servers_.end() || server->name_ != serverName)
                    throw std::out_of_range("Server profile not found");
                if((password && password->originalRevision != server->passwordRevision_) ||
                    (nickServ && nickServ->originalRevision != server->nickServRevision_) ||
                    (startup && startup->originalRevision != server->connectionOptions_.startupCommands_.revision() &&
                        startup->commands.text() != server->connectionOptions_.startupCommands_.text()))
                {
                    completed->set_value(false);
                    return;
                }
                if(original)
                {
                    auto merge = [](auto &edited, const auto &before, const auto &current)
                    {
                        if(edited == before) edited = current;
                        return edited == current || before == current;
                    };
                    if(!merge(settings.host, original->host, server->host_) ||
                        !merge(settings.port, original->port, std::to_string(server->port_)) ||
                        !merge(settings.tls, original->tls, server->ssl_) ||
                        !merge(settings.nickname, original->nickname, server->nicknames_.front()))
                    {
                        completed->set_value(false);
                        return;
                    }
                }
                auto &[host, port, tls, nickname] = settings;
                const auto number = validateIrcConnectionSettings(host, port, nickname);
                UserServerInfo profile = *server;
                profile.host_ = host; profile.port_ = number; profile.ssl_ = tls; profile.nicknames_ = {nickname};
                auto &options = profile.connectionOptions_;
                if(startup) options.startupCommands_ = std::move(startup->commands);
                if(password)
                {
                    validateIrcServerPassword(password->value);
                    options.serverPassword_ = std::move(password->value);
                    profile.passwordRevision_ = newOpaqueToken();
                }
                if(nickServ)
                {
                    options.nickServ_.account = std::move(nickServ->account);
                    if(nickServ->password) options.nickServ_.password = std::move(*nickServ->password);
                    options.nickServ_.validate();
                    profile.nickServRevision_ = newOpaqueToken();
                }
                // Allocate the worker's snapshot before committing the profile.
                auto nextOptions = options;
                auto nextNicknames = profile.nicknames_;
                auto editRevision = newOpaqueToken();
                const auto client = server->ircClient_.lock();
                ArchiveDB::instance().editServer(self->userId_, profile);
                [[maybe_unused]] const auto modified = self->servers_.modify(server, [&](Server &value)
                {
                    static_cast<UserServerInfo &>(value) = std::move(profile);
                    value.editRevision_.swap(editRevision);
                });
                assert(modified);
                if(client) client->configureNextConnection(std::move(host), number, std::move(nextNicknames), tls, std::move(nextOptions));
                completed->set_value(true);
            }
            catch(...) { completed->set_exception(std::current_exception()); }
        });
        if(result.wait_for(std::chrono::seconds(5)) != std::future_status::ready)
        {
            int queued = 0;
            if(phase->compare_exchange_strong(queued, 2))
                throw std::runtime_error("IRC settings request timed out");
        }
        return result.get();
    }

    ChannelRecord User::joinServerChannel(const std::string &serverName, const std::string &channel,
        const std::string &key, JoinMode mode)
    {
        if(mode == JoinMode::Composer && !key.empty()) throw std::invalid_argument("Composer join requires a keyless target");
        return requestChannelJoin(serverName, std::nullopt, channel, key, mode);
    }

    ChannelRecord User::rejoinChannel(const std::string &serverName, int64_t channelId, const std::string &key)
    {
        return requestChannelJoin(serverName, channelId, {}, key, JoinMode::ProtectedForm);
    }

    ChannelRecord User::requestChannelJoin(const std::string &serverName, std::optional<int64_t> channelId,
        const std::string &channel, const std::string &key, JoinMode mode)
    {
        const auto snapshot = servers();
        const auto server = snapshot.find(serverName);
        if(server == snapshot.end() || server->name_ != serverName) throw std::out_of_range("Server profile not found");
        auto client = server->ircClient_.lock();
        if(!client) throw std::runtime_error("IRC connection is unavailable");
        auto completed = std::make_shared<std::promise<ChannelRecord>>();
        auto phase = std::make_shared<std::atomic<int>>(0); // Queued, running, or canceled before execution.
        auto result = completed->get_future();
        client->dispatch([self = shared_from_this(), serverName, channelId, channel, key, mode, completed, phase](IrcClient &irc)
        {
            int queued = 0;
            if(!phase->compare_exchange_strong(queued, 1)) return;
            try
            {
                NotifyConversation notify{*self, serverName};
                ChannelRecord record;
                Server updated;
                bool added = false;
                std::string selectedKey;
                {
                    std::lock_guard<std::mutex> lock(self->serversLock_);
                    auto server = self->servers_.find(serverName);
                    if(server == self->servers_.end() || !server->desiredConnection_ || server->ircClient_.lock().get() != &irc)
                        throw std::runtime_error("IRC server is unavailable");
                    const bool composer = mode == JoinMode::Composer;
                    if(composer && irc.connectionInfo().state_ != IrcClient::ConnectionInfo::Connected)
                        throw std::runtime_error("IRC server is unavailable");
                    if(composer && !irc.validJoinTarget(channel, {})) throw std::invalid_argument("Invalid channel target");
                    const auto &records = server->catalog_.channels_;
                    auto existing = records.end();
                    if(channelId)
                    {
                        existing = std::ranges::find(records, *channelId, &ChannelRecord::id_);
                        if(existing == records.end()) throw std::invalid_argument("Channel not found");
                        for(const auto &other : records)
                            if(other.id_ != existing->id_ && irc.sameChannel(other.channel_, existing->channel_) &&
                                (other.desiredMembership_ || self->membershipInfo(serverName, other.channel_).state_ == MembershipInfo::Leaving))
                                throw std::domain_error("An equivalent channel membership is already selected");
                    }
                    else
                    {
                        existing = std::ranges::find_if(records, [&irc, &channel](const auto &entry)
                            { return entry.desiredMembership_ && irc.sameChannel(entry.channel_, channel); });
                        if(existing == records.end()) existing = std::ranges::find(records, channel, &ChannelRecord::channel_);
                        if(existing == records.end()) existing = std::ranges::find_if(records, [&irc, &channel](const auto &entry)
                            { return irc.sameChannel(entry.channel_, channel); });
                        std::optional<ChannelJoinRequiresForm> protectedJoin;
                        std::lock_guard<std::mutex> stateLock(self->collectionStateLock_);
                        for(auto other = records.begin(); other != records.end(); ++other)
                        {
                            if(!irc.sameChannel(other->channel_, channel)) continue;
                            const auto address = std::make_pair(serverName, other->channel_);
                            const auto state = self->memberships_.find(address);
                            if(state != self->memberships_.end() && state->second.state_ == MembershipInfo::Leaving)
                                throw std::domain_error("The previous departure is still awaiting confirmation");
                            if(!composer) continue;
                            const bool refused = state != self->memberships_.end() && state->second.state_ == MembershipInfo::Refused;
                            const auto savedKey = self->membershipKeys_.find(address);
                            const bool replacesKey = other == existing && !other->desiredMembership_ &&
                                savedKey != self->membershipKeys_.end() && !savedKey->second.empty();
                            if((refused || replacesKey) && (!protectedJoin || other == existing))
                                protectedJoin = ChannelJoinRequiresForm{other->id_, refused};
                        }
                        if(protectedJoin) throw *protectedJoin;
                    }
                    const auto &target = existing == records.end() ? channel : existing->channel_;
                    if(!irc.validJoinTarget(target, key)) throw std::invalid_argument("Invalid channel target or key");
                    // Resolve equivalent names before persistence, on the same path as IRC replies and retries.
                    added = existing == server->catalog_.channels_.end();
                    if(!added && self->membershipInfo(serverName, existing->channel_).state_ == MembershipInfo::Leaving)
                        throw std::domain_error("The previous departure is still awaiting confirmation");
                    const bool acceptKey = added || !existing->desiredMembership_ ||
                        self->membershipInfo(serverName, existing->channel_).state_ == MembershipInfo::Refused;
                    std::lock_guard<std::mutex> stateLock(self->collectionStateLock_);
                    if(acceptKey)
                    {
                        const auto archiveChannel = added ? channel : existing->channel_;
                        auto revision = newOpaqueToken();
                        auto &savedRevision = self->membershipRevisions_[{serverName, archiveChannel}];
                        record = self->archive_.selectChannel(serverName, archiveChannel, key);
                        savedRevision.swap(revision);
                        self->servers_.modify(server, [&record, added](Server &value)
                        {
                            if(added)
                            {
                                value.catalog_.channels_.push_back(record);
                                value.channels_.push_back(record.channel_);
                            }
                            else *std::ranges::find(value.catalog_.channels_, record.id_, &ChannelRecord::id_) = record;
                        });
                    }
                    else record = *existing;
                    updated = *server;
                    self->channelConversationIds_[{serverName, record.channel_}] = record.id_;
                    // Only a new selection or an explicitly refused attempt accepts a replacement key.
                    // Duplicate clicks while joining or joined must retain the original membership's key.
                    if(acceptKey)
                        self->membershipKeys_[{serverName, record.channel_}] = key;
                    selectedKey = self->membershipKeys_[{serverName, record.channel_}];
                    if(!self->sendAvailability_[{serverName, record.channel_}])
                    {
                        self->memberships_[{serverName, record.channel_}] = {MembershipInfo::Joining, {}};
                        self->markTopicStale(serverName, record.channel_);
                    }
                    self->channelSendState(serverName, record.channel_).feedback_.clear();
                }
                if(added) self->updateCollection(updated, record.channel_, std::nullopt);
                irc.join(record.channel_, selectedKey);
                completed->set_value(record);
            }
            catch(...) { completed->set_exception(std::current_exception()); }
        });
        // A stopped IRC loop must not prevent HTTP workers from shutting down.
        if(result.wait_for(std::chrono::seconds(5)) != std::future_status::ready)
        {
            int queued = 0;
            if(phase->compare_exchange_strong(queued, 2))
                throw std::runtime_error("IRC membership request timed out");
            // Once persistence begins, report its completed result rather than a timeout followed by a late JOIN.
        }
        return result.get();
    }

    ChannelRecord User::partChannel(const std::string &serverName, int64_t channelId,
        const std::optional<std::string> &membershipRevision)
    {
        auto completed = std::make_shared<std::promise<ChannelRecord>>();
        auto phase = std::make_shared<std::atomic<int>>(0);
        auto result = completed->get_future();
        ircClientPool_.dispatch([self = shared_from_this(), serverName, channelId, membershipRevision, completed, phase]
        {
            int queued = 0;
            if(!phase->compare_exchange_strong(queued, 1)) return;
            try
            {
                NotifyConversation notify{*self, serverName};
                ChannelRecord record;
                std::shared_ptr<IrcClient> client;
                {
                    std::lock_guard<std::mutex> lock(self->serversLock_);
                    auto server = self->servers_.find(serverName);
                    if(server == self->servers_.end()) throw std::invalid_argument("Channel not found");
                    const auto existing = std::ranges::find(server->catalog_.channels_, channelId, &ChannelRecord::id_);
                    if(existing == server->catalog_.channels_.end()) throw std::invalid_argument("Channel not found");
                    std::lock_guard<std::mutex> stateLock(self->collectionStateLock_);
                    auto &savedRevision = self->membershipRevisions_.at({serverName, existing->channel_});
                    if(membershipRevision && (!existing->desiredMembership_ || *membershipRevision != savedRevision))
                        throw std::domain_error("The saved channel membership has changed");
                    client = server->ircClient_.lock();
                    if(!client && server->desiredConnection_) throw std::runtime_error("IRC connection is unavailable");
                    if(!existing->desiredMembership_)
                    {
                        completed->set_value(*existing);
                        return;
                    }
                    auto revision = newOpaqueToken();
                    const auto pending = self->pendingCollection_.find({serverName, existing->channel_});
                    const std::deque<CollectionTransition> noPending;
                    // Pending boundaries, deliberate absence, selection and key removal share one transaction.
                    // Keep the buffered boundaries and current membership unchanged if any part fails.
                    record = self->archive_.deselectChannel(serverName, channelId,
                        pending == self->pendingCollection_.end() ? noPending : pending->second);
                    savedRevision.swap(revision);
                    self->pendingCollection_.erase({serverName, record.channel_});
                    self->servers_.modify(server, [&record](Server &value)
                    {
                        *std::ranges::find(value.catalog_.channels_, record.id_, &ChannelRecord::id_) = record;
                    });
                    ++ self->membershipGenerations_[{serverName, record.channel_}];
                    self->membershipKeys_.erase({serverName, record.channel_});
                    self->sendAvailability_[{serverName, record.channel_}] = false;
                    self->collectingChannels_.erase({serverName, record.channel_});
                    self->memberships_[{serverName, record.channel_}] = {MembershipInfo::Leaving, {}};
                    self->markTopicStale(serverName, record.channel_);
                    self->channelSendState(serverName, record.channel_).feedback_.clear();
                }
                if(!client || !client->part(record.channel_, "Leaving"))
                {
                    std::lock_guard<std::mutex> lock(self->collectionStateLock_);
                    self->memberships_[{serverName, record.channel_}] = {MembershipInfo::Archived, {}};
                }
                completed->set_value(record);
            }
            catch(...) { completed->set_exception(std::current_exception()); }
        });
        if(result.wait_for(std::chrono::seconds(5)) != std::future_status::ready)
        {
            int queued = 0;
            if(phase->compare_exchange_strong(queued, 2))
                throw std::runtime_error("IRC membership request timed out");
        }
        return result.get();
    }

    User::MembershipInfo User::membershipInfo(const std::string &serverName, const std::string &channel)
    {
        std::lock_guard<std::mutex> lock(collectionStateLock_);
        return memberships_[{serverName, channel}];
    }

    User::TopicInfo User::topicInfo(const std::string &serverName, const std::string &channel)
    {
        std::lock_guard<std::mutex> lock(collectionStateLock_);
        return topics_[{serverName, channel}];
    }


    User::ConversationState User::conversationState(const std::string &serverName, int64_t conversationId)
    {
        auto record = archive_.conversation(serverName, conversationId);
        if(!record) throw std::out_of_range("Conversation not found");
        const auto peer = record->kind_ == ConversationKind::Peer ? peerAvailability(serverName) : IrcClient::PeerAvailability{};
        std::lock_guard<std::mutex> lock(collectionStateLock_);
        const auto &send = sendStates_[{serverName, conversationId}];
        if(record->kind_ == ConversationKind::Peer)
            return {{}, {MembershipInfo::Stopped, {}}, peerSendAvailable(*record, peer), send.feedback_, send.revision_};
        const auto key = std::make_pair(serverName, record->target_);
        const auto &topic = topics_[key];
        const auto revision = membershipRevisions_.find(key);
        return {topic, memberships_[key], sendAvailability_[key], send.feedback_, send.revision_,
            memberships_[key].state_ == MembershipInfo::Joined ? topic.joinToken_ : std::string{},
            revision == membershipRevisions_.end() ? std::string{} : revision->second};
    }

    std::shared_ptr<const User::Roster> User::roster(const std::string &server, int64_t channelId)
    {
        std::lock_guard<std::mutex> lock(collectionStateLock_);
        const auto found = rosters_.find({server, channelId});
        return found == rosters_.end() ? std::make_shared<const Roster>() : found->second;
    }

    std::optional<User::ControlTarget> User::channelControlTarget(const std::string &server, int64_t channelId,
        const std::string &joinToken, Whois::Clock::time_point accepted)
    {
        std::scoped_lock lock(serversLock_, collectionStateLock_);
        const auto profile = servers_.find(server);
        if(profile == servers_.end() || profile->name_ != server || !profile->desiredConnection_) return std::nullopt;
        const auto client = profile->ircClient_.lock();
        const auto record = std::ranges::find(profile->catalog_.channels_, channelId, &ChannelRecord::id_);
        if(!client || record == profile->catalog_.channels_.end() || !record->desiredMembership_) return std::nullopt;
        const auto key = std::make_pair(server, record->channel_);
        const auto state = memberships_.find(key);
        const auto topic = topics_.find(key);
        if(state == memberships_.end() || state->second.state_ != MembershipInfo::Joined || topic == topics_.end() ||
            joinToken.empty() || topic->second.joinToken_ != joinToken || topic->second.attempt_.empty() ||
            !topic->second.membership_) return std::nullopt;
        auto scope = std::make_shared<IrcClient::ControlScope>();
        scope->channel_ = record->channel_; scope->attempt_ = topic->second.attempt_;
        scope->membership_ = topic->second.membership_; scope->joinToken_ = joinToken; scope->accepted_ = accepted;
        return ControlTarget{client, std::move(scope)};
    }

    bool User::currentChannelControl(const std::string &server, int64_t channelId, const IrcClient::ControlScope &scope)
    {
        if(!scope.current_) return false;
        const auto target = channelControlTarget(server, channelId, scope.joinToken_, scope.accepted_);
        if(!target || target->scope_->attempt_ != scope.attempt_ || target->scope_->membership_ != scope.membership_ ||
            target->scope_->channel_ != scope.channel_) return false;
        if(scope.memberToken_.empty()) return true;
        const auto member = whoisTarget(server, channelId, scope.rosterMembership_, scope.memberToken_, scope.accepted_);
        return member && member->client_ == target->client_ && member->scope_->attempt_ == scope.attempt_ &&
            member->scope_->membership_ == scope.membership_ && member->scope_->nickname_ == scope.nickname_ &&
            member->scope_->mappingGeneration_ == scope.mappingGeneration_ &&
            member->scope_->availabilityGeneration_ == scope.availabilityGeneration_;
    }

    std::optional<User::WhoisTarget> User::whoisTarget(const std::string &server, int64_t channelId,
        uint64_t publicMembership, const std::string &token, Whois::Clock::time_point accepted)
    {
        std::scoped_lock lock(serversLock_, collectionStateLock_);
        const auto profile = servers_.find(server);
        if(profile == servers_.end() || profile->name_ != server || !profile->desiredConnection_) return std::nullopt;
        const auto client = profile->ircClient_.lock();
        const auto record = std::ranges::find(profile->catalog_.channels_, channelId, &ChannelRecord::id_);
        if(!client || record == profile->catalog_.channels_.end() || !record->desiredMembership_) return std::nullopt;
        const auto key = std::make_pair(server, record->channel_);
        const auto state = memberships_.find(key);
        const auto topic = topics_.find(key);
        const auto roster = rosters_.find({server, channelId});
        if(state == memberships_.end() || state->second.state_ != MembershipInfo::Joined || topic == topics_.end() ||
            roster == rosters_.end() || roster->second->state_ != "ready" || !publicMembership ||
            publicMembership != topic->second.rosterMembership_ || publicMembership != roster->second->membership_) return std::nullopt;
        const auto &members = roster->second->members_;
        const auto member = std::ranges::find(members, token, &IrcClient::Participant::token_);
        if(token.empty() || member == members.end()) return std::nullopt;
        auto scope = std::make_shared<IrcClient::WhoisScope>();
        scope->channel_ = record->channel_; scope->attempt_ = topic->second.attempt_;
        scope->nickname_ = member->nickname_; scope->memberToken_ = token;
        scope->membership_ = topic->second.membership_; scope->rosterMembership_ = publicMembership;
        scope->availabilityGeneration_ = roster->second->availabilityGeneration_;
        scope->mappingGeneration_ = roster->second->mappingGeneration_; scope->client_ = client; scope->accepted_ = accepted;
        return WhoisTarget{client, std::move(scope)};
    }

    bool User::currentWhois(const std::string &server, int64_t channelId, const IrcClient::WhoisScope &scope)
    {
        if(!scope.current_) return false;
        const auto target = whoisTarget(server, channelId, scope.rosterMembership_, scope.memberToken_, scope.accepted_);
        return target && target->client_ == scope.client_.lock() && target->scope_->attempt_ == scope.attempt_ &&
            target->scope_->nickname_ == scope.nickname_ && target->scope_->membership_ == scope.membership_ &&
            target->scope_->mappingGeneration_ == scope.mappingGeneration_ &&
            target->scope_->availabilityGeneration_ == scope.availabilityGeneration_;
    }

    uint64_t User::observeRoster(std::string server, int64_t channelId, std::function<void()> changed)
    {
        std::lock_guard<std::mutex> lock(rosterObserversLock_);
        const auto id = ++nextRosterObserver_;
        rosterObservers_.emplace(id, RosterObserver{std::move(server), channelId, std::move(changed)});
        return id;
    }

    void User::detachRoster(uint64_t observer)
    {
        std::lock_guard<std::mutex> lock(rosterObserversLock_);
        rosterObservers_.erase(observer);
    }

    void User::publishRoster(const std::string &server, const std::string &channel)
    {
        // Resolve the saved catalog before observer selection. Never invoke user
        // callbacks under collection, catalog or observer locks.
        std::optional<int64_t> channelId;
        if(!channel.empty())
        {
        const auto saved = servers();
            const auto found = saved.find(server);
            if(found == saved.end()) return;
            for(const auto &record : found->catalog_.channels_)
                if(record.channel_ == channel) channelId = record.id_;
            if(!channelId) return;
        }
        std::vector<std::function<void()>> callbacks;
        {
        std::lock_guard<std::mutex> lock(rosterObserversLock_);
            for(const auto &[id, observer] : rosterObservers_)
                if((server.empty() || observer.server_ == server) && (!channelId || observer.channelId_ == *channelId))
                    callbacks.push_back(observer.changed_);
        }
        for(const auto &callback : callbacks) callback();
    }

    void User::onIrcClientChannelRoster(const IrcClient::ChannelRosterArgs &args)
    {
        auto client = args.ircClient_.lock();
        const auto info = client ? serverInfo(client.get()) : std::nullopt;
        if(!info) return;
        std::vector<ChannelRecord> matches;
        for(const auto &record : info->catalog_.channels_)
            if(record.desiredMembership_ && client->sameChannel(record.channel_, args.channel_)) matches.push_back(record);
        if(matches.empty()) return;
        NotifyRoster notify{*this, info->name_, matches.size() == 1 ? matches.front().channel_ : std::string{}};
        // Copy the potentially large immutable data before acquiring the state
        // lock. The owning IRC worker serializes lifecycle changes and catalog edits.
        auto snapshot = std::make_shared<Roster>(*args.roster_);
        std::lock_guard<std::mutex> lock(collectionStateLock_);
        if(matches.size() != 1)
        {
            for(const auto &record : matches)
            {
                auto cleared = std::make_shared<Roster>();
                cleared->mappingGeneration_ = args.roster_->mappingGeneration_;
                cleared->caseMapping_ = args.roster_->caseMapping_;
                cleared->availabilityGeneration_ = ++nextRosterAvailability_;
                cleared->revision_ = ++nextRosterRevision_;
                rosters_[{info->name_, record.id_}] = std::move(cleared);
                rosterChannelIds_[{info->name_, record.channel_}] = record.id_;
            }
            return;
        }
        const auto &record = matches.front();
        const auto key = std::make_pair(info->name_, record.channel_);
        const auto &topic = topics_[key];
        if(memberships_[key].state_ != MembershipInfo::Joined || topic.attempt_ != args.attempt_ ||
            !topic.membership_ || topic.membership_ != args.roster_->membership_) return;
        const auto previous = rosters_.find({info->name_, record.id_});
        snapshot->availabilityGeneration_ = previous != rosters_.end() && previous->second->state_ == snapshot->state_ ?
            previous->second->availabilityGeneration_ : ++nextRosterAvailability_;
        snapshot->membership_ = topic.rosterMembership_;
        snapshot->revision_ = ++nextRosterRevision_;
        rosterChannelIds_[key] = record.id_;
        rosters_[{info->name_, record.id_}] = std::move(snapshot);
    }

    void User::markTopicStale(const std::string &serverName, const std::string &channel)
    {
        const auto rosterId = rosterChannelIds_.find({serverName, channel});
        if(rosterId != rosterChannelIds_.end())
        {
            auto cleared = std::make_shared<Roster>();
            cleared->availabilityGeneration_ = ++nextRosterAvailability_;
            cleared->revision_ = ++nextRosterRevision_;
            rosters_[{serverName, rosterId->second}] = std::move(cleared);
        }
        auto &topic = topics_[{serverName, channel}];
        if(topic.current_)
        {
            topic.current_ = false;
            ++topic.revision_;
        }
        topic.attempt_.clear(); topic.joinToken_.clear();
        topic.membership_ = 0;
    }

    std::optional<ChannelRecord> User::membershipRecord(const Server &server, const IrcClient &client, const std::string &target)
    {
        for(const auto &record : server.catalog_.channels_)
            if(record.desiredMembership_ && client.sameChannel(record.channel_, target)) return record;
        std::lock_guard<std::mutex> lock(collectionStateLock_);
        for(const auto &record : server.catalog_.channels_)
            if(client.sameChannel(record.channel_, target) &&
                memberships_[{server.name_, record.channel_}].state_ == MembershipInfo::Leaving) return record;
        return std::nullopt;
    }

    void User::connectToServers()
    {
        try { recoverSubmissions(); }
        catch(const std::exception &error)
        {
            Log::instance().error("Submission recovery failed for user '{}': {}", userId_, error.what());
        }
        for(const auto &info : servers())
        {
            for(const auto &channel : info.channels_)
                updateCollection(info, channel, std::nullopt);
            if(!info.desiredConnection_) continue;
            const auto client = ircClientPool_.connect(info.host_, info.port_, info.encoding_,
                info.nicknames_, info.ssl_, info.connectionOptions_,
                std::bind(&User::onIrcClientCreate, this, std::placeholders::_1));
            std::lock_guard<std::mutex> lock(serversLock_);
            [[maybe_unused]] const auto res = servers_.modify(servers_.find(info.name_), [&client](Server &server) { server.ircClient_ = client; });
            assert(res);
        }
    }

    std::optional<User::Server> User::serverInfo(IrcClient *ircClient) const
    {
        std::lock_guard<std::mutex> lock(serversLock_);
        for(auto &info: servers_)
        {
            if(info.ircClient_.lock().get() == ircClient)
            {
                return info;
            }
        }
        return std::nullopt;
    }

    const std::string &User::userId() const
    {
        return userId_;
    }


    std::optional<ConversationRecord> User::conversation(const std::string &serverName, int64_t conversationId,
        std::optional<ConversationKind> expectedKind) const
    {
        {
            std::lock_guard<std::mutex> lock(serversLock_);
            const auto profile = servers_.find(serverName);
            if(profile == servers_.end() || profile->name_ != serverName) return std::nullopt;
        }
        return ArchiveDB::instance().conversation(userId_, serverName, conversationId, expectedKind);
    }

    std::optional<ConversationRecord> User::conversation(int64_t conversationId,
        std::optional<ConversationKind> expectedKind) const
    {
        auto record = ArchiveDB::instance().conversation(userId_, std::nullopt, conversationId, expectedKind);
        if(!record) return std::nullopt;
        std::lock_guard<std::mutex> lock(serversLock_);
        const auto profile = servers_.find(record->serverName_);
        if(profile == servers_.end() || profile->name_ != record->serverName_) return std::nullopt;
        return record;
    }

    void User::sendNotice(const std::string &serverName, int64_t source, std::string target, std::string text,
        Whois::Clock::time_point deadline, std::function<bool()> authorized, NoticeCallback completed)
    {
        std::shared_ptr<IrcClient> client;
        {
            std::lock_guard<std::mutex> lock(serversLock_);
            const auto server = servers_.find(serverName);
            if(server != servers_.end() && server->name_ == serverName && server->desiredConnection_)
                client = server->ircClient_.lock();
        }
        const auto scope = client ? client->peerAvailability() : IrcClient::PeerAvailability{};
        if(!client || !scope.ready_)
        {
            completed(IrcClient::NoticeOutcome::Rejected, "unavailable", {}, {});
            return;
        }
        client->dispatch([self = shared_from_this(), serverName, source, target = std::move(target), text = std::move(text),
            attempt = scope.attempt_, deadline, authorized = std::move(authorized), completed = std::move(completed)](IrcClient &irc)
        {
            const auto containsSavedKey = [self, serverName, target, text]
                { return self->noticeContainsSavedKey(serverName, target, text); };
            if(authorized() && containsSavedKey())
            {
                completed(IrcClient::NoticeOutcome::Rejected, "invalid_content", {}, {});
                return;
            }
            const auto current = [&irc, self, serverName, source, authorized, containsSavedKey]
            {
                if(!authorized() || containsSavedKey()) return false;
                const auto owner = self->serverInfo(&irc);
                return owner && owner->name_ == serverName && owner->desiredConnection_ && self->conversation(serverName, source);
            };
            const auto resolve = [&irc, self, serverName](const std::string &destination) -> std::optional<int64_t>
            {
                const auto owner = self->serverInfo(&irc);
                if(!owner || owner->name_ != serverName || !owner->desiredConnection_) return {};
                std::optional<ChannelRecord> match;
                for(const auto &record : owner->catalog_.channels_)
                {
                    if(!record.desiredMembership_ || !irc.sameChannel(record.channel_, destination)) continue;
                    if(match) return {};
                    match = record;
                }
                if(!match) return {};
                std::lock_guard<std::mutex> lock(self->collectionStateLock_);
                const auto membership = self->memberships_.find({serverName, match->channel_});
                if(membership == self->memberships_.end() || membership->second.state_ != MembershipInfo::Joined ||
                    !self->collectingChannels_.contains({serverName, match->channel_})) return {};
                return match->id_;
            };
            auto archiveText = text;
            irc.submitNotice(std::move(target), std::move(text), attempt, deadline, current, resolve,
                [self, serverName, body = std::move(archiveText), completed = std::move(completed)](IrcClient::NoticeWriteResult outcome)
            {
                std::optional<int64_t> destination, message;
                if(outcome.outcome_ == IrcClient::NoticeOutcome::Written)
                {
                    try
                    {
                        LogLine line{std::chrono::system_clock::now(), outcome.sender_, LogLine::NOTICE, body};
                        line.incoming_ = false;
                        if(outcome.channel_)
                        {
                            message = self->archive_.insert(serverName, *outcome.channel_, line);
                            if(message) destination = outcome.channel_;
                        }
                        else if(const auto address = PeerAddress::from(outcome.target_, outcome.caseMapping_))
                        {
                            const auto saved = self->archive_.insertPeerMessage(serverName, *address, line);
                            destination = saved.first.id_; message = saved.second;
                        }
                    }
                    catch(const std::exception &)
                    {
                        Log::instance().error("Notice archive write failed for user {}", self->userId_);
                    }
                }
                completed(outcome.outcome_, outcome.error_, destination, message);
            });
        });
    }

    void User::ensurePeer(const std::string &serverName, std::string nickname, IrcClient::PeerAvailability scope,
        std::function<bool()> authorized, PeerEnsureCallback completed, std::shared_ptr<IrcClient::WhoisScope> member)
    {
        std::shared_ptr<IrcClient> client;
        {
            std::lock_guard<std::mutex> lock(serversLock_);
            const auto server = servers_.find(serverName);
            if(server != servers_.end() && server->name_ == serverName && server->desiredConnection_)
                client = server->ircClient_.lock();
        }
        if(!client) { completed(std::nullopt, "unavailable"); return; }
        client->dispatch([self = shared_from_this(), serverName, nickname = std::move(nickname), scope = std::move(scope),
            authorized = std::move(authorized), completed = std::move(completed), member = std::move(member)](IrcClient &irc)
        {
            try
            {
                const auto owner = self->serverInfo(&irc);
                if(!owner || owner->name_ != serverName || !owner->desiredConnection_ || !authorized || !authorized() ||
                    !irc.currentPeerScope(scope, nickname) ||
                    (member && (member->nickname_ != nickname || !irc.currentMemberScope(member))))
                { completed(std::nullopt, "stale_scope"); return; }
                const auto address = PeerAddress::from(nickname, scope.caseMapping_);
                if(!address) { completed(std::nullopt, "invalid_content"); return; }
                completed(self->archive_.ensurePeer(serverName, *address), nullptr);
            }
            catch(const std::exception &) { completed(std::nullopt, "unavailable"); }
        });
    }

    void User::publishChannelConversation(const std::string &serverName, const std::string &channel)
    {
        int64_t conversationId = 0;
        if(!channel.empty())
        {
            std::lock_guard<std::mutex> lock(collectionStateLock_);
            const auto found = channelConversationIds_.find({serverName, channel});
            if(found != channelConversationIds_.end()) conversationId = found->second;
        }
        archive_.publish(serverName, conversationId);
        publishRoster(serverName, channel);
    }

    User::SendState &User::channelSendState(const std::string &serverName, const std::string &channel)
    {
        return sendStates_[{serverName, channelConversationIds_.at({serverName, channel})}];
    }

    Archive &User::archive()
    {
        return archive_;
    }

    IrcClient::PeerAvailability User::peerAvailability(const std::string &serverName) const
    {
        std::lock_guard<std::mutex> lock(serversLock_);
        const auto profile = servers_.find(serverName);
        if(profile == servers_.end() || profile->name_ != serverName || !profile->desiredConnection_) return {};
        const auto client = profile->ircClient_.lock();
        return client ? client->peerAvailability() : IrcClient::PeerAvailability{};
    }

    SubmissionReservation User::submit(const Server &server, const ConversationRecord &requested,
        const std::string &id, const std::string &text, std::function<bool()> authorized)
    {
        const auto owned = conversation(server.name_, requested.id_);
        if(!owned || owned->kind_ != requested.kind_ || owned->target_ != requested.target_)
            throw std::out_of_range("Conversation not found");
        const auto record = *owned;
        const auto channel = record.target_;
        const auto conversationId = record.id_;
        const bool peer = record.kind_ == ConversationKind::Peer;
        std::shared_ptr<IrcClient> client;
        {
            std::lock_guard<std::mutex> lock(serversLock_);
            const auto current = servers_.find(server.name_);
            if(current != servers_.end() && current->name_ == server.name_ && current->desiredConnection_)
                client = current->ircClient_.lock();
        }
        const auto peerScope = peer && client ? client->peerAvailability() : IrcClient::PeerAvailability{};
        recoverSubmissions();
        uint64_t membershipGeneration;
        bool available;
        {
            std::lock_guard<std::mutex> lock(collectionStateLock_);
            membershipGeneration = peer ? 0 : membershipGenerations_[{server.name_, channel}];
            available = peer ? peerSendAvailable(record, peerScope) : sendAvailability_[{server.name_, channel}];
        }
        auto result = archive_.reserveSubmission(server.name_, conversationId, id, text);
        if(!result.created_) return result;
        auto finish = [self = shared_from_this(), serverName = server.name_, channel, conversationId, id, peer](IrcClient::WriteOutcome outcome,
            const std::string &nickname, const std::string &error)
        {
            NotifyStoredConversation notify{self->archive_, serverName, conversationId};
            try
            {
                std::lock_guard<std::mutex> lock(self->collectionStateLock_);
                if(!peer) self->flushCollection(serverName, channel);
                auto state = outcome == IrcClient::WriteOutcome::Written ? Submission::AwaitingFeedback :
                    outcome == IrcClient::WriteOutcome::Sent ? Submission::Sent :
                    outcome == IrcClient::WriteOutcome::Failed ? Submission::Failed : Submission::Unknown;
                if(self->unpersistedUnknownSubmissions_.contains({serverName, conversationId, id}) &&
                    (state == Submission::Sent || state == Submission::AwaitingFeedback)) state = Submission::Unknown;
                auto archiveId = self->archive_.finishSubmission(serverName, conversationId, id,
                    state, nickname, state == Submission::Unknown ? "Send outcome unknown" : error);
                self->unpersistedUnknownSubmissions_.erase({serverName, conversationId, id});
                if(!peer && archiveId) self->trackCollectionReceipt(serverName, channel, *archiveId, std::chrono::system_clock::now());
                self->recordSendChange(serverName, conversationId, id);
            }
            catch(const std::exception &)
            {
                Log::instance().error("Submission result write failed for user '{}'", self->userId_);
                std::lock_guard<std::mutex> lock(self->collectionStateLock_);
                self->unpersistedUnknownSubmissions_[{serverName, conversationId, id}] = nickname;
                self->recordSendChange(serverName, conversationId, id);
                try
                {
                    self->archive_.finishSubmission(serverName, conversationId, id, Submission::Unknown, nickname, "Send outcome unknown");
                    self->unpersistedUnknownSubmissions_.erase({serverName, conversationId, id});
                }
                catch(const std::exception &) {}
            }
        };
        const auto weakClient = std::weak_ptr<IrcClient>(client);
        auto started = [self = shared_from_this(), serverName = server.name_, channel, conversationId, id, membershipGeneration,
            peer, peerScope, weakClient, authorized = std::move(authorized)](const std::string &attempt,
            int64_t order, const std::string &nickname)
        {
            try
            {
                const auto client = weakClient.lock();
                const auto current = client ? self->serverInfo(client.get()) : std::nullopt;
                if((authorized && !authorized()) || !current || current->name_ != serverName || !current->desiredConnection_ ||
                    (peer && (!client->currentPeerScope(peerScope, channel) || attempt != peerScope.attempt_))) return false;
                std::lock_guard<std::mutex> lock(self->collectionStateLock_);
                if(!peer && (!self->sendAvailability_[{serverName, channel}] ||
                    self->membershipGenerations_[{serverName, channel}] != membershipGeneration)) return false;
                self->archive_.prepareSubmissionEcho(serverName, conversationId, id, attempt, order, nickname);
                return true;
            }
            catch(const std::exception &)
            {
                Log::instance().error("Outgoing echo preparation failed for user '{}'", self->userId_);
                return false;
            }
        };
        if(!available)
            finish(IrcClient::WriteOutcome::Failed, {}, peer ? "The private destination is unavailable or its server mapping changed." :
                "Not joined to the channel. Submit again after joining.");
        else if(client)
        {
            if(peer) client->submitPeerMessage(channel, text, peerScope, std::move(started), std::move(finish), id, conversationId);
            else client->submitChannelMessage(channel, text, std::move(started), std::move(finish), id, conversationId);
        }
        else finish(IrcClient::WriteOutcome::Failed, {}, "IRC connection is unavailable.");
        return result;
    }

    void User::recoverSubmissions()
    {
        std::lock_guard<std::mutex> lock(submissionRecoveryLock_);
        if(submissionsRecovered_) return;
        archive_.recoverSubmissions();
        submissionsRecovered_ = true;
    }

    std::optional<Submission> User::submission(const std::string &serverName, int64_t conversationId, const std::string &id)
    {
        recoverSubmissions();
        std::lock_guard<std::mutex> lock(collectionStateLock_);
        if(auto pending = unpersistedUnknownSubmissions_.find({serverName, conversationId, id}); pending != unpersistedUnknownSubmissions_.end())
        {
            try
            {
                archive_.finishSubmission(serverName, conversationId, id, Submission::Unknown, pending->second, "Send outcome unknown");
                unpersistedUnknownSubmissions_.erase(pending);
            }
            catch(const std::exception &)
            {
                auto result = archive_.submission(serverName, conversationId, id);
                if(result) { result->state_ = Submission::Unknown; result->error_ = "Send outcome unknown"; }
                return result;
            }
        }
        return archive_.submission(serverName, conversationId, id);
    }


    CollectionInfo User::collectionInfo(const std::string &serverName, int64_t conversationId,
        std::optional<int64_t> afterGapId, bool recent)
    {
        auto record = archive_.conversation(serverName, conversationId, ConversationKind::Channel);
        if(!record) throw std::out_of_range("Channel conversation not found");
        std::lock_guard<std::mutex> lock(collectionStateLock_);
        flushCollection(serverName, record->target_);
        auto info = archive_.collectionInfo(serverName, conversationId, afterGapId, recent);
        if(pendingCollection_.contains({serverName, record->target_})) info.state_ = CollectionInfo::Unknown;
        return info;
    }

    std::vector<Submission> User::recentSubmissions(const std::string &serverName, int64_t conversationId)
    {
        std::lock_guard<std::mutex> lock(collectionStateLock_);
        flushUnknownSubmissions();
        auto attempts = archive_.recentSubmissions(serverName, conversationId);
        for(auto &attempt : attempts)
            if(unpersistedUnknownSubmissions_.contains({serverName, conversationId, attempt.id_}))
            {
                attempt.state_ = Submission::Unknown;
                attempt.error_ = "Send outcome unknown";
            }
        return attempts;
    }

    void User::flushUnknownSubmissions()
    {
        for(auto it = unpersistedUnknownSubmissions_.begin(); it != unpersistedUnknownSubmissions_.end();)
        {
            const auto &[serverName, conversationId, id] = it->first;
            try
            {
                archive_.finishSubmission(serverName, conversationId, id, Submission::Unknown, it->second, "Send outcome unknown");
                it = unpersistedUnknownSubmissions_.erase(it);
            }
            catch(const std::exception &) { ++it; }
        }
    }

    SubmissionChanges User::submissionChanges(const std::string &serverName, int64_t conversationId, int64_t after, size_t count)
    {
        std::lock_guard<std::mutex> lock(collectionStateLock_);
        flushUnknownSubmissions();
        auto changes = archive_.submissionChanges(serverName, conversationId, after, count);
        // Readable reservations must expose the transport's unknown result even while writes are failing.
        for(const auto &[key, nickname] : unpersistedUnknownSubmissions_)
        {
            const auto &[pendingServer, pendingConversation, id] = key;
            if(pendingServer != serverName || pendingConversation != conversationId) continue;
            auto found = std::ranges::find(changes.submissions_, id, &Submission::id_);
            if(found != changes.submissions_.end())
            { found->state_ = Submission::Unknown; found->error_ = "Send outcome unknown"; }
            else if(changes.submissions_.size() < count)
            {
                auto value = archive_.submission(serverName, conversationId, id);
                if(value)
                {
                    value->state_ = Submission::Unknown; value->error_ = "Send outcome unknown";
                    changes.submissions_.push_back(*value);
                }
            }
        }
        return changes;
    }


    bool User::sendAvailable(const std::string &serverName, int64_t conversationId)
    {
        return conversationState(serverName, conversationId).sendAvailable_;
    }


    std::string User::sendFeedback(const std::string &serverName, int64_t conversationId)
    {
        return conversationState(serverName, conversationId).feedback_;
    }

    void User::recordSendChange(const std::string &serverName, int64_t conversationId, const std::string &id)
    {
        auto &state = sendStates_[{serverName, conversationId}];
        state.changes_.emplace_back(++state.revision_, id);
        if(state.changes_.size() > 100) state.changes_.pop_front();
    }

    std::pair<uint64_t, std::vector<std::string>> User::sendChanges(const std::string &serverName, int64_t conversationId, uint64_t after)
    {
        std::lock_guard<std::mutex> lock(collectionStateLock_);
        const auto &state = sendStates_[{serverName, conversationId}];
        std::set<std::string> unique;
        for(const auto &[revision, id] : state.changes_)
            if(revision > after) unique.insert(id);
        return {state.revision_, {unique.begin(), unique.end()}};
    }

    void User::onIrcClientCreate(IrcClient &ircClient)
    {
        ircClient.onConnectionChanged += [self = shared_from_this()] { self->archive_.publish({}, {}); };
        auto bindEvent = [this](auto fn)
        {
            return std::bind(fn, shared_from_this(), std::placeholders::_1);
        };

        ircClient.onConnect += bindEvent(&User::onIrcClientConnect);
        ircClient.onDisconnect += bindEvent(&User::onIrcClientDisconnect);
        ircClient.onServerMessage += bindEvent(&User::onIrcClientServerMessage);
        ircClient.onJoinChannel += bindEvent(&User::onIrcClientJoinChannel);
        ircClient.onPartChannel += bindEvent(&User::onIrcClientPartChannel);
        ircClient.onJoinRefusal += bindEvent(&User::onIrcClientJoinRefusal);
        ircClient.onChannelRoster += bindEvent(&User::onIrcClientChannelRoster);
        ircClient.onChannelTopic += bindEvent(&User::onIrcClientChannelTopic);
        ircClient.onChannelMessage += bindEvent(&User::onIrcClientChannelMessage);
        ircClient.onNotice += bindEvent(&User::onIrcClientNotice);
        ircClient.onPersonalMessage += bindEvent(&User::onIrcClientPersonalMessage);
    }

    void User::onIrcClientConnect(std::weak_ptr<IrcClient> ircClient)
    {
        auto ircClientLock = ircClient.lock();
        if(!ircClientLock)
        {
            return;
        }

        ircClientLock->mode("+x");

        auto info = serverInfo(ircClientLock.get());
        if(!info)
        {
            return;
        }

        NotifyConversation notify{*this, info->name_};

        for(const auto &channel: info->catalog_.channels_)
        {
            if(channel.desiredMembership_)
            {
                std::string key;
                {
                    std::lock_guard<std::mutex> lock(collectionStateLock_);
                    memberships_[{info->name_, channel.channel_}] = {MembershipInfo::Joining, {}};
                    key = membershipKeys_[{info->name_, channel.channel_}];
                }
                if(!ircClientLock->validJoinTarget(channel.channel_, key, true))
                {
                    std::lock_guard<std::mutex> lock(collectionStateLock_);
                    memberships_[{info->name_, channel.channel_}] =
                        {MembershipInfo::Refused, "The saved channel or key cannot be used with this server."};
                    continue;
                }
                ircClientLock->join(channel.channel_, key);
            }
        }
    }

    // Find client connection from WebSocketServer
    void User::onIrcClientServerMessage(const IrcClient::ServerMessageArgs &args)
    {
        if(args.attributed_ || args.command_ == "001") return;
        auto client = args.ircClient_.lock();
        auto info = client ? serverInfo(client.get()) : std::nullopt;
        if(!info) return;
        if(!args.rejectedSubmission_.empty())
        {
            const auto record = conversation(info->name_, args.rejectedChannelId_);
            if(!record) return;
            NotifyStoredConversation notify{archive_, info->name_, record->id_};
            try
            {
                std::lock_guard<std::mutex> lock(collectionStateLock_);
                if(auto value = archive_.submission(info->name_, record->id_, args.rejectedSubmission_))
                {
                    archive_.finishSubmission(info->name_, record->id_, value->id_, Submission::Failed, value->nickname_,
                        "IRC rejected the message: " + args.text_);
                    recordSendChange(info->name_, record->id_, value->id_);
                    return;
                }
            }
            catch(const std::exception &)
            {
                Log::instance().error("Late IRC rejection could not be saved for user '{}'", userId_);
            }
        }
        if(args.command_ == "301")
        {
            const auto scope = client->peerAvailability();
            const auto address = PeerAddress::from(args.target_, scope.caseMapping_);
            const auto peer = address ? archive_.peerConversation(info->name_, *address) : std::nullopt;
            if(peer && scope.ready_)
            {
                NotifyStoredConversation notify{archive_, info->name_, peer->id_};
                std::lock_guard<std::mutex> lock(collectionStateLock_);
                sendStates_[{info->name_, peer->id_}].feedback_ = "IRC away advisory: " + args.text_;
            }
            return;
        }
        const auto record = membershipRecord(*info, *client, args.target_);
        if(record)
        {
            NotifyConversation notify{*this, info->name_, record->channel_};
            std::lock_guard<std::mutex> lock(collectionStateLock_);
            channelSendState(info->name_, record->channel_).feedback_ = "IRC channel feedback (not attributed to a send): " + args.text_;
        }
    }

    void User::onIrcClientJoinChannel(const IrcClient::JoinChannelArgs &args)
    {
        if(!args.nickname_.empty()) return;
        auto client = args.ircClient_.lock();
        auto info = client ? serverInfo(client.get()) : std::nullopt;
        if(!info) return;
        const auto record = membershipRecord(*info, *client, args.channel_);
        if(!record || !record->desiredMembership_)
        {
            if(record || std::ranges::any_of(info->catalog_.channels_, [&args, &client](const auto &entry)
                { return client->sameChannel(entry.channel_, args.channel_); })) client->part(args.channel_, "Leaving");
            return;
        }
        NotifyConversation notify{*this, info->name_, record->channel_};
        const auto &channel = record->channel_;
        collectingChannels_.emplace(info->name_, channel);
        updateCollection(*info, channel, true);
        std::lock_guard<std::mutex> lock(collectionStateLock_);
        memberships_[{info->name_, channel}] = {MembershipInfo::Joined, {}};
        markTopicStale(info->name_, channel);
        auto &topic = topics_[{info->name_, channel}];
        topic.attempt_ = args.attempt_;
        topic.membership_ = args.membership_;
        topic.rosterMembership_ = ++nextRosterMembership_;
        std::array<uint8_t, 16> joinBytes;
        if(fillSecureRandomBytes(joinBytes))
            for(auto byte : joinBytes) topic.joinToken_ += std::format("{:02x}", byte);
        else Log::instance().error("Cannot create a channel control join token.");
        channelSendState(info->name_, channel).feedback_.clear();
    }

    void User::onIrcClientPartChannel(const IrcClient::PartChannelArgs &args)
    {
        if(!args.nickname_.empty()) return;
        auto client = args.ircClient_.lock();
        auto info = client ? serverInfo(client.get()) : std::nullopt;
        if(!info) return;
        const auto record = membershipRecord(*info, *client, args.channel_);
        if(!record) return;
        NotifyConversation notify{*this, info->name_, record->channel_};
        const auto &channel = record->channel_;
        collectingChannels_.erase({info->name_, channel});
        updateCollection(*info, channel, false);
        std::lock_guard<std::mutex> lock(collectionStateLock_);
        markTopicStale(info->name_, channel);
        ++ membershipGenerations_[{info->name_, channel}];
        memberships_[{info->name_, channel}] =
            {record->desiredMembership_ ? MembershipInfo::Joining : MembershipInfo::Archived, {}};
    }

    void User::onIrcClientJoinRefusal(const IrcClient::JoinRefusalArgs &args)
    {
        auto client = args.ircClient_.lock();
        const auto info = client ? serverInfo(client.get()) : std::nullopt;
        if(!info) return;
        const auto record = membershipRecord(*info, *client, args.channel_);
        if(!record) return;
        NotifyConversation notify{*this, info->name_, record->channel_};
        std::lock_guard<std::mutex> lock(collectionStateLock_);
        markTopicStale(info->name_, record->channel_);
        memberships_[{info->name_, record->channel_}] = record->desiredMembership_ ?
            MembershipInfo{args.transient_ ? MembershipInfo::Joining : MembershipInfo::Refused, args.reason_} :
            MembershipInfo{MembershipInfo::Archived, {}};
    }

    void User::onIrcClientChannelTopic(const IrcClient::ChannelTopicArgs &args)
    {
        auto client = args.ircClient_.lock();
        const auto info = client ? serverInfo(client.get()) : std::nullopt;
        if(!info) return;
        const auto record = membershipRecord(*info, *client, args.channel_);
        if(!record || !record->desiredMembership_) return;
        NotifyConversation notify{*this, info->name_, record->channel_};
        std::lock_guard<std::mutex> lock(collectionStateLock_);
        const auto key = std::make_pair(info->name_, record->channel_);
        auto &topic = topics_[key];
        if(memberships_[key].state_ != MembershipInfo::Joined || topic.attempt_ != args.attempt_ ||
            !topic.membership_ || topic.membership_ != args.membership_) return;
        if(!topic.current_ || topic.text_ != args.topic_)
        {
            topic.text_ = args.topic_;
            topic.current_ = true;
            ++topic.revision_;
        }
    }

    void User::onIrcClientDisconnect(std::weak_ptr<IrcClient> ircClient)
    {
        auto client = ircClient.lock();
        auto info = client ? serverInfo(client.get()) : std::nullopt;
        if(!info) return;
        NotifyConversation notify{*this, info->name_};
        try { archive_.discardSubmissionEchoes(info->name_); }
        catch(const std::exception &failure)
        {
            Log::instance().error("Outgoing echo cleanup failed for user '{}': {}", userId_, failure.what());
        }
        for(const auto &record : info->catalog_.channels_)
        {
            const auto &channel = record.channel_;
            collectingChannels_.erase({info->name_, channel});
            updateCollection(*info, channel, false);
            std::lock_guard<std::mutex> lock(collectionStateLock_);
        markTopicStale(info->name_, channel);
            ++ membershipGenerations_[{info->name_, channel}];
            memberships_[{info->name_, channel}] = record.desiredMembership_ ?
                (info->desiredConnection_ ? MembershipInfo{MembershipInfo::Joining, "Waiting for the IRC connection."} :
                    MembershipInfo{MembershipInfo::Stopped, {}}) :
                MembershipInfo{MembershipInfo::Archived, {}};
        }
    }

    void User::updateCollection(const Server &server, const std::string &channel, std::optional<bool> active)
    {
        std::lock_guard<std::mutex> lock(collectionStateLock_);
        sendAvailability_[{server.name_, channel}] = active.value_or(false);
        const auto now = std::chrono::system_clock::now();
        auto &pending = pendingCollection_[{server.name_, channel}];
        if(pending.empty() || pending.back().active_ != active)
            pending.push_back({active, now, std::nullopt, now});
        flushCollection(server.name_, channel);
    }

    void User::flushCollection(const std::string &serverName, const std::string &channel)
    {
        auto it = pendingCollection_.find({serverName, channel});
        if(it == pendingCollection_.end()) return;
        try
        {
            auto &pending = it->second;
            while(!pending.empty())
            {
                archive_.updateCollection(serverName, channelConversationIds_.at({serverName, channel}), pending.front());
                pending.pop_front();
            }
            pendingCollection_.erase(it);
        }
        catch(const std::exception &error)
        {
            Log::instance().error("Collection state write failed for user '{}' server '{}' channel '{}': {}",
                userId_, serverName, channel, error.what());
        }
    }

    void User::onIrcClientChannelMessage(const IrcClient::ChannelMessageArgs &args)
    {
        auto ircClient = args.ircClient_.lock();
        if(!ircClient)
        {
            return;
        }

        auto info = serverInfo(ircClient.get());
        if(!info)
        {
            return;
        }

        const auto record = membershipRecord(*info, *ircClient, args.channel_);
        if(!record) return;
        const auto channel = &record->channel_;
        const bool collecting = collectingChannels_.contains({info->name_, *channel});
        if(!collecting && !args.ownIdentity_) return;

        LogLine logLine =
        {
            std::chrono::system_clock::now(),
            args.nickname_,
            LogLine::PRIVMSG,
            args.message_,
        };
        logLine.incoming_ = !args.ownIdentity_;
        logLine.mention_ = !args.ownIdentity_ && args.mention_;

        try
        {
            std::lock_guard<std::mutex> lock(collectionStateLock_);
            flushCollection(info->name_, *channel);
            if(args.ownIdentity_)
            {
                SubmissionEchoLabel label{args.labeled_, args.attempt_, args.echoChannelId_, args.echoSubmission_};
                auto echo = archive_.reconcileEcho(info->name_, record->id_, args.attempt_, args.message_, label);
                if(echo.matched_)
                {
                    if(echo.replayed_) return;
                    if(echo.insertedId_) trackCollectionReceipt(info->name_, *channel, *echo.insertedId_, logLine.time_);
                    ircClient->confirmSubmissionEcho(args.attempt_, *channel, echo.submissionId_);
                    recordSendChange(info->name_, record->id_, echo.submissionId_);
                    return;
                }
            }
            if(!collecting) return;
            auto id = archive_.insert(info->name_, record->id_, logLine);
            if(id) trackCollectionReceipt(info->name_, *channel, *id, logLine.time_);
            if(!id)
            {
                Log::instance().error("Archive write failed for user '{}' server '{}' channel '{}': no row inserted",
                    userId_, info->name_, *channel);
            }
        }
        catch(const std::exception &e)
        {
            Log::instance().error("Archive write failed for user '{}' server '{}' channel '{}': {}",
                userId_, info->name_, *channel, e.what());
        }
    }

    bool User::noticeContainsSavedKey(const std::string &serverName, std::string_view senderOrTarget, std::string_view text)
    {
        std::lock_guard<std::mutex> lock(collectionStateLock_);
        return std::ranges::any_of(membershipKeys_, [&](const auto &entry)
        {
            const auto &[identity, key] = entry;
            return identity.first == serverName && !key.empty() &&
                (senderOrTarget.find(key) != senderOrTarget.npos || text.find(key) != text.npos);
        });
    }

    void User::onIrcClientNotice(const IrcClient::NoticeArgs &args)
    {
        const auto client = args.ircClient_.lock();
        if(!client) return;
        const auto server = serverInfo(client.get());
        if(!server || noticeContainsSavedKey(server->name_, args.sender_, args.text_)) return;
        LogLine line{std::chrono::system_clock::now(), args.sender_, LogLine::NOTICE, args.text_};
        try
        {
            if(args.channel_)
            {
                const auto record = membershipRecord(*server, *client, *args.channel_);
                if(!record || !collectingChannels_.contains({server->name_, record->channel_})) return;
                if(!archive_.insert(server->name_, record->id_, line))
                    Log::instance().error("Notice archive receipt failed for user {}", userId_);
            }
            else if(const auto address = PeerAddress::from(args.sender_, args.caseMapping_))
                archive_.insertPeerMessage(server->name_, *address, line);
        }
        catch(const std::exception &)
        {
            Log::instance().error("Notice archive receipt failed for user {}", userId_);
        }
    }

    void User::trackCollectionReceipt(const std::string &serverName, const std::string &channel, int64_t id,
        std::chrono::system_clock::time_point time)
    {
        auto it = pendingCollection_.find({serverName, channel});
        if(it == pendingCollection_.end()) return;
        // A delayed gap must still point to history before this receipt.
        for(auto &transition : it->second)
            if(!transition.firstLaterMessageId_) transition.firstLaterMessageId_ = id;
        it->second.back().lastActivity_ = time;
    }

    void User::onIrcClientPersonalMessage(const IrcClient::PersonalMessageArgs &args)
    {
        const auto client = args.ircClient_.lock();
        if(!client || !client->currentPeerReceipt(args)) return;
        const auto server = serverInfo(client.get());
        const auto address = PeerAddress::from(args.peer_, args.caseMapping_);
        if(!server || !address) return;
        LogLine line{std::chrono::system_clock::now(), args.nickname_, LogLine::PRIVMSG, args.message_};
        line.incoming_ = !args.ownIdentity_;
        try
        {
            // The callback runs synchronously on its owning worker. No channel membership is involved.
            if(args.ownIdentity_)
            {
                std::optional<ConversationRecord> record;
                if(args.labeled_ && args.echoConversationId_ > 0)
                {
                    const auto candidate = archive_.conversation(server->name_, args.echoConversationId_, ConversationKind::Peer);
                    if(candidate && candidate->caseMapping_ && candidate->foldedNickname_ ==
                        ircNicknameKey(args.peer_, *candidate->caseMapping_)) record = candidate;
                }
                if(!record) record = archive_.peerConversation(server->name_, *address);
                if(record)
                {
                    SubmissionEchoLabel label{args.labeled_, args.attempt_, args.echoConversationId_, args.echoSubmission_};
                    const auto echo = archive_.reconcileEcho(server->name_, record->id_, args.attempt_, args.message_, label);
                    if(echo.matched_)
                    {
                        if(echo.replayed_) return;
                        client->confirmSubmissionEcho(args.attempt_, record->target_, echo.submissionId_);
                        {
                            std::lock_guard<std::mutex> lock(collectionStateLock_);
                            recordSendChange(server->name_, record->id_, echo.submissionId_);
                        }
                        archive_.publish(server->name_, record->id_);
                        return;
                    }
                }
            }
            archive_.insertPeerMessage(server->name_, *address, line);
        }
        catch(const std::exception &)
        {
            // SQLite exceptions can include body/bind values; keep private receipt diagnostics content-free.
            Log::instance().error("Private archive receipt failed for user '{}'", userId_);
        }
    }

    UserContext::UserContext()
    {
    }

    bool UserContext::authorize(std::string userId, const std::string &password)
    {
        userId_.clear();
        sessionKey_.clear();
        csrfToken_.clear();
        unreadScope_.clear();
        if(!Users::instance().user(userId) || !Users::instance().checkPassword(userId, password))
        {
            return false;
        }

        auto session = UserSessions::instance().alloc(userId);
        userId_ = std::move(userId);
        sessionKey_ = session.sessionKey_;
        csrfToken_ = session.csrfToken_;
        unreadScope_ = session.unreadScope_;
        return true;
    }

    bool UserContext::authorize(std::string sessionKey)
    {
        userId_.clear();
        sessionKey_.clear();
        csrfToken_.clear();
        unreadScope_.clear();
        auto session = UserSessions::instance().get(sessionKey);
        if(!session)
        {
            return false;
        }

        userId_ = session->userId_;
        sessionKey_ = std::move(sessionKey);
        csrfToken_ = session->csrfToken_;
        unreadScope_ = session->unreadScope_;
        return true;
    }

    bool UserContext::authorized() const
    {
        return !userId_.empty() && !sessionKey_.empty();
    }

    const std::string &UserContext::userId() const
    {
        return userId_;
    }

    const std::string &UserContext::sessionKey() const
    {
        return sessionKey_;
    }

    const std::string &UserContext::csrfToken() const
    {
        return csrfToken_;
    }

    const std::string &UserContext::unreadScope() const
    {
        return unreadScope_;
    }

    void Users::load(IrcClientPool &ircClientPool, const UserEntry &entry)
    {
        auto user = std::make_shared<User>(entry, ircClientPool);
        user->connectToServers();
        userMap_.emplace(entry.userId_, std::move(user));
    }

    std::shared_ptr<User> Users::user(const std::string &userId) const
    {
        auto it = userMap_.find(userId);
        if(it == userMap_.end())
        {
            return nullptr;
        }
        return it->second;
    }

    bool Users::checkPassword(const std::string &userId, const std::string &password) const
    {
        std::string passwordHash = UserDB::instance().fetchPasswordHash(userId);
        return Scrypt::check(password, passwordHash);
    }
}
