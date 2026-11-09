#include "Common.h"

#include "SudaGureum.h"
#include "User.h"

namespace
{
    void writeLogs(rapidjson::Writer<rapidjson::StringBuffer> &writer,
        const std::vector<SudaGureum::LogLine> &logs)
    {
        writer.StartArray();
        for(const auto &line: logs)
        {
            writer.StartArray();
            writer.Int64(std::chrono::system_clock::to_time_t(line.time_));
            writer.String(line.nickname_);
            writer.Int(line.logType_);
            writer.String(line.message_);
            writer.EndArray();
        }
        writer.EndArray();
    }
}

int NATIVE_MAIN_NAME(int argc, native_char_t **argv)
{
    if(argc != 4 || !std::filesystem::is_regular_file("Data/Archive.db"))
    {
        std::cerr << "Usage: ArchiveRead <user> <server> <channel>; run beside an existing Data/Archive.db\n";
        return 1;
    }
    try
    {
        auto argument = [](const native_char_t *value) -> std::string
        {
#ifdef _WIN32
            return SudaGureum::encodeUtf8(value);
#else
            return value;
#endif
        };
        SudaGureum::IrcClientPool pool;
        SudaGureum::User user(argument(argv[1]), pool, {});
        auto server = argument(argv[2]);
        auto channel = argument(argv[3]);
        auto end = std::chrono::system_clock::now() + std::chrono::seconds(2);

        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
        writer.StartObject();
        writer.Key("range");
        writeLogs(writer, user.archive().read(server, channel,
            std::chrono::system_clock::from_time_t(0), end));
        writer.Key("recent");
        writeLogs(writer, user.archive().read(server, channel, end, 4096, true));
        writer.EndObject();
        std::cout << buffer.GetString() << '\n';
        return 0;
    }
    catch(const std::exception &error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
