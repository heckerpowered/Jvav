#include <microsoft.h>

#include <boost/beast/zlib/inflate_stream.hpp>
#include <boost/crc.hpp>
#include <boost/dll/runtime_symbol_info.hpp>
#include <boost/endian/conversion.hpp>
#include <array>
#include <charconv>
#include <filesystem>
#include <fstream>

namespace jvav::microsoft {
    namespace {
        namespace json = boost::json;
        namespace fs = std::filesystem;

        std::string_view text(const json::object& obj, std::string_view key) {
            const auto* value = obj.if_contains(key);
            if (!value || !value->is_string()) return {};
            return value->as_string();
        }

        struct block {
            unsigned offset{}, compressed{}, size{};
            bool operator==(const block&) const = default;
        };

        struct cache {
            block location{};
            std::string bytes;
        };

        // Each worker has its own file cursor and two small decompression
        // buffers. Neither completion nor signature help waits on a global lock.
        class catalog {
            static constexpr unsigned buckets = 4096;
            static constexpr unsigned base = 4 + 12 * buckets;
            std::ifstream input;
            cache directory, pages;

            std::string_view read(block b, cache& slot) {
                if (!b.size || !b.compressed || b.size > 8 * 1024 * 1024 || b.compressed > 8 * 1024 * 1024) return {};
                if (slot.location == b) return slot.bytes;
                input.clear();
                // Raw DEFLATE lacks a zlib trailer. Leave lookahead for the
                // decoder's final Huffman code, even at a byte boundary.
                std::string encoded(b.compressed + 2, '\0');
                if (!input.seekg(std::streamoff(base) + b.offset).read(encoded.data(), b.compressed)) return {};
                slot.location = {};
                slot.bytes.resize(b.size + 1);
                namespace z = boost::beast::zlib;
                z::z_params buffers{};
                buffers.next_in = encoded.data();
                buffers.avail_in = encoded.size();
                buffers.next_out = slot.bytes.data();
                buffers.avail_out = slot.bytes.size();
                boost::system::error_code ec;
                z::inflate_stream decoder;
                decoder.write(buffers, z::Flush::finish, ec);
                if (ec != z::error::end_of_stream || buffers.total_out != b.size) return {};
                slot.bytes.resize(b.size);
                slot.location = b;
                return slot.bytes;
            }

        public:
            catalog() {
                std::error_code ec;
                const auto path = boost::dll::program_location(ec);
                if (ec) return;
                const auto directory = path.parent_path();
                const fs::path reference("stdlib/system/windows/reference/microsoft.jvd");
                input.open(directory / reference, std::ios::binary);
                if (!input) input.open(directory.parent_path() / reference, std::ios::binary);
                char magic[4];
                if (!input.read(magic, 4) || std::string_view(magic, 4) != "JVD1") input.close();
            }

            json::object find(std::string_view key) {
                if (!input.is_open()) return {};
                boost::crc_32_type crc;
                crc.process_bytes(key.data(), key.size());
                unsigned char row[12];
                input.clear();
                if (!input.seekg(4 + (crc.checksum() % buckets) * 12).read(reinterpret_cast<char*>(row), 12)) return {};
                using boost::endian::load_little_u32;
                auto lines = read({load_little_u32(row), load_little_u32(row + 4), load_little_u32(row + 8)}, directory);
                while (!lines.empty()) {
                    const auto end = lines.find('\n');
                    if (end == lines.npos) return {};
                    auto line = lines.substr(0, end);
                    lines.remove_prefix(end + 1);
                    if (!line.starts_with(key) || line.size() <= key.size() || line[key.size()] != '\t') continue;
                    line.remove_prefix(key.size() + 1);
                    std::array<unsigned, 5> entry{};
                    for (auto& number : entry) {
                        auto [ptr, error] = std::from_chars(line.data(), line.data() + line.size(), number);
                        if (error != std::errc{}) return {};
                        line.remove_prefix(ptr - line.data());
                        if (line.starts_with(' ')) line.remove_prefix(1);
                    }
                    auto [offset, compressed, size, start, length] = entry;
                    auto block = read({offset, compressed, size}, pages);
                    if (start > block.size() || length > block.size() - start) return {};
                    boost::system::error_code ec;
                    auto page = json::parse(block.substr(start, length), ec);
                    if (!ec && page.is_object()) return std::move(page.as_object());
                    break;
                }
                return {};
            }
        };
    }

