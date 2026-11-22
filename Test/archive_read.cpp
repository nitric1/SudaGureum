#include "Common.h"

#include "SudaGureum.h"
#include "User.h"

namespace
{
    void writeLogs(rapidjson::Writer<rapidjson::StringBuffer> &writer,
        const std::vector<SudaGureum::LogLine> &logs, bool includeId = false)
    {
        writer.StartArray();
        for(const auto &line: logs)
        {
            writer.StartArray();
            writer.Int64(std::chrono::system_clock::to_time_t(line.time_));
            writer.String(line.nickname_);
            writer.Int(line.logType_);
            writer.String(line.message_);
            if(includeId) writer.Int64(line.id_);
            writer.EndArray();
        }
        writer.EndArray();
    }
}

int NATIVE_MAIN_NAME(int argc, native_char_t **argv)
{
    if((argc != 4 && argc != 5) || !std::filesystem::is_regular_file("Data/Archive.db"))
    {
        std::cerr << "Usage: ArchiveRead <user> <server> <channel> [before-id]; run beside an existing Data/Archive.db\n";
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
        std::optional<int64_t> beforeId;
        if(argc == 5)
        {
            auto boundary = argument(argv[4]);
            int64_t id = 0;
            auto parsed = std::from_chars(boundary.data(), boundary.data() + boundary.size(), id);
            if(parsed.ec != std::errc() || parsed.ptr != boundary.data() + boundary.size() || id <= 0)
                throw std::invalid_argument("Invalid before-id");
            beforeId = id;
        }
        auto range = user.archive().read(server, channel, std::chrono::system_clock::from_time_t(0), end);
        auto recent = user.archive().read(server, channel, end, 4096, true);

        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
        writer.StartObject();
        writer.Key("range");
        writeLogs(writer, range);
        writer.Key("recent");
        writeLogs(writer, recent);
        writer.Key("rangeIds");
        writer.StartArray();
        for(const auto &line : range) writer.Int64(line.id_);
        writer.EndArray();
        writer.Key("recentIds");
        writer.StartArray();
        for(const auto &line : recent) writer.Int64(line.id_);
        writer.EndArray();
        writer.Key("messages");
        writeLogs(writer, beforeId ? user.archive().readEarlierMessages(server, channel, *beforeId, 3) :
            user.archive().readRecentMessages(server, channel, 3), true);
        auto collection = user.archive().collectionInfo(server, channel);
        writer.Key("collectionState");
        writer.Int(collection.state_);
        writer.Key("gaps");
        writer.StartArray();
        for(const auto &gap : collection.gaps_)
        {
            writer.StartArray();
            writer.Int64(gap.id_);
            writer.Int64(gap.afterMessageId_);
            writer.Int64(std::chrono::system_clock::to_time_t(gap.stoppedAt_));
            if(gap.resumedAt_) writer.Int64(std::chrono::system_clock::to_time_t(*gap.resumedAt_));
            else writer.Null();
            writer.Bool(gap.uncertainStart_);
            writer.EndArray();
        }
        writer.EndArray();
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
