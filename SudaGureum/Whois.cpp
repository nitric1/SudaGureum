#include "Common.h"
#include "Whois.h"

namespace SudaGureum
{
    namespace
    {
        bool utf8(const std::string &value)
        {
            try { boost::locale::conv::utf_to_utf<wchar_t>(value, boost::locale::conv::stop); return true; }
            catch(const std::exception &) { return false; }
        }
        bool refusal(const IrcMessage &message)
        {
            return (message.command_.size() == 3 && message.command_[0] >= '4' && message.command_[0] <= '5') ||
                message.command_ == "716" || message.command_ == "FAIL";
        }
        size_t replyBytes(const IrcMessage &message)
        {
            size_t size = message.prefix_.size() + message.command_.size() + 4;
            for(const auto &param : message.params_) size += param.size() + 1;
            for(const auto &[key, value] : message.tags_) size += key.size() + value.size() + 2;
            return size;
        }
    }

    std::string Whois::Result::json() const
    {
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
        json.StartObject();
        if(!error_.empty()) { json.Key("error"); json.String(error_); }
        else
        {
            json.Key("nickname"); json.String(nickname_);
            json.Key("username"); json.String(username_);
            json.Key("hostname"); json.String(hostname_);
            json.Key("realname"); json.String(realname_);
            if(server_) { json.Key("server"); json.String(*server_); }
            if(account_) { json.Key("account"); json.String(*account_); }
            if(away_) { json.Key("away"); json.String(*away_); }
        }
        json.EndObject();
        return {buffer.GetString(), buffer.GetSize()};
    }

    bool Whois::validNickname(const std::string &nickname, size_t labelBytes)
    {
        // No server selector, list, mask, channel, userhost or protocol delimiters.
        const size_t overhead = 8 + (labelBytes ? 8 + labelBytes : 0);
        if(labelBytes > 64 || overhead > 512 || nickname.empty() || nickname.size() > 512 - overhead || !utf8(nickname))
            return false;
        for(size_t i = 0; i < nickname.size(); ++i)
        {
            const auto c = static_cast<unsigned char>(nickname[i]);
            const bool letter = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
            const bool special = c == '[' || c == ']' || c == '\\' || c == 96 ||
                c == '_' || c == '^' || c == '{' || c == '|' || c == '}';
            if(!letter && !special && c < 128 && !(i && ((c >= '0' && c <= '9') || c == '-'))) return false;
            if(c == 0xc2 && i + 1 < nickname.size() &&
                static_cast<unsigned char>(nickname[i + 1]) >= 0x80 && static_cast<unsigned char>(nickname[i + 1]) <= 0x9f)
                return false;
        }
        return true;
    }

    const char *Whois::deliveryError(bool scopeCurrent, Clock::time_point accepted, Clock::time_point now)
    {
        if(!scopeCurrent) return "whois_stale";
        if(now >= accepted + std::chrono::seconds(8)) return "whois_timeout";
        return nullptr;
    }

    bool Whois::detailNumeric(std::string_view command)
    {
        // Redact dedicated details even when unsolicited, late or malformed.
        constexpr std::string_view commands[] = {"275", "276", "301", "307", "309", "310", "311",
            "312", "313", "317", "318", "319", "320", "330", "335", "338", "378", "379", "671"};
        return std::ranges::find(commands, command) != std::end(commands);
    }

