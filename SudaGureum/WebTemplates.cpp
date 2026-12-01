#include "Common.h"

#include "WebTemplates.h"
#include "Utility.h"

namespace SudaGureum
{
    namespace
    {
        constexpr const char *RequiredTemplates[] = {"page_open", "page_close", "login", "redirect", "method_error", "feedback",
            "server_label", "join_form", "server_join", "server_fields", "server_row", "servers",
            "channel_row", "peer_row", "channel_list", "channels", "unread_row", "unread_channels",
            "mention_row", "mention_rows", "mentions", "history_row", "collection_gap", "history"};

        std::string filenameText(const std::filesystem::path &file)
        {
            const auto text = file.u8string();
            return std::string(text.begin(), text.end());
        }

        std::string loadTemplate(const std::filesystem::path &file)
        {
            try
            {
                if(!std::filesystem::is_regular_file(file)) throw std::runtime_error("Expected a regular file");
                std::ifstream input(file, std::ios::binary);
                if(!input) throw std::runtime_error("Cannot open the file");
                std::string source;
                std::array<char, 8192> chunk;
                while(input.read(chunk.data(), chunk.size()) || input.gcount())
                    source.append(chunk.data(), static_cast<size_t>(input.gcount()));
                if(!input.eof()) throw std::runtime_error("Cannot read the file");
                try { decodeUtf8(source); }
                catch(const std::exception &) { throw std::runtime_error("Expected UTF-8 text"); }
                // A UTF-8 BOM is an encoding marker, not page content.
                if(source.starts_with("\xef\xbb\xbf")) source.erase(0, 3);
                return source;
            }
            catch(const std::exception &error)
            {
                throw std::runtime_error("Invalid web template " + filenameText(file) + ": " + error.what());
            }
        }

        // Partial names use only the deployed registry, independently of view fields.
        class TemplateContext final : public kainjow::mustache::basic_context<std::string>
        {
        public:
            TemplateContext(const TemplateData &view, const std::map<std::string, TemplateData> &sources)
                : view_(&view), sources_(sources) {}
            void push(const TemplateData *value) override { view_.push(value); }
            void pop() override { view_.pop(); }
            const TemplateData *get(const std::string &name) const override { return view_.get(name); }
            const TemplateData *get_partial(const std::string &name) const override
            {
                const auto found = sources_.find(name);
                return found == sources_.end() ? nullptr : &found->second;
            }

        private:
            kainjow::mustache::context<std::string> view_;
            const std::map<std::string, TemplateData> &sources_;
        };
    }

    WebTemplates::WebTemplates(const std::filesystem::path &webDirectory)
    {
        const auto directory = webDirectory / "templates";
        for(const auto name : RequiredTemplates)
            sources_.emplace(name, loadTemplate(directory / (std::string(name) + ".mustache")));

        std::map<std::string, std::set<std::string>> references;
        for(const auto &[name, source] : sources_)
        {
            using namespace kainjow::mustache;
            context<std::string> view;
            context_internal<std::string> context{view};
            component<std::string> root;
            std::string error;
            const auto file = filenameText(directory / (name + ".mustache"));
            // Use the engine's parser and tree walk, including branches with no view data.
            try { parser<std::string> parsed(source.string_value(), context, root, error); }
            catch(const std::exception &failure)
            {
                throw std::runtime_error("Invalid web template " + file + ": " + failure.what());
            }
            if(!error.empty()) throw std::runtime_error("Invalid web template " + file + ": " + error);
            root.walk_children([&](component<std::string> &part)
            {
                if(part.tag.type == tag_type::partial)
                {
                    if(!sources_.contains(part.tag.name))
                        throw std::runtime_error("Invalid web template " + file + ": unknown partial " + part.tag.name);
                    references[name].insert(part.tag.name);
                }
                return component<std::string>::walk_control::walk;
            });
        }

        std::set<std::string> visiting, complete;
        std::function<void(const std::string &)> checkCycles = [&](const std::string &name)
        {
            if(complete.contains(name)) return;
            if(!visiting.insert(name).second)
                throw std::runtime_error("Invalid web template " + filenameText(directory / (name + ".mustache")) +
                    ": cyclic partial reference");
            for(const auto &partial : references[name]) checkCycles(partial);
            visiting.erase(name);
            complete.insert(name);
        };
        for(const auto &[name, source] : sources_) checkCycles(name);
    }

    std::string WebTemplates::render(const std::string &name, const TemplateData &view) const
    {
        // Mustache maintains mutable parsing/rendering state. Each request owns its instance.
        kainjow::mustache::mustache page(sources_.at(name).string_value());
        TemplateContext context(view, sources_);
        auto result = page.render(context);
        if(!page.is_valid()) throw std::runtime_error("Cannot render web template " + name + ": " + page.error_message());
        return result;
    }
}
