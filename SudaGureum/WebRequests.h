#pragma once

#include "HttpParser.h"

namespace SudaGureum
{
    bool onlyParameters(const HttpRequest::Queries &parameters, const std::set<std::string, LessCaseInsensitive> &allowed);
    bool knownBoundary(const HttpRequest::Queries &parameters, const std::string &name, int64_t &boundary);
    bool knownBoundary(const HttpRequest::Queries &parameters, const std::string &name, uint64_t &boundary);
    bool positiveBoundary(const HttpRequest::Queries &parameters, const std::string &name, int64_t &id);
}