    article lookup(std::string_view key, bool chinese) {
        thread_local catalog index;
        article page;
        page.english = index.find(key);
        if (chinese) {
            auto* localized = page.english.if_contains("zh-CN");
            if (localized && localized->is_object()) page.localized = std::move(localized->as_object());
        }
        return page;
    }

    article lookup_system(bool kernel, std::string_view category, std::string_view header, std::string_view name, bool chinese) {
        for (bool driver : {kernel, !kernel}) {
            const auto prefix = (driver ? "wdk/" : "sdk/") + std::string(category) + "/";
            auto page = lookup(prefix + std::string(header) + "/" + std::string(name), chinese);
            if (page.english.empty()) page = lookup(prefix + std::string(name), chinese);
            if (!page.english.empty()) return page;
        }
        return {};
    }

    const char* article::attribution() const {
        if (english.empty()) return "";
        return localized.contains("machineTranslated") ? "\n\nMicrosoft Learn · 含机译" : "\n\nMicrosoft Learn";
    }

    void resolve_completion(json::value& item) {
        const auto data = item.try_at_pointer("/data/microsoft");
        if (!data || !data->is_object()) return;
        const auto& key = data->as_object();
        const auto name = text(key, "entry");
        if (name.empty()) return;
        const auto dll = text(key, "dll");
        const bool zh = key.if_contains("zh") && key.at("zh") == true;
        const auto page = dll.empty() ? lookup_system(key.if_contains("kernel") && key.at("kernel") == true, "fn", text(key, "header"), name, zh)
                                      : lookup("dll/" + std::string(dll) + "/" + std::string(name), zh);
        if (!dll.empty() && page.english.empty()) {
            item.as_object().erase("data");
            return;
        }
        auto summary = page.section("description");
        if (summary.empty()) summary = text(key, "fallback");
        auto docs = std::string(summary.substr(0, summary.find("\n\n"))) + page.attribution();
        item.as_object().erase("data");
        item.as_object()["documentation"] = json::object{{"kind", "markdown"}, {"value", std::move(docs)}};
    }

    std::string_view article::section(std::string_view name) const {
        auto translated = text(localized, name);
        return translated.empty() ? text(english, name) : translated;
    }

    std::string_view article::field(std::string_view name) const {
        for (auto* obj : {&localized, &english}) {
            auto* members = obj->if_contains("fields");
            if (members && members->is_object()) {
                auto value = text(members->as_object(), name);
                if (!value.empty()) return value;
            }
        }
        return {};
    }

    std::string article::parameter(std::string_view label, std::size_t index, std::size_t count) const {
        const auto* params = english.if_contains("parameters");
        if (!params || !params->is_array()) return {};
        const auto& items = params->as_array();
        const json::array* match = nullptr;
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (!items[i].is_array()) continue;
            const auto& pair = items[i].as_array();
            if (pair.size() != 2 || !pair[0].is_string() || !pair[1].is_string()) continue;
            if (pair[0].as_string() == label) {
                match = &pair;
                break;
            }
            // Some compatibility bindings shorten Win32 parameter names.
            if (count == items.size() && index == i) match = &pair;
        }
        if (!match) return {};
        const std::string_view name = (*match)[0].as_string();
        auto value = field(name);
        if (value.empty()) value = (*match)[1].as_string();
        if (value.empty()) return {};
        if (name.empty() || name == label) return std::string(value);
        return "`" + std::string(name) + "` — " + std::string(value);
    }
}
