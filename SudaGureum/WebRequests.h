#pragma once

#include "HttpParser.h"

namespace SudaGureum
{
    bool onlyParameters(const HttpRequest::Queries &parameters, const std::set<std::string, LessCaseInsensitive> &allowed);
}
