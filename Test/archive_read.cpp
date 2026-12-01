#include "Common.h"

#include "SudaGureum.h"
#include "User.h"

namespace
{
    void verifyEchoReplay(SudaGureum::Archive &archive, const std::string &server, int64_t conversation)
    {
        using namespace SudaGureum;
        auto require = [](bool condition, const char *message)
        {
            if(!condition) throw std::runtime_error(message);
        };
        const auto other = archive.selectChannel(server, "#echo-label-other", "");
        // Both delivery layers must pass their resolved effective label to this same store contract.
        // Direct and batched deliveries share this resolved-label storage contract.
        for(int scenario = 0; scenario < 2; ++scenario)
        {
            const auto firstId = std::string(32, scenario ? '3' : '1');
            const auto secondId = std::string(32, scenario ? '4' : '2');
            const auto attempt = std::string(32, scenario ? 'b' : 'a');
            const auto body = scenario ? "resolved batch echo replay" : "resolved direct echo replay";
            require(archive.reserveSubmission(server, conversation, firstId, body).created_, "First reservation missing");
            require(archive.reserveSubmission(server, conversation, secondId, body).created_, "Second reservation missing");
            require(archive.reserveSubmission(server, other.id_, firstId, body).created_, "Foreign reservation missing");
            archive.prepareSubmissionEcho(server, conversation, firstId, attempt, scenario ? 2 : 1, "Collector");
            archive.prepareSubmissionEcho(server, conversation, secondId, attempt, scenario ? 1 : 2, "Collector");
            archive.prepareSubmissionEcho(server, other.id_, firstId, attempt, 1, "Collector");
            SubmissionEchoLabel label{true, attempt, conversation, firstId};
            auto first = archive.reconcileEcho(server, conversation, attempt, body, label);
            require(first.matched_ && first.insertedId_ && !first.replayed_, "First exact label did not settle");
            const auto revision = archive.submissionChanges(server, conversation, 0, 0).revision_;
            auto repeated = archive.reconcileEcho(server, conversation, attempt, "server rewrote the repeated echo", label);
            require(repeated.matched_ && repeated.replayed_ && !repeated.insertedId_, "Consumed exact label replay not recognized");
            require(archive.submissionChanges(server, conversation, 0, 0).revision_ == revision, "Replay changed outcome revision");
            for(const auto &foreign : std::vector<SubmissionEchoLabel>{
                {true, attempt, other.id_, firstId},
                {true, "different-attempt", conversation, firstId},
                {true, attempt, conversation, std::string(32, 'f')},
                {true, "", 0, ""}})
            {
                require(!archive.reconcileEcho(server, conversation, attempt, body, foreign).matched_,
                    "Foreign/malformed label consumed an equal-text submission");
            }
            const auto pending = archive.submission(server, conversation, secondId);
            require(pending && pending->state_ == Submission::Pending && !pending->archiveId_,
                "Foreign label consumed the pending second submission");
            SubmissionEchoLabel secondLabel{true, attempt, conversation, secondId};
            auto second = archive.reconcileEcho(server, conversation, attempt, body, secondLabel);
            require(second.matched_ && second.insertedId_ && second.insertedId_ != first.insertedId_,
                "Separate identical-text submissions were merged");
            auto repeatSecond = archive.reconcileEcho(server, conversation, attempt, body, secondLabel);
            require(repeatSecond.matched_ && repeatSecond.replayed_ && !repeatSecond.insertedId_,
                "Second consumed label replay was inserted");
            require(!archive.reconcileEcho(server, conversation, attempt, body).matched_,
                "Unlabelled equal text was incorrectly deduplicated against consumed labels");
            SubmissionEchoLabel foreignLabel{true, attempt, other.id_, firstId};
            require(archive.reconcileEcho(server, other.id_, attempt, body, foreignLabel).insertedId_.has_value(),
                "Foreign pending echo was consumed by the other conversation");
            const auto messages = archive.readRecentMessages(server, conversation, 100);
            require(std::ranges::count_if(messages, [&](const auto &row) { return row.message_ == body; }) == 2,
                "Exact labelled echo replay duplicated outgoing history");
        }
    }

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
        std::cerr << "Usage: ArchiveRead <user> <server> <conversation-id> [before-id|--check-echo-replay]; run beside an existing Data/Archive.db\n";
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
        auto selected = argument(argv[3]);
        int64_t conversationId = 0;
        const auto parsedConversation = std::from_chars(selected.data(), selected.data() + selected.size(), conversationId);
        if(parsedConversation.ec != std::errc{} || parsedConversation.ptr != selected.data() + selected.size() || conversationId <= 0)
            throw std::invalid_argument("Invalid conversation-id");
        const auto record = user.archive().conversation(server, conversationId);
        if(!record) throw std::out_of_range("Conversation not found");
        if(argc == 5 && argument(argv[4]) == "--check-echo-replay")
        {
            verifyEchoReplay(user.archive(), server, conversationId);
            std::cout << "PASS: resolved-label echo replay, foreign scopes and equal-text submissions\n";
            return 0;
        }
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
        auto range = user.archive().read(server, conversationId, std::chrono::system_clock::from_time_t(0), end);
        auto recent = user.archive().read(server, conversationId, end, 4096, true);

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
        writeLogs(writer, beforeId ? user.archive().readEarlierMessages(server, conversationId, *beforeId, 3) :
            user.archive().readRecentMessages(server, conversationId, 3), true);
        auto collection = record->kind_ == SudaGureum::ConversationKind::Channel ?
            user.archive().collectionInfo(server, conversationId) : SudaGureum::CollectionInfo{};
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
