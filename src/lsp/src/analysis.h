#pragma once

#include <mamba/mamba.h>

#include <boost/json.hpp>

#include <memory>

namespace jvav {
    namespace json = boost::json;

    using source_text = std::shared_ptr<const std::string>;

    struct buffer {
        source_text text;
        std::int64_t version;
        std::optional<json::array> published;
    };

    struct document {
        source_text saved;
        std::optional<buffer> editor;
    };

    using documents = std::map<std::string, document, std::less<>>;

    class analysis {
    public:
        explicit analysis(const mamba::language_pack& language);
        void update(const documents& inputs);

        static json::object capabilities();
        json::array diagnostics(std::size_t index) const;
        json::value request(std::string_view method, const json::value& params) const;

    private:
        struct occurrence {
            mamba::source_span span;
            mamba::symbol_id target;
            bool declaration;
        };

        struct file {
            std::string uri;
            source_text text;
            std::vector<std::size_t> extra_bytes;
            std::vector<occurrence> names;

            std::size_t utf16_offset(std::size_t byte) const;
            const occurrence* name_at(std::size_t byte) const;
        };

        std::vector<file> files;
        mamba::incremental_compilation compilation;
        const mamba::compilation_context& context;

        void index_names(std::size_t i);

        std::size_t byte_offset(std::size_t index, const json::value& position) const;
        json::object range(std::size_t index, mamba::source_span span) const;
        json::object location(std::size_t index, mamba::source_span span) const;
        std::string signature(mamba::symbol_id id) const;
        json::array completions(std::size_t index, std::size_t byte) const;
        json::array symbols(std::size_t index) const;
        json::object semantic_tokens(std::size_t index) const;
    };
} // namespace jvav
