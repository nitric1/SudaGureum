#include "Common.h"
#include "WebSocketParser.h"

namespace SudaGureum
{
    bool WebSocketParser::parse(const std::vector<uint8_t> &data,
        std::function<void(const WebSocketRequest &)> control,
        std::function<void(const SudaGureumRequest &)> application)
    {
        if(errorCode_) return false;
        for(const auto byte : data)
        {
            if(!readingPayload_)
            {
                header_.push_back(byte);
                if(header_.size() == 2)
                {
                    final_ = (header_[0] & 128) != 0;
                    opcode_ = header_[0] & 15;
                    const auto length = header_[1] & 127;
                    if((header_[0] & 112) || !(header_[1] & 128)) return fail(1002);
                    if(opcode_ != 0 && opcode_ != 1 && opcode_ != 2 && opcode_ != 8 && opcode_ != 9 && opcode_ != 10)
                        return fail(1002);
                    if(opcode_ >= 8 && (!final_ || length > 125)) return fail(1002);
                    if(opcode_ < 8 && ((opcode_ == 0) != fragmented_)) return fail(1002);
                    if(opcode_ == 2) return fail(1003);
                    headerSize_ = 2 + (length == 126 ? 2 : length == 127 ? 8 : 0) + 4;
                }
                if(header_.size() != headerSize_) continue;
                const auto shortLength = header_[1] & 127;
                payloadSize_ = shortLength < 126 ? shortLength : 0;
                if(shortLength >= 126)
                {
                    const size_t count = shortLength == 126 ? 2 : 8;
                    for(size_t index = 0; index < count; ++index) payloadSize_ = (payloadSize_ << 8) | header_[2 + index];
                    if((shortLength == 126 && payloadSize_ < 126) || (shortLength == 127 && (payloadSize_ < 65536 || header_[2] & 128)))
                        return fail(1002);
                }
                if(payloadSize_ > MaxMessageBytes || (opcode_ < 8 && payloadSize_ > MaxMessageBytes - message_.size()))
                    return fail(1009);
                std::copy(header_.end() - 4, header_.end(), mask_.begin());
                header_.clear();
                headerSize_ = 2;
                readingPayload_ = true;
                payload_.clear();
                if(payloadSize_) continue;
            }
            else payload_.push_back(byte ^ mask_[payload_.size() % 4]);
            if(payload_.size() == payloadSize_)
            {
                if(!finishFrame(control, application)) return false;
                readingPayload_ = false;
            }
        }
        return true;
    }

    bool WebSocketParser::finishFrame(const std::function<void(const WebSocketRequest &)> &control,
        const std::function<void(const SudaGureumRequest &)> &application)
    {
        if(opcode_ >= 8)
        {
            if(opcode_ == 8)
            {
                if(payload_.size() == 1) return fail(1002);
                if(payload_.size() >= 2)
                {
                    const auto code = (payload_[0] << 8) | payload_[1];
                    if(!((code >= 1000 && code <= 1014 && code != 1004 && code != 1005 && code != 1006) ||
                         (code >= 3000 && code <= 4999))) return fail(1002);
                    try { decodeUtf8(std::string(payload_.begin() + 2, payload_.end())); }
                    catch(const std::exception &) { return fail(1007); }
                }
                control({WebSocketRequest::Command::Close, payload_});
            }
            else if(opcode_ == 9) control({WebSocketRequest::Command::Ping, payload_});
            return true;
        }
        message_.insert(message_.end(), payload_.begin(), payload_.end());
        fragmented_ = !final_;
        if(!final_) return true;
        try { decodeUtf8(std::string(message_.begin(), message_.end())); }
        catch(const std::exception &) { return fail(1007); }
        rapidjson::Document document;
        SudaGureumRequest request;
        if(!message_.empty() && std::ranges::find(message_, uint8_t(0)) == message_.end() &&
            !document.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(
                reinterpret_cast<const char *>(message_.data()), message_.size()).HasParseError() && document.IsObject())
        {
            std::set<std::string> members;
            bool valid = true;
            for(auto iterator = document.MemberBegin(); iterator != document.MemberEnd(); ++iterator)
            {
                const auto &member = *iterator;
                std::string key(member.name.GetString(), member.name.GetStringLength());
                if(!members.insert(key).second || (key != "type" && key != "id" && key != "op" && key != "params")) valid = false;
            }
            const auto id = document.FindMember("id"), type = document.FindMember("type"), op = document.FindMember("op");
            if(id != document.MemberEnd() && id->value.IsString() && id->value.GetStringLength() > 0 &&
                id->value.GetStringLength() <= 64 && members.size() == document.MemberCount())
                request.id_ = std::string(id->value.GetString(), id->value.GetStringLength());
            if(op != document.MemberEnd() && op->value.IsString() && op->value.GetStringLength() > 0 && op->value.GetStringLength() <= 64)
                request.operation_ = std::string(op->value.GetString(), op->value.GetStringLength());
            if(const auto params = document.FindMember("params"); params != document.MemberEnd())
            {
                if(!params->value.IsObject()) valid = false;
                else
                {
                    request.parameters_.assign(message_.begin(), message_.end());
                }
            }
            request.valid_ = valid && request.id_.has_value() && !request.operation_.empty() &&
                type != document.MemberEnd() && type->value.IsString() &&
                std::string_view(type->value.GetString(), type->value.GetStringLength()) == "request";
        }
        message_.clear();
        application(request);
        return true;
    }
}