    const char *Whois::begin(std::string nickname, std::string label, Clock::time_point accepted,
        Clock::time_point now, const SameNick &same, const std::string &mapping)
    {
        if(pending_) return "whois_busy";
        if(lastAccepted_ && accepted - *lastAccepted_ < std::chrono::seconds(1)) return "whois_rate_limited";
        if(now - accepted >= std::chrono::seconds(8)) return "whois_timeout";
        if(!label.empty() && (!privateLabel(label) || label.size() > 64 ||
            !std::ranges::all_of(label, [](unsigned char c) { return (c >= 'a' && c <= 'z') ||
                (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-'; }))) return "whois_refused";
        if(!validNickname(nickname, label.size())) return "whois_refused";
        if(label.empty())
        {
            if(unknownStartup_ || feedbackOverlap(nickname, same) ||
                std::ranges::any_of(startup_, [&](const auto &target) { return target.matches(nickname, same); }))
                return "whois_startup_overlap";
            if(drains_.size() >= MaxDrains) return "whois_refused";
            if(std::ranges::any_of(drains_, [&](const auto &entry) { return entry.matches(nickname, same); }))
                return "whois_draining";
        }
        Pending pending;
        pending.attribution_.nickname_ = nickname; pending.attribution_.observe(mapping);
        pending.result_.nickname_ = std::move(nickname);
        pending.label_ = std::move(label);
        pending.deadline_ = accepted + std::chrono::seconds(8);
        pending_ = std::move(pending);
        lastAccepted_ = accepted;
        return nullptr;
    }

    bool Whois::dispatch(Clock::time_point now)
    {
        if(!pending_ || now >= pending_->deadline_) return false;
        pending_->dispatched_ = true;
        return true;
    }

    Whois::Result Whois::finish(const char *error, bool terminated)
    {
        auto pending = std::move(*pending_);
        pending_.reset();
        if(!terminated && pending.dispatched_ && pending.label_.empty())
            drains_.push_back(std::move(pending.attribution_)); // begin reserved marker capacity.
        if(error) return Result{error};
        return std::move(pending.result_);
    }

    std::optional<Whois::Result> Whois::expire(Clock::time_point now)
    {
        if(!pending_ || now < pending_->deadline_) return std::nullopt;
        return finish("whois_timeout");
    }

    void Whois::cancel() { if(pending_) finish("whois_cancelled"); }

    const std::string &Whois::label() const
    {
        static const std::string empty;
        return pending_ ? pending_->label_ : empty;
    }

    const std::string &Whois::nickname() const
    {
        static const std::string empty;
        return pending_ ? pending_->result_.nickname_ : empty;
    }

    bool Whois::feedbackOverlap(std::string_view nickname, const SameNick &same) const
    {
        return unknownFeedback_ || std::ranges::any_of(startupFeedback_,
            [&](const auto &target) { return target.matches(nickname, same); });
    }

    void Whois::Scope::observe(const std::string &mapping)
    {
        const size_t index = mapping == "ascii" ? 0 :
            (mapping == "rfc1459-strict" || mapping == "strict-rfc1459") ? 1 : mapping == "rfc1459" ? 2 : 3;
        aliases_[index] = [mapping](auto a, auto b) { return ircNicknameKey(a, mapping) == ircNicknameKey(b, mapping); };
    }

    bool Whois::Scope::matches(std::string_view nickname, const SameNick &current) const
    {
        return current(nickname_, nickname) || std::ranges::any_of(aliases_,
            [&](const auto &same) { return same && same(nickname_, nickname); });
    }

    void Whois::mappingChanged(const std::string &mapping)
    {
        for(auto *scopes : {&drains_, &startup_, &startupFeedback_})
            for(auto &scope : *scopes) scope.observe(mapping);
        if(pending_) pending_->attribution_.observe(mapping);
    }

    void Whois::startup(const IrcMessage &message, const std::string &mapping)
    {
        const bool whois = boost::iequals(message.command_, "WHOIS");
        const bool feedback = boost::iequals(message.command_, "PRIVMSG") ||
            boost::iequals(message.command_, "NOTICE") || boost::iequals(message.command_, "INVITE") ||
            boost::iequals(message.command_, "WHOWAS") || boost::iequals(message.command_, "MODE");
        if(!whois && !feedback) return;
        if(feedback)
        {
            if(message.params_.empty()) { unknownFeedback_ = true; return; }
            std::vector<std::string> targets;
            boost::split(targets, message.params_.front(), boost::is_any_of(","));
            for(auto &target : targets)
            {
                // An explicit channel target cannot alias a validated WHOIS nickname.
                if(!target.empty() && std::string_view("#&+!").find(target.front()) != std::string_view::npos) continue;
                if(!validNickname(target) || startupFeedback_.size() >= MaxDrains)
                    unknownFeedback_ = true;
                else
                {
                    Scope scope; scope.nickname_ = std::move(target); scope.observe(mapping);
                    startupFeedback_.push_back(std::move(scope));
                }
            }
            // A PRIVMSG has no unambiguous end-of-feedback numeric. Retain this
            // same-target exclusion until connection close, even after its write.
            return;
        }
        if(message.params_.empty() || message.params_.size() > 2) { unknownStartup_ = true; return; }
        std::vector<std::string> names;
        boost::split(names, message.params_.back(), boost::is_any_of(","));
        for(auto &nick : names)
        {
            if(!validNickname(nick) || startup_.size() >= MaxDrains) unknownStartup_ = true;
            else
            {
                Scope scope; scope.nickname_ = std::move(nick); scope.observe(mapping);
                startup_.push_back(std::move(scope));
            }
        }
    }

    bool Whois::ownsDetail(std::string_view nickname, const std::string &label, const SameNick &same) const
    {
        if(privateLabel(label)) return true;
        if(!label.empty()) return false;
        const auto matches = [&](const auto &scope) { return scope.matches(nickname, same); };
        return (pending_ && pending_->attribution_.matches(nickname, same)) || feedbackOverlap(nickname, same) ||
            std::ranges::any_of(drains_, matches) || std::ranges::any_of(startup_, matches);
    }

    bool Whois::mayOwn401(std::string_view nickname, const SameNick &same, bool includeStartupFeedback) const
    {
        return unknownStartup_ || (includeStartupFeedback && feedbackOverlap(nickname, same)) || (pending_ && pending_->label_.empty() && pending_->attribution_.matches(nickname, same)) ||
            std::ranges::any_of(drains_, [&](const auto &scope) { return scope.matches(nickname, same); }) ||
            std::ranges::any_of(startup_, [&](const auto &scope) { return scope.matches(nickname, same); });
    }

    Whois::Reply Whois::receive(const IrcMessage &message, const std::string &label,
        const std::string &recipient, Clock::time_point now, const SameNick &same, bool shared401)
    {
        const auto &args = message.params_;
        const bool details = detailNumeric(message.command_);
        const bool ours = !args.empty() && same(args[0], recipient);
        const bool named = args.size() >= 2;
        const bool end = message.command_ == "318";
        Reply reply{details || privateLabel(label), expire(now)};
        if(shared401 && label.empty() && ours && named && message.command_ == "401" && mayOwn401(args[1], same))
        { reply.redact_ = true; return reply; }
        // A plain 401 may be delayed startup PRIVMSG feedback. Its nickname alone
        // cannot establish WHOIS attribution, including for a startup/drain marker.
        if(label.empty() && ours && named && message.command_ == "401" && feedbackOverlap(args[1], same))
        {
            // Preserve generic routing when chat and WHOIS attribution overlap,
            // but never log a possibly private WHOIS error body.
            reply.redact_ = std::ranges::any_of(drains_, [&](const auto &scope) { return scope.matches(args[1], same); }) ||
                std::ranges::any_of(startup_, [&](const auto &scope) { return scope.matches(args[1], same); });
            return reply;
        }
        if(label.empty() && ours && named)
        {
            for(auto *markers : {&drains_, &startup_})
            {
                const auto old = std::ranges::find_if(*markers, [&](const auto &nick) { return nick.matches(args[1], same); });
                if(old == markers->end()) continue;
                if(end) markers->erase(old);
                if(details || message.command_ == "401") { reply.private_ = true; return reply; }
            }
        }
        if(!pending_ || !pending_->dispatched_) return reply;
        auto &pending = *pending_;
        if(pending.label_.empty() ? !label.empty() : label != pending.label_) return reply;
        const bool commandFailure = message.command_ == "FAIL" && args.size() >= 3 && args[0] == "WHOIS";
        if(commandFailure && !label.empty())
        {
            reply.private_ = true; reply.result_ = finish("whois_refused"); return reply;
        }
        if(!ours) return reply;
        const bool target = named && same(args[1], pending.result_.nickname_);
        const bool missingParameter = message.command_ == "461" && named && args[1] == "WHOIS";
        // Unlabelled command-level failures have no nick attribution and stay generic.
        if(!target && !(missingParameter && !label.empty())) return reply;
        if(!details && !refusal(message) && label.empty()) return reply;
        // Plain 401 attribution also requires the absence of same-target startup feedback.
        if(!details && message.command_ != "401" && label.empty()) return reply;
        reply.private_ = true;
        if(++pending.lines_ > MaxLines || (pending.bytes_ += replyBytes(message)) > MaxBytes)
        {
            reply.result_ = finish("whois_overflow", end); return reply;
        }
        for(const auto &arg : args)
        {
            if(!utf8(arg)) { reply.result_ = finish("whois_refused", end); return reply; }
        }
        if(message.command_ == "401") reply.result_ = finish("whois_not_found");
        else if(refusal(message)) reply.result_ = finish("whois_refused");
        else if(message.command_ == "311" && args.size() == 6 && !args[2].empty() && !args[3].empty() && args[4] == "*")
        {
            pending.identity_ = true;
            pending.result_.nickname_ = args[1]; pending.result_.username_ = args[2];
            pending.result_.hostname_ = args[3]; pending.result_.realname_ = args[5];
        }
        else if(message.command_ == "312" && args.size() == 4 && !args[2].empty()) pending.result_.server_ = args[2];
        else if(message.command_ == "330" && args.size() == 4 && !args[2].empty()) pending.result_.account_ = args[2];
        else if(message.command_ == "301" && args.size() == 3) pending.result_.away_ = args[2];
        else if(end)
        {
            if(!pending.identity_) reply.result_ = finish("whois_refused", true);
            else if(pending.result_.json().size() > MaxBytes) reply.result_ = finish("whois_overflow", true);
            else reply.result_ = finish(nullptr, true);
        }
        return reply;
    }
}
