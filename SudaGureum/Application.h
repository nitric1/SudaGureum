#pragma once

#include "Singleton.h"

namespace SudaGureum
{
    class HttpServer;
    class WebTemplates;

    class Application : public Singleton<Application>
    {
    private:
        Application();

    public:
        int run(int argc, native_char_t **argv);

    public:
        bool daemonized() const { return daemonized_; }

    private:
        void registerHttpResourceProcessors(HttpServer &server,
            const std::map<std::string, std::vector<uint8_t>> &webAssets, const WebTemplates &templates);

    private:
        bool daemonized_;

        friend class Singleton<Application>;
    };
}
