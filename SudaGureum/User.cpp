#include "Common.h"

#include "User.h"

#include "DB.h"
#include "IrcClient.h"
#include "Log.h"
#include "SCrypt.h"
#include "Session.h"

namespace SudaGureum
{
    User::User(std::string userId, IrcClientPool &ircClientPool, const UserServerInfoSet &servers)
        : userId_(std::move(userId))
        , ircClientPool_(ircClientPool)
        , archive_(userId_)
    {
        for(auto &info: servers)
        {
            auto inserted = servers_.emplace();
            if(inserted.second == false)
            {
                // TODO: error
            }

            auto modifier = [this, &info](Server &server)
            {
                *static_cast<UserServerInfo *>(&server) = info;
                server.catalog_ = archive_.initializeChannels(info.name_, info.channels_.front());
                server.channels_.clear();
                for(const auto &channel : server.catalog_.channels_) server.channels_.push_back(channel.channel_);
            };
            bool res = servers_.modify(inserted.first, modifier);
            assert(res);
        }
    }

    User::User(const UserEntry &userEntry, IrcClientPool &ircClientPool)
        : User(userEntry.userId_, ircClientPool, userEntry.servers_)
    {
    }

    const User::ServerSet &User::servers() const
    {
        return servers_;
    }

    void User::connectToServers()
    {
        try { recoverSubmissions(); }
        catch(const std::exception &error)
        {
            Log::instance().error("Submission recovery failed for user '{}': {}", userId_, error.what());
        }
        auto modifier = [this](Server &info)
        {
            for(const auto &channel : info.channels_)
                updateCollection(info, channel, std::nullopt);
            info.ircClient_ = ircClientPool_.connect(info.host_, info.port_, info.encoding_,
                info.nicknames_, info.ssl_,
                std::bind(&User::onIrcClientCreate, this, std::placeholders::_1));
        };

        for(auto it = servers_.begin(); it != servers_.end(); ++ it)
        {
            auto res = servers_.modify(it, modifier);
            assert(res);
        }
    }

    const User::Server *User::serverInfo(IrcClient *ircClient)
    {
        for(auto &info: servers_)
        {
            if(info.ircClient_.lock().get() == ircClient)
            {
                return &info;
            }
        }
        return nullptr;
    }

    const std::string &User::userId() const
    {
        return userId_;
    }

    Archive &User::archive()
    {
        return archive_;
    }

