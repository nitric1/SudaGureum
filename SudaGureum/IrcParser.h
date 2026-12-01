#pragma once

namespace SudaGureum
{
    std::string ircNicknameKey(std::string_view nickname, std::string_view mapping);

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

    struct StartupCommandError : std::invalid_argument
    {
        using std::invalid_argument::invalid_argument;
    };

    class StartupCommands
    {
    public:
        struct Line { std::string wire; IrcMessage message; };
        StartupCommands();
        explicit StartupCommands(std::string_view input);
        const auto &lines() const { return data_->lines; }
        const auto &text() const { return data_->text; }
        const auto &revision() const { return data_->revision; }

    private:
        struct Data
        {
            std::vector<Line> lines;
            std::string text, revision;
        };
        // Profile snapshots are also taken on the chat path. Share the immutable parsed list.
        std::shared_ptr<const Data> data_;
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
