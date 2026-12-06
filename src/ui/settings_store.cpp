#include "screens.hpp"
#include "diagnostics/diagnostics.hpp"

#include <nlohmann/json.hpp>

#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <fstream>
#include <unistd.h>

extern "C"
{
#include "platform/storage.h"
}

namespace ui
{
    namespace
    {
        using Json = nlohmann::json;
        constexpr char settings_directory[] = "sdmc:/switch/nxtor";
        constexpr char path[] = "sdmc:/switch/nxtor/settings.json";
        constexpr char backup[] = "sdmc:/switch/nxtor/settings.json.bak";
        constexpr char pending[] = "sdmc:/switch/nxtor/settings.json.tmp";

        bool valid_number(const Json &value, unsigned min, unsigned max)
        {
            return value.is_number_unsigned() && value.get<uint64_t>() >= min
                   && value.get<uint64_t>() <= max;
        }

        Json read_settings(const char *file)
        {
            std::ifstream input(file, std::ios::binary | std::ios::ate);
            const auto size = input.tellg();
            if (size <= 0 || size > 4096)
                return nullptr;
            input.seekg(0);
            std::string text(static_cast<size_t>(size), '\0');
            if (!input.read(text.data(), text.size()))
                return nullptr;

            const auto data = Json::parse(text, nullptr, false);
            if (!data.is_object() || !data.contains("catalog") || !data.contains("downloads"))
                return nullptr;
            const auto &catalog = data["catalog"];
            const auto &downloads = data["downloads"];
            if (!catalog.is_object() || !downloads.is_object())
                return nullptr;

            const auto field = [](const Json &object, const char *key) {
                const auto value = object.find(key);
                return value == object.end() ? Json(nullptr) : *value;
            };
            const auto format = field(downloads, "sd_format");
            if (!valid_number(field(catalog, "sort"), 0, static_cast<unsigned>(CatalogOptions::Sort::Size))
                || !valid_number(field(catalog, "filter"), 0, static_cast<unsigned>(CatalogOptions::Filter::Favorites))
                || !field(catalog, "descending").is_boolean()
                || !valid_number(field(downloads, "peer_limit"), 1, MAX_DOWNLOAD_PEERS)
                || !valid_number(field(downloads, "idle_seconds"), 1, 3600)
                || !field(downloads, "dht").is_boolean() || !field(downloads, "pex").is_boolean()
                || (format != "Auto" && format != "FAT32" && format != "exFAT"))
                return nullptr;
            return data;
        }

        bool remove_if_present(const char *file)
        {
            return unlink(file) == 0 || errno == ENOENT;
        }
    }

    void App::load_settings()
    {
        catalog_view.load();
        auto data = read_settings(path);
        if (data.is_null())
            data = read_settings(backup);
        if (data.is_null())
        {
            settings_changed();
            return;
        }

        const auto &catalog_data = data["catalog"];
        auto &options = catalog_view.options;
        options.sort = static_cast<CatalogOptions::Sort>(catalog_data["sort"].get<unsigned>());
        options.descending = catalog_data["descending"].get<bool>();
        options.filter = static_cast<CatalogOptions::Filter>(catalog_data["filter"].get<unsigned>());

        const auto &downloads = data["downloads"];
        const auto &format = downloads["sd_format"];
        queue.set_sd_format(format == "Auto" ? std::nullopt : std::optional<bool>(format == "exFAT"));
        auto &swarm = settings.swarm;
        swarm.peer_limit = downloads["peer_limit"].get<size_t>();
        swarm.idle_seconds = downloads["idle_seconds"].get<unsigned>();
        swarm.dht = downloads["dht"].get<bool>();
        swarm.pex = downloads["pex"].get<bool>();
        queue.settings_migrated();
        catalog_view.settings_migrated();
    }

    bool App::save_settings()
    {
        const auto &options = catalog_view.options;
        const auto &swarm = settings.swarm;
        const auto format = queue.sd_format();
        const Json data{
            {"catalog", {{"sort", static_cast<int>(options.sort)}, {"descending", options.descending},
                         {"filter", static_cast<int>(options.filter)}}},
            {"downloads", {{"sd_format", !format ? "Auto" : *format ? "exFAT" : "FAT32"},
                           {"peer_limit", swarm.peer_limit}, {"idle_seconds", swarm.idle_seconds},
                           {"dht", bool(swarm.dht)}, {"pex", bool(swarm.pex)}}}
        };
        const auto text = data.dump(2) + '\n';
        if (!storage_mkdirs(settings_directory))
            return false;
        const int fd = open(pending, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0)
            return false;
        const bool written = storage_write(fd, text.data(), text.size()) && fsync(fd) == 0;
        const bool closed = close(fd) == 0;
        if (!written || !closed)
            return false;

        // Preserve the last readable settings while installing the new file on FAT32.
        if (!read_settings(path).is_null())
        {
            if (!remove_if_present(backup) || rename(path, backup) != 0)
                return false;
        }
        else if (!remove_if_present(path))
            return false;
        if (rename(pending, path) != 0)
            return false;

        queue.settings_migrated();
        catalog_view.settings_migrated();
        return true;
    }

    void App::settings_changed()
    {
        settings_dirty = !save_settings();
        if (settings_dirty)
            diagnostics_log("settings: could not save settings.json");
    }
} // namespace ui