    SubmissionReservation User::submit(const std::string &id, const std::string &text)
    {
        recoverSubmissions();
        const auto &server = *servers_.begin();
        const auto &channel = server.catalog_.initialChannel_;
        auto result = archive_.reserveSubmission(server.name_, channel, id, text);
        if(!result.created_) return result;
        auto finish = [self = shared_from_this(), serverName = server.name_, channel, id](IrcClient::WriteOutcome outcome,
            const std::string &nickname, const std::string &error)
        {
            try
            {
                std::lock_guard<std::mutex> lock(self->collectionStateLock_);
                self->flushCollection(serverName, channel);
                auto state = outcome == IrcClient::WriteOutcome::Written ? Submission::AwaitingFeedback :
                    outcome == IrcClient::WriteOutcome::Sent ? Submission::Sent :
                    outcome == IrcClient::WriteOutcome::Failed ? Submission::Failed : Submission::Unknown;
                if(self->unpersistedUnknownSubmissions_.contains(id) &&
                    (state == Submission::Sent || state == Submission::AwaitingFeedback)) state = Submission::Unknown;
                auto archiveId = self->archive_.finishSubmission(serverName, channel, id,
                    state, nickname, state == Submission::Unknown ? "Send outcome unknown" : error);
                self->unpersistedUnknownSubmissions_.erase(id);
                if(archiveId) self->trackCollectionReceipt(serverName, channel, *archiveId, std::chrono::system_clock::now());
                self->sendChanges_.emplace_back(++self->sendRevision_, id);
                if(self->sendChanges_.size() > 100) self->sendChanges_.pop_front();
            }
            catch(const std::exception &failure)
            {
                Log::instance().error("Submission result write failed for user '{}': {}", self->userId_, failure.what());
                // A rolled-back final transaction leaves no outgoing row and must not cause a retry.
                std::lock_guard<std::mutex> lock(self->collectionStateLock_);
                self->unpersistedUnknownSubmissions_[id] = nickname;
                self->sendChanges_.emplace_back(++self->sendRevision_, id);
                if(self->sendChanges_.size() > 100) self->sendChanges_.pop_front();
                try
                {
                    self->archive_.finishSubmission(serverName, channel, id, Submission::Unknown, nickname, "Send outcome unknown");
                    self->unpersistedUnknownSubmissions_.erase(id);
                }
                catch(const std::exception &) {}
            }
        };
        auto started = [self = shared_from_this(), serverName = server.name_, channel, id](const std::string &attempt,
            int64_t order, const std::string &nickname)
        {
            try { self->archive_.prepareSubmissionEcho(serverName, channel, id, attempt, order, nickname); return true; }
            catch(const std::exception &failure)
            {
                Log::instance().error("Outgoing echo preparation failed for user '{}': {}", self->userId_, failure.what());
                return false;
            }
        };
        if(auto client = server.ircClient_.lock())
            client->submitChannelMessage(channel, text, std::move(started), std::move(finish), id);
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

    std::optional<Submission> User::submission(const std::string &id)
    {
        recoverSubmissions();
        const auto &server = *servers_.begin();
        std::lock_guard<std::mutex> lock(collectionStateLock_);
        if(auto pending = unpersistedUnknownSubmissions_.find(id); pending != unpersistedUnknownSubmissions_.end())
        {
            try
            {
                archive_.finishSubmission(server.name_, server.catalog_.initialChannel_, id, Submission::Unknown, pending->second, "Send outcome unknown");
                unpersistedUnknownSubmissions_.erase(pending);
            }
            catch(const std::exception &)
            {
                auto result = archive_.submission(server.name_, server.catalog_.initialChannel_, id);
                if(result) { result->state_ = Submission::Unknown; result->error_ = "Send outcome unknown"; }
                return result;
            }
        }
        return archive_.submission(server.name_, server.catalog_.initialChannel_, id);
    }

    CollectionInfo User::collectionInfo(const std::string &serverName, const std::string &channel, std::optional<int64_t> afterGapId)
    {
        // Keep the status and its write-failure indicator in one snapshot for HTTP workers.
        std::lock_guard<std::mutex> lock(collectionStateLock_);
        flushCollection(serverName, channel);
        auto info = archive_.collectionInfo(serverName, channel, afterGapId);
        if(pendingCollection_.contains({serverName, channel})) info.state_ = CollectionInfo::Unknown;
        return info;
    }

    std::vector<Submission> User::recentSubmissions()
    {
        const auto &server = *servers_.begin();
        const auto &channel = server.catalog_.initialChannel_;
        std::lock_guard<std::mutex> lock(collectionStateLock_);
        flushUnknownSubmissions();
        auto attempts = archive_.recentSubmissions(server.name_, channel);
        for(auto &attempt : attempts)
            if(unpersistedUnknownSubmissions_.contains(attempt.id_))
            {
                attempt.state_ = Submission::Unknown;
                attempt.error_ = "Send outcome unknown";
            }
        return attempts;
    }

    void User::flushUnknownSubmissions()
    {
        const auto &server = *servers_.begin();
        const auto &channel = server.catalog_.initialChannel_;
        for(auto it = unpersistedUnknownSubmissions_.begin(); it != unpersistedUnknownSubmissions_.end();)
        {
            try
            {
                archive_.finishSubmission(server.name_, channel, it->first, Submission::Unknown, it->second, "Send outcome unknown");
                it = unpersistedUnknownSubmissions_.erase(it);
            }
            catch(const std::exception &) { ++it; }
        }
    }

    SubmissionChanges User::submissionChanges(int64_t after, size_t count)
    {
        const auto &server = *servers_.begin();
        const auto &channel = server.catalog_.initialChannel_;
        std::lock_guard<std::mutex> lock(collectionStateLock_);
        flushUnknownSubmissions();
        auto changes = archive_.submissionChanges(server.name_, channel, after, count);
        // Readable reservations must expose the transport's unknown result even while writes are failing.
        for(const auto &[id, nickname] : unpersistedUnknownSubmissions_)
        {
            auto found = std::ranges::find(changes.submissions_, id, &Submission::id_);
            if(found != changes.submissions_.end())
            { found->state_ = Submission::Unknown; found->error_ = "Send outcome unknown"; }
            else if(changes.submissions_.size() < count)
            {
                auto value = archive_.submission(server.name_, channel, id);
                if(value)
                {
                    value->state_ = Submission::Unknown; value->error_ = "Send outcome unknown";
                    changes.submissions_.push_back(*value);
                }
            }
        }
        return changes;
    }

    bool User::sendAvailable()
    {
        std::lock_guard<std::mutex> lock(collectionStateLock_);
        const auto &server = *servers_.begin();
        return sendAvailability_[{server.name_, server.catalog_.initialChannel_}];
    }

    std::string User::sendFeedback()
    {
        std::lock_guard<std::mutex> lock(collectionStateLock_);
        return sendFeedback_;
    }

    std::pair<uint64_t, std::vector<std::string>> User::sendChanges(uint64_t after)
    {
        std::lock_guard<std::mutex> lock(collectionStateLock_);
        std::set<std::string> unique;
        for(const auto &[revision, id] : sendChanges_)
            if(revision > after) unique.insert(id);
        return {sendRevision_, {unique.begin(), unique.end()}};
    }

    void User::onIrcClientCreate(IrcClient &ircClient)
    {
        auto bindEvent = [this](auto fn)
        {
            return std::bind(fn, shared_from_this(), std::placeholders::_1);
        };

        ircClient.onConnect += bindEvent(&User::onIrcClientConnect);
        ircClient.onDisconnect += bindEvent(&User::onIrcClientDisconnect);
        ircClient.onServerMessage += bindEvent(&User::onIrcClientServerMessage);
        ircClient.onJoinChannel += bindEvent(&User::onIrcClientJoinChannel);
        ircClient.onPartChannel += bindEvent(&User::onIrcClientPartChannel);
        ircClient.onChannelMessage += bindEvent(&User::onIrcClientChannelMessage);
        ircClient.onChannelNotice += bindEvent(&User::onIrcClientChannelNotice);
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
        if(info == nullptr)
        {
            return;
        }

        for(const auto &channel: info->catalog_.channels_)
        {
            if(channel.desiredMembership_) ircClientLock->join(channel.channel_);
        }
    }

    // Find client connection from WebSocketServer
    void User::onIrcClientServerMessage(const IrcClient::ServerMessageArgs &args)
    {
        if(args.attributed_ || args.command_ == "001") return;
        auto client = args.ircClient_.lock();
        auto info = client ? serverInfo(client.get()) : nullptr;
        if(!info) return;
        const auto &channel = info->catalog_.initialChannel_;
        if(!args.rejectedSubmission_.empty())
        {
            try
            {
                std::lock_guard<std::mutex> lock(collectionStateLock_);
                if(auto value = archive_.submission(info->name_, channel, args.rejectedSubmission_))
                {
                    archive_.finishSubmission(info->name_, channel, value->id_, Submission::Failed, value->nickname_,
                        "IRC rejected the message: " + args.text_);
                    sendChanges_.emplace_back(++sendRevision_, value->id_);
                    if(sendChanges_.size() > 100) sendChanges_.pop_front();
                    return;
                }
            }
            catch(const std::exception &error)
            {
                Log::instance().error("Late IRC rejection could not be saved for user '{}': {}", userId_, error.what());
            }
        }
        const bool relevant = std::ranges::any_of(args.params_, [client, &channel](const auto &parameter)
            { return client->sameChannel(parameter, channel); });
        if(!relevant) return;
        std::lock_guard<std::mutex> lock(collectionStateLock_);
        sendFeedback_ = "IRC channel feedback (not attributed to a send): " + args.text_;
    }

    void User::onIrcClientJoinChannel(const IrcClient::JoinChannelArgs &args)
    {
        if(!args.nickname_.empty()) return;
        auto client = args.ircClient_.lock();
        auto info = client ? serverInfo(client.get()) : nullptr;
        if(!info) return;
        for(const auto &channel : info->channels_)
            if(client->sameChannel(channel, args.channel_))
            {
                collectingChannels_.emplace(info->name_, channel);
                updateCollection(*info, channel, true);
            }
    }

    void User::onIrcClientPartChannel(const IrcClient::PartChannelArgs &args)
    {
        if(!args.nickname_.empty()) return;
        auto client = args.ircClient_.lock();
        auto info = client ? serverInfo(client.get()) : nullptr;
        if(!info) return;
        for(const auto &channel : info->channels_)
            if(client->sameChannel(channel, args.channel_))
            {
                collectingChannels_.erase({info->name_, channel});
                updateCollection(*info, channel, false);
            }
    }

    void User::onIrcClientDisconnect(std::weak_ptr<IrcClient> ircClient)
    {
        auto client = ircClient.lock();
        auto info = client ? serverInfo(client.get()) : nullptr;
        if(!info) return;
        try { archive_.discardSubmissionEchoes(info->name_); }
        catch(const std::exception &failure)
        {
            Log::instance().error("Outgoing echo cleanup failed for user '{}': {}", userId_, failure.what());
        }
        for(const auto &channel : info->channels_)
        {
            collectingChannels_.erase({info->name_, channel});
            updateCollection(*info, channel, false);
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
                archive_.updateCollection(serverName, channel, pending.front());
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
        if(info == nullptr)
        {
            return;
        }

        auto channel = std::ranges::find_if(info->channels_, [&args, &ircClient](const auto &configured)
        {
            return ircClient->sameChannel(configured, args.channel_);
        });
        if(channel == info->channels_.end())
        {
            return;
        }
        if(!collectingChannels_.contains({info->name_, *channel})) return;

        LogLine logLine =
        {
            std::chrono::system_clock::now(),
            args.nickname_,
            LogLine::PRIVMSG,
            args.message_,
        };

        try
        {
            std::lock_guard<std::mutex> lock(collectionStateLock_);
            flushCollection(info->name_, *channel);
            if(args.ownIdentity_)
            {
                auto echo = archive_.reconcileEcho(info->name_, *channel, args.attempt_, args.message_);
                if(echo.matched_)
                {
                    if(echo.insertedId_) trackCollectionReceipt(info->name_, *channel, *echo.insertedId_, logLine.time_);
                    ircClient->confirmSubmissionEcho(args.attempt_, echo.submissionId_);
                    sendChanges_.emplace_back(++sendRevision_, echo.submissionId_);
                    if(sendChanges_.size() > 100) sendChanges_.pop_front();
                    return;
                }
            }
            auto id = archive_.insert(info->name_, *channel, logLine);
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

    void User::onIrcClientChannelNotice(const IrcClient::ChannelMessageArgs &args)
    {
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
    }

    UserContext::UserContext()
    {
    }

    bool UserContext::authorize(std::string userId, const std::string &password)
    {
        userId_.clear();
        sessionKey_.clear();
        csrfToken_.clear();
        if(!Users::instance().user(userId) || !Users::instance().checkPassword(userId, password))
        {
            return false;
        }

        auto session = UserSessions::instance().alloc(userId);
        userId_ = std::move(userId);
        sessionKey_ = session.sessionKey_;
        csrfToken_ = session.csrfToken_;
        return true;
    }

    bool UserContext::authorize(std::string sessionKey)
    {
        userId_.clear();
        sessionKey_.clear();
        csrfToken_.clear();
        auto session = UserSessions::instance().get(sessionKey);
        if(!session)
        {
            return false;
        }

        userId_ = session->userId_;
        sessionKey_ = std::move(sessionKey);
        csrfToken_ = session->csrfToken_;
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
