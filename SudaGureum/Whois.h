#pragma once

#include "IrcParser.h"

namespace SudaGureum
{
    // One instance per IRC attempt, accessed exclusively on its IRC worker.
    // The caller must guard deferred writes and delivery with scope authorization.
    class Whois
    {
    public:
        using Clock = std::chrono::steady_clock;
        using SameNick = std::function<bool(std::string_view, std::string_view)>;
        static constexpr size_t MaxLines = 32, MaxBytes = 8192, MaxDrains = 32;
        struct Result
        {
            std::string error_;
            std::string nickname_{}, username_{}, hostname_{}, realname_{};
            std::optional<std::string> server_{}, account_{}, away_{};
            std::string json() const;
        };
        struct Reply { bool private_ = false; std::optional<Result> result_; bool redact_ = false; };
        // Reserve the sole connection slot. No query waits in a queue.
        // Deadline starts at the socket's acceptance time, including dispatch delay.
        const char *begin(std::string nickname, std::string label, Clock::time_point accepted,
            Clock::time_point now, const SameNick &same, const std::string &mapping = "rfc1459");
        bool dispatch(Clock::time_point now);
        std::optional<Result> expire(Clock::time_point now);
        void cancel();
        Reply receive(const IrcMessage &message, const std::string &label,
            const std::string &recipient, Clock::time_point now, const SameNick &same, bool shared401 = false);
        // Plain feedback that can still belong to an active, startup or retired lookup.
        bool mayOwn401(std::string_view nickname, const SameNick &same, bool includeStartupFeedback = true) const;
        // Called at native write dispatch, not at startup write completion.
        void startup(const IrcMessage &message, const std::string &mapping = "rfc1459");
        // Remember every supported fold that could have spelled an old reply.
        // The fixed four slots bound history independently of mapping changes.
        void mappingChanged(const std::string &mapping);
        bool ownsDetail(std::string_view nickname, const std::string &label, const SameNick &same) const;
        bool pending() const { return pending_.has_value(); }
        size_t drains() const { return drains_.size(); }
        const std::string &label() const;
        const std::string &nickname() const;
        static bool validNickname(const std::string &nickname, size_t labelBytes = 0);
        static bool detailNumeric(std::string_view command);
        static const char *deliveryError(bool scopeCurrent, Clock::time_point accepted, Clock::time_point now);
        static bool privateLabel(std::string_view label) { return label.starts_with("whois-"); }

    private:
        struct Scope
        {
            std::string nickname_;
            std::array<SameNick, 4> aliases_;
            void observe(const std::string &mapping);
            bool matches(std::string_view nickname, const SameNick &current) const;
        };
        struct Pending
        {
            Result result_;
            Scope attribution_;
            std::string label_;
            Clock::time_point deadline_;
            size_t lines_ = 0, bytes_ = 0;
            bool dispatched_ = false, identity_ = false;
        };
        Result finish(const char *error, bool terminated = false);
        std::optional<Pending> pending_;
        std::optional<Clock::time_point> lastAccepted_;
        std::vector<Scope> drains_, startup_;
        bool feedbackOverlap(std::string_view nickname, const SameNick &same) const;
        std::vector<Scope> startupFeedback_;
        bool unknownStartup_ = false, unknownFeedback_ = false;
    };
}
