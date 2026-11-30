#include "Common.h"

#include "Configure.h"

#include "Utility.h"

namespace SudaGureum
{
    void validateIrcServerPassword(const std::string &password)
    {
        // "PASS :" and CRLF occupy eight of the 512 bytes in an IRC line.
        if(password.size() > 504 || std::ranges::any_of(password, [](unsigned char c) { return c < ' ' || c == 127; }))
            throw std::invalid_argument("Invalid IRC server password");
        try { decodeUtf8(password); }
        catch(const std::exception &) { throw std::invalid_argument("Invalid IRC server password"); }
    }

    uint16_t validateIrcConnectionSettings(const std::string &host, std::string_view port, const std::string &nickname)
    {
        auto token = [](const std::string &value, const char *name)
        {
            if(value.empty() || std::ranges::any_of(value, [](unsigned char c) { return c <= ' ' || c == 127; }))
                throw std::invalid_argument(std::string("Invalid ") + name + ": expected one nonempty token");
            try { decodeUtf8(value); }
            catch(const std::exception &) { throw std::invalid_argument(std::string("Invalid ") + name + ": expected UTF-8"); }
        };
        token(host, "irc_host");
        unsigned int number = 0;
        const auto result = std::from_chars(port.data(), port.data() + port.size(), number);
        if(result.ec != std::errc{} || result.ptr != port.data() + port.size() || !number || number > 65535)
            throw std::invalid_argument("Invalid irc_port: expected an integer from 1 to 65535");
        token(nickname, "irc_nickname");
        if(nickname.find_first_of(",:") != std::string::npos)
            throw std::invalid_argument("Invalid irc_nickname: expected one IRC nickname");
        return static_cast<uint16_t>(number);
    }

    Configure::Configure()
    {
    }

    bool Configure::load(const std::filesystem::path &file)
    {
        std::ifstream ifp(file, std::ifstream::binary);
        if(!ifp)
            return false;

        auto fileBeginPos = ifp.tellg();
        ifp.seekg(0, std::ifstream::end);
        size_t fileSize = ifp.tellg() - fileBeginPos;
        ifp.seekg(0, std::ifstream::beg);

        std::vector<char> buffer(fileSize);
        if(!ifp.read(buffer.data(), fileSize))
            return false;

        ifp.close();

        buffer.push_back('\0');
        auto it = buffer.begin();
        if(buffer.size() >= 3) // skip bom
        {
            if(*it == '\xEF' && *(it + 1) == '\xBB' && *(it + 2) == '\xBF')
                it += 3;
        }

        std::string str(&*it), name, value;
        std::istringstream is(str);
        size_t pos;

        while(!is.eof())
        {
            std::getline(is, str);

            pos = str.find('=');
            if(pos == std::string::npos)
                continue;

            name.assign(str.begin(), str.begin() + pos);
            value.assign(str.begin() + pos + 1, str.end());

            boost::algorithm::trim(name);
            boost::algorithm::trim(value);

            if(name.empty())
                continue;
            else if(name[0] == '#') // comment
                continue;

            confMap_.emplace(std::move(name), std::move(value));
        }

        return true;
    }

    Configure::ConfigureMap::const_iterator Configure::find(const std::string &name) const
    {
        return confMap_.find(name);
    }

    bool Configure::exists(const std::string &name) const
    {
        return find(name) != confMap_.end();
    }

    std::optional<std::string> Configure::get(const std::string &name) const
    {
        auto it = find(name);
        if(it == confMap_.end())
            return {};
        return it->second;
    }
}
