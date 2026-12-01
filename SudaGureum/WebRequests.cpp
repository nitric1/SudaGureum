#include "Common.h"

#include "WebRequests.h"

namespace SudaGureum
{
    bool onlyParameters(const HttpRequest::Queries &parameters, const std::set<std::string, LessCaseInsensitive> &allowed)
    {
        return std::ranges::all_of(parameters, [&parameters, &allowed](const auto &parameter)
            { return allowed.contains(parameter.first) && parameters.count(parameter.first) == 1; });
    }
}
