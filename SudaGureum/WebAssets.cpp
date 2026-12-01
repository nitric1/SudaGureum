#include "Common.h"

#include "WebAssets.h"
#include "HttpServer.h"
#include "User.h"
#include "WebResponses.h"

namespace SudaGureum
{
    namespace
    {
        struct WebAssetRoute
        {
            const char *url_;
            const char *file_;
            const char *contentType_;
            bool requiresSession_;
        };

        constexpr WebAssetRoute WebAssetRoutes[] = {
            {"/live.js", "live.js", "text/javascript; charset=UTF-8", false},
            {"/channels.js", "channels.js", "text/javascript; charset=UTF-8", true},
            {"/history.js", "history.js", "text/javascript; charset=UTF-8", true},
            {"/history.css", "history.css", "text/css; charset=UTF-8", true}
        };
    }

    std::filesystem::path webResourceDirectory(const std::optional<std::string> &setting)
    {
        if(!setting || setting->empty())
            throw std::invalid_argument("Missing or empty web_path: select the web resource directory");
        const std::filesystem::path directory = std::u8string(setting->begin(), setting->end());
        std::error_code error;
        if(!std::filesystem::is_directory(directory, error))
            throw std::runtime_error("Invalid web_path directory: " + *setting);
        return directory;
    }

    WebAssets loadWebAssets(const std::filesystem::path &directory)
    {
        WebAssets assets;
        for(const auto &asset : WebAssetRoutes)
        {
            const auto file = directory / "static" / asset.file_;
            try
            {
                if(!std::filesystem::is_regular_file(file))
                    throw std::runtime_error("Expected a readable regular file");
                std::ifstream input(file, std::ios::binary);
                if(!input) throw std::runtime_error("Cannot open the file");
                std::vector<uint8_t> bytes;
                std::array<uint8_t, 8192> chunk;
                while(input.read(reinterpret_cast<char *>(chunk.data()), chunk.size()) || input.gcount())
                    bytes.insert(bytes.end(), chunk.begin(), chunk.begin() + input.gcount());
                if(!input.eof()) throw std::runtime_error("Cannot read the file");
                assets.emplace(asset.file_, std::move(bytes));
            }
            catch(const std::exception &)
            {
                const auto filename = file.u8string();
                throw std::runtime_error("Cannot read web resource: " + std::string(filename.begin(), filename.end()));
            }
        }
        return assets;
    }

    void registerWebAssets(HttpServer &server, const WebAssets &webAssets, const WebTemplates &templates)
    {
        for(const auto &asset : WebAssetRoutes)
            server.registerResourceProcessor(asset.url_,
                [&templates, &bytes = webAssets.at(asset.file_), contentType = asset.contentType_, requiresSession = asset.requiresSession_]
                (HttpConnection &, const HttpRequest &request, HttpResponse &response)
                {
                    if(!allowMethod(request, response, templates, HttpRequest::Method::GET)) return true;
                    if(requiresSession)
                    {
                        UserContext context;
                        if(!context.authorize(sessionKeyFromRequest(request)))
                        {
                            jsonErrorResponse(response, 401, "Sign in to continue.");
                            return true;
                        }
                    }
                    responseHeaders(response, 200, contentType);
                    response.body_.assign(bytes.begin(), bytes.end());
                    return true;
                });
    }
}
