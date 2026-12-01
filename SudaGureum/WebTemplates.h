#pragma once

namespace SudaGureum
{
    using TemplateData = kainjow::mustache::data;

    class WebTemplates final
    {
    public:
        explicit WebTemplates(const std::filesystem::path &webDirectory);
        std::string render(const std::string &name, const TemplateData &view = {}) const;

    private:
        std::map<std::string, TemplateData> sources_;
    };
}
