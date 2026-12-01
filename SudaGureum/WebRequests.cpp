#include "Common.h"

#include "WebRequests.h"

namespace SudaGureum
{
    bool onlyParameters(const HttpRequest::Queries &parameters, const std::set<std::string, LessCaseInsensitive> &allowed)
    {
        return std::ranges::all_of(parameters, [&parameters, &allowed](const auto &parameter)
            { return allowed.contains(parameter.first) && parameters.count(parameter.first) == 1; });
    }

    namespace
    {
        template<typename Integer>
        bool parseBoundary(const HttpRequest::Queries &parameters, const std::string &name, Integer &boundary)
        {
            boundary = 0;
            const auto parameter = parameters.find(name);
            if(parameter == parameters.end()) return true;
            const auto &value = parameter->second;
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), boundary);
            return parameters.count(name) == 1 && !value.empty() &&
                std::ranges::all_of(value, [](char c) { return c >= '0' && c <= '9'; }) &&
                parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size();
        }
    }

    bool knownBoundary(const HttpRequest::Queries &parameters, const std::string &name, int64_t &boundary)
    {
        return parseBoundary(parameters, name, boundary);
    }

    bool knownBoundary(const HttpRequest::Queries &parameters, const std::string &name, uint64_t &boundary)
    {
        return parseBoundary(parameters, name, boundary);
    }

    bool positiveBoundary(const HttpRequest::Queries &parameters, const std::string &name, int64_t &id)
    {
        return knownBoundary(parameters, name, id) && (id > 0 || !parameters.contains(name));
    }
}
