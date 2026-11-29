#include "Common.h"

#include "IrcParser.h"

#include "Utility.h"

namespace SudaGureum
{
    std::optional<std::string_view> ircActionText(std::string_view text)
    {
        if(!text.starts_with('\x01')) return std::nullopt;
        text.remove_prefix(1);
        // Accept a missing closing delimiter for truncated/split CTCP messages.
        if(text.ends_with('\x01')) text.remove_suffix(1);
        const auto space = text.find(' ');
        if(text.find('\x01') != std::string_view::npos || !boost::iequals(text.substr(0, space), "ACTION"))
            return std::nullopt;
        return space == std::string_view::npos ? std::string_view{} : text.substr(space);
    }

    IrcMessage::IrcMessage()
    {
    }

    IrcMessage::IrcMessage(std::string command)
        : command_(command)
    {
    }

    IrcMessage::IrcMessage(std::string command, std::vector<std::string> params)
        : command_(command)
        , params_(params)
    {
    }

    IrcMessage::IrcMessage(std::string prefix, std::string command, std::vector<std::string> params)
        : prefix_(prefix)
        , command_(command)
        , params_(params)
    {
    }

    IrcParser::IrcParser()
        : state_(State::None)
    {
    }

    void IrcParser::clear()
    {
        state_ = State::None;
        buffer_.clear();
    }

    bool IrcParser::parse(const std::string &str, std::function<void (const IrcMessage &)> cb)
    {
        if(state_ == State::Error)
        {
            return false;
        }

        auto append = [this](char ch)
        {
            const size_t BufferSizeThreshold = !buffer_.empty() && buffer_.front() == '@' ? 8703 : 4096;

            buffer_ += ch;
            if(buffer_.size() > BufferSizeThreshold)
            {
                return false;
            }

            return true;
        };

        std::string line;
        for(char ch: str)
        {
            switch(state_)
            {
            case State::None:
                if(ch == '\r' || ch == '\n')
                {
                    state_ = State::Error;
                    return false;
                }
                else
                {
                    if(!append(ch))
                    {
                        state_ = State::Error;
                        return false;
                    }
                    state_ = State::InLine;
                }
                break;

            case State::InLine:
                if(ch == '\r' || ch == '\n')
                {
                    if(ch == '\r')
                    {
                        state_ = State::WaitLf;
                    }
                    if(!parseMessage(std::move(buffer_), cb))
                    {
                        state_ = State::Error;
                        return false;
                    }
                    buffer_.clear();
                }
                else
                {
                    if(!append(ch))
                    {
                        return false;
                    }
                }
                break;

            case State::WaitLf:
                if(ch != '\n')
                {
                    state_ = State::Error;
                    return false;
                }
                else
                {
                    state_ = State::None;
                }
                break;
            }
        }

        return true;
    }

    bool IrcParser::parseMessage(const std::string &line, std::function<void (const IrcMessage &)> cb)
    {
        enum class ParseMessageState : int32_t
        {
            None,
            WaitCommand,
            InParam,
            InTrailing
        } state = ParseMessageState::None;

        std::vector<std::string> words;
        IrcMessage message;
        std::string_view content = line;
        if(content.starts_with('@'))
        {
            const auto space = content.find(' ');
            if(space == std::string_view::npos) return false;
            std::vector<std::string> tags;
            boost::split(tags, content.substr(1, space - 1), boost::is_any_of(";"));
            for(const auto &tag : tags)
            {
                const auto equal = tag.find('=');
                auto key = tag.substr(0, equal);
                if(key.empty()) return false;
                std::string value;
                auto encoded = equal == std::string::npos ? std::string_view{} : std::string_view(tag).substr(equal + 1);
                for(size_t i = 0; i < encoded.size(); ++i)
                {
                    char c = encoded[i];
                    if(c == '\\')
                    {
                        if(++i == encoded.size()) break;
                        c = encoded[i];
                        if(c == ':') c = ';'; else if(c == 's') c = ' ';
                        else if(c == 'r') c = '\r'; else if(c == 'n') c = '\n';
                    }
                    value += c;
                }
                message.tags_.insert_or_assign(std::move(key), std::move(value));
            }
            content.remove_prefix(space + 1);
            if(space + 1 > 8191 || content.size() > 510) return false;
        }
        boost::algorithm::split(words, content, boost::algorithm::is_any_of(" "));
        for(const std::string &word: words)
        {
            if(state != ParseMessageState::InTrailing && word.empty())
            {
                return false;
            }

            switch(state)
            {
            case ParseMessageState::None:
                if(word[0] == ':')
                {
                    message.prefix_ = word.substr(1);
                    if(message.prefix_.empty())
                    {
                        return false;
                    }
                    state = ParseMessageState::WaitCommand;
                }
                else
                {
                    message.command_ = word;
                    state = ParseMessageState::InParam;
                }
                break;

            case ParseMessageState::WaitCommand:
                message.command_ = word;
                state = ParseMessageState::InParam;
                break;

            case ParseMessageState::InParam:
                if(word[0] == ':')
                {
                    message.params_.push_back(word.substr(1));
                    state = ParseMessageState::InTrailing;
                }
                else
                {
                    message.params_.push_back(word);
                    if(message.params_.size() >= 15)
                    {
                        state = ParseMessageState::InTrailing;
                    }
                }
                break;

            case ParseMessageState::InTrailing:
                message.params_.back() += " " + word;
                break;
            }
        }

        static const std::regex CommandRegex("[A-Za-z]+|[0-9]{3}",
            std::regex::extended | std::regex::collate); // TODO: non-static or something
        if(!std::regex_match(message.command_, CommandRegex))
        {
            return false;
        }

        cb(message);

        return true;
    }

    IrcParser::operator bool() const
    {
        return (state_ != State::Error);
    }

    bool IrcParser::operator !() const
    {
        return (state_ == State::Error);
    }
}
