#pragma once

namespace SudaGureum
{
    // The recognized ACTION suffix retains a supplied leading space; malformed CTCP has no value.
    std::optional<std::string_view> ircActionText(std::string_view text);

    struct IrcMessage
    {
        std::string prefix_;
        std::string command_;
        std::vector<std::string> params_;
        std::map<std::string, std::string> tags_;

        IrcMessage();
        explicit IrcMessage(std::string command);
        IrcMessage(std::string command, std::vector<std::string> params);
        IrcMessage(std::string prefix, std::string command, std::vector<std::string> params);
    };

    class IrcParser
    {
    private:
        enum class State : int32_t
        {
            None,
            InLine,
            WaitLf,
            Error
        };

    public:
        IrcParser();

    public:
        void clear();
        bool parse(const std::string &str, std::function<void (const IrcMessage &)> cb);

    public:
        explicit operator bool() const;
        bool operator !() const;

    private:
        bool parseMessage(const std::string &line, std::function<void(const IrcMessage &)> cb);

    private:
        State state_;
        std::string buffer_;
    };
}
