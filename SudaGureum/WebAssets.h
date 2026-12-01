#pragma once

namespace SudaGureum
{
    class HttpServer;
    class WebTemplates;

    using WebAssets = std::map<std::string, std::vector<uint8_t>>;

    std::filesystem::path webResourceDirectory(const std::optional<std::string> &setting);
    WebAssets loadWebAssets(const std::filesystem::path &directory);
    void registerWebAssets(HttpServer &server, const WebAssets &webAssets, const WebTemplates &templates);
}
