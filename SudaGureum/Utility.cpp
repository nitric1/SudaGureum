#include "Common.h"

#include "Utility.h"

namespace SudaGureum
{
    bool fillSecureRandomBytes(std::span<uint8_t> bytes)
    {
        try
        {
            std::random_device source;
            while(!bytes.empty())
            {
                const auto value = source();
                const auto count = std::min(bytes.size(), sizeof(value));
                std::memcpy(bytes.data(), &value, count);
                bytes = bytes.subspan(count);
            }
            return true;
        }
        catch(const std::exception &)
        {
            return false;
        }
    }

    std::string encodeUtf8(const std::wstring &str)
    {
        return boost::locale::conv::utf_to_utf<char>(str, boost::locale::conv::stop);
    }

    std::wstring decodeUtf8(const std::string &str)
    {
        return boost::locale::conv::utf_to_utf<wchar_t>(str, boost::locale::conv::stop);
    }

    // Base64 from http://stackoverflow.com/questions/10521581/base64-encode-using-boost-throw-exception
    template<typename IterT>
    using FromBase64Iterator = boost::archive::iterators::transform_width<
        boost::archive::iterators::binary_from_base64<IterT>, 8, 6>;

    std::vector<uint8_t> decodeBase64(std::string encoded)
    {
        if(encoded.empty())
        {
            return std::vector<uint8_t>();
        }
        else if(encoded.size() < 4)
        {
            throw(std::invalid_argument("base64 string is too short"));
            return {};
        }

        size_t padLen = std::count(encoded.end() - 2, encoded.end(), '=');
        std::replace(encoded.end() - padLen, encoded.end(), '=', 'A'); // '\0'
        std::vector<uint8_t> decoded(FromBase64Iterator<std::string::const_iterator>(encoded.begin()), FromBase64Iterator<std::string::const_iterator>(encoded.end()));
        decoded.erase(decoded.end() - padLen, decoded.end());
        return decoded;
    }

    namespace
    {
        constexpr int fromHexChar(char ch)
        {
            constexpr int table[256] =
            {
                //      0   1   2   3   4   5   6   7   8   9   A   B   C   D   E   F
                /*0x*/ -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                /*1x*/ -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                /*2x*/ -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                /*3x*/  0,  1,  2,  3,  4,  5,  6,  7,  8,  9, -1, -1, -1, -1, -1, -1,
                /*4x*/ -1, 10, 11, 12, 13, 14, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                /*5x*/ -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                /*6x*/ -1, 10, 11, 12, 13, 14, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                /*7x*/ -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                /*8x*/ -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                /*9x*/ -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                /*Ax*/ -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                /*Bx*/ -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                /*Cx*/ -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                /*Dx*/ -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                /*Ex*/ -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                /*Fx*/ -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
            };

            return table[static_cast<unsigned char>(ch)];
        }
    }

    std::string decodeURIComponent(const std::string &str)
    {
        std::string output;
        output.reserve(str.size());

        enum class State : int32_t
        {
            NORMAL,
            IN_PERCENT_UPPER,
            IN_PERCENT_LOWER
        } state = State::NORMAL;

        char reverted = 0;
        auto parseHex = [](char ch) -> char
        {
            using namespace fmt::literals;
            int hex = fromHexChar(ch);
            if(hex < 0)
            {
                throw(std::logic_error(std::format("invalid percent character: {0} ({0:d})", ch)));
            }
            return static_cast<char>(hex);
        };

        for(char ch : str)
        {
            switch(state)
            {
            case State::NORMAL:
                if(ch == '%')
                {
                    state = State::IN_PERCENT_UPPER;
                    reverted = 0;
                }
                else
                {
                    output += ch;
                }
                break;

            case State::IN_PERCENT_UPPER:
                reverted = parseHex(ch) << 4;
                state = State::IN_PERCENT_LOWER;
                break;

            case State::IN_PERCENT_LOWER:
                reverted |= parseHex(ch);
                output += reverted;
                state = State::NORMAL;
                break;
            }
        }

        if(state != State::NORMAL)
            throw std::logic_error("Incomplete percent encoding");
        output.shrink_to_fit();
        return output;
    }

    std::string decodeQueryString(const std::string &str)
    {
        std::string res = str;
        std::replace(res.begin(), res.end(), '+', ' ');
        return decodeURIComponent(res);
    }

    std::string generateHttpDateTime(time_t time)
    {
        struct tm t = {0,};
#ifdef _MSC_VER
        if(gmtime_s(&t, &time) != 0)
        {
            return {};
        }
#else
        if(!gmtime_r(&time, &t))
        {
            return {};
        }
#endif

        static const char *DAY_NAMES[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
        static const char *MONTH_NAMES[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
            "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
        if(t.tm_year < -1900 || t.tm_year > 8099)
            return {};
        // IMF-fixdate uses English names and exactly the formatted bytes, without a NUL terminator.
        return std::format("{}, {:02} {} {:04} {:02}:{:02}:{:02} GMT", DAY_NAMES[t.tm_wday],
            t.tm_mday, MONTH_NAMES[t.tm_mon], t.tm_year + 1900, t.tm_hour, t.tm_min, t.tm_sec);
    }

    std::string generateHttpDateTime(const std::chrono::system_clock::time_point &time)
    {
        return generateHttpDateTime(std::chrono::system_clock::to_time_t(time));
    }

    std::array<uint8_t, 20> hashSha1(const std::vector<uint8_t> &data)
    {
        std::array<uint8_t, 20> result;
        SHA1(data.data(), data.size(), result.data());
        return result;
    }

    std::string hashSha1ToHexString(const std::vector<uint8_t> &data)
    {
        static const char HexDigits[] =
        {
            '0', '1', '2', '3', '4', '5', '6', '7',
            '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'
        };

        auto digest = hashSha1(data);

        std::string str(digest.size() * 2, 0);
        for(size_t i = 0; i < digest.size(); ++i)
        {
            uint8_t b = digest[i];
            str[i * 2] = HexDigits[(b & 0xF0) >> 4];
            str[i * 2 + 1] = HexDigits[b & 0x0F];
        }

        return str;
    }

    std::deque<uint8_t> readFile(const std::filesystem::path &path)
    {
        std::ifstream ifp(path, std::ifstream::binary);
        if(!ifp)
        {
            throw(std::runtime_error("cannot open the file"));
            return {};
        }

        std::deque<uint8_t> data;
        std::array<uint8_t, BUFSIZ> chunk;
        while(ifp.read(reinterpret_cast<char *>(chunk.data()), chunk.size()) || ifp.gcount())
        {
            data.insert(data.end(), chunk.begin(), chunk.begin() + ifp.gcount());
        }

        return data;
    }

    std::vector<uint8_t> readFileIntoVector(const std::filesystem::path &path)
    {
        auto data = readFile(path);
        std::vector<uint8_t> vec(data.begin(), data.end());
        return vec;
    }
}
