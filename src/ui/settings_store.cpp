#include "screens.hpp"
#include "diagnostics/diagnostics.hpp"

#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <fstream>
#include <limits>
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
        constexpr size_t max_settings_size = 16 * 1024;

        bool valid_number(const Json &value, unsigned min, unsigned max)
        {
            return value.is_number_unsigned() && value.get<uint64_t>() >= min
                   && value.get<uint64_t>() <= max;
        }

        Json read_settings(const char *file)
        {
            std::ifstream input(file, std::ios::binary | std::ios::ate);
            const auto size = input.tellg();
            if (size <= 0 || size > static_cast<std::streamoff>(max_settings_size))
                return nullptr;
            input.seekg(0);
            std::string text(static_cast<size_t>(size), '\0');
            if (!input.read(text.data(), text.size()))
                return nullptr;

            const auto data = Json::parse(text, nullptr, false);
            if (!data.is_object()
                || (data.contains("catalog") && !data["catalog"].is_object())
                || (data.contains("downloads") && !data["downloads"].is_object()))
                return nullptr;

            const auto catalog = data.value("catalog", Json::object());
            const auto downloads = data.value("downloads", Json::object());
            const auto valid_optional_number = [](const Json &section, const char *key, unsigned min, unsigned max) {
                const auto value = section.find(key);
                return value == section.end() || valid_number(*value, min, max);
            };
            const auto valid_optional_bool = [](const Json &section, const char *key) {
                const auto value = section.find(key);
                return value == section.end() || value->is_boolean();
            };
            const auto format = downloads.find("sd_format");
            if (!valid_optional_number(catalog, "sort", 0, static_cast<unsigned>(CatalogOptions::Sort::Size))
                || !valid_optional_number(catalog, "filter", 0, static_cast<unsigned>(CatalogOptions::Filter::Favorites))
                || !valid_optional_bool(catalog, "descending")
                || !valid_optional_number(downloads, "peer_limit", 1, MAX_DOWNLOAD_PEERS)
                || !valid_optional_number(downloads, "idle_seconds", 1, 3600)
                || !valid_optional_bool(downloads, "dht") || !valid_optional_bool(downloads, "pex")
                || (format != downloads.end() && *format != "Auto" && *format != "FAT32" && *format != "exFAT"))
                return nullptr;
            return data;
        }

        bool valid_catalog_url(const std::string &url)
        {
            auto *parsed = curl_url();
            const bool valid = parsed && (url.compare(0, 7, "http://") == 0 || url.compare(0, 8, "https://") == 0)
                               && url.find('\0') == std::string::npos
                               && curl_url_set(parsed, CURLUPART_URL, url.c_str(), CURLU_DISALLOW_USER) == CURLUE_OK;
            if (parsed)
                curl_url_cleanup(parsed);
            return valid;
        }

        RemoteCatalogSettings read_remote_catalog(const Json &catalog)
        {
            RemoteCatalogSettings remote;
            const auto seconds = catalog.find("refresh_seconds");
            const bool valid_interval = seconds == catalog.end()
                || valid_number(*seconds, 1, std::numeric_limits<uint32_t>::max());
            if (seconds != catalog.end() && valid_interval)
                remote.refresh_seconds = seconds->get<uint32_t>();

            const auto url = catalog.find("url");
            if (url == catalog.end() || *url == "")
                return remote;
            if (!url->is_string())
            {
                remote.valid = false;
                return remote;
            }
            remote.url = url->get<std::string>();
            remote.valid = valid_interval && valid_catalog_url(remote.url);
            return remote;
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

        const auto catalog_data = data.value("catalog", Json::object());
        remote_catalog_settings = read_remote_catalog(catalog_data);
        auto &options = catalog_view.options;
        options.sort = static_cast<CatalogOptions::Sort>(catalog_data.value("sort", static_cast<unsigned>(options.sort)));
        options.descending = catalog_data.value("descending", options.descending);
        options.filter = static_cast<CatalogOptions::Filter>(catalog_data.value("filter", static_cast<unsigned>(options.filter)));

        const auto downloads = data.value("downloads", Json::object());
        if (const auto format = downloads.find("sd_format"); format != downloads.end())
            queue.set_sd_format(*format == "Auto" ? std::nullopt : std::optional<bool>(*format == "exFAT"));
        auto &swarm = settings.swarm;
        swarm.peer_limit = downloads.value("peer_limit", swarm.peer_limit);
        swarm.idle_seconds = downloads.value("idle_seconds", swarm.idle_seconds);
        swarm.dht = downloads.value("dht", bool(swarm.dht));
        swarm.pex = downloads.value("pex", bool(swarm.pex));
        if (!catalog_data.contains("sort") || !catalog_data.contains("descending") || !catalog_data.contains("filter")
            || !downloads.contains("sd_format") || !downloads.contains("peer_limit") || !downloads.contains("idle_seconds")
            || !downloads.contains("dht") || !downloads.contains("pex"))
        {
            settings_changed();
            return;
        }
        queue.settings_migrated();
        catalog_view.settings_migrated();
    }

    bool App::save_settings(const RemoteCatalogSettings *remote)
    {
        const auto &options = catalog_view.options;
        const auto &swarm = settings.swarm;
        const auto format = queue.sd_format();
        auto data = read_settings(path);
        const bool preserve_main = !data.is_null();
        if (!preserve_main)
            data = read_settings(backup);
        auto &catalog = data["catalog"];
        catalog["sort"] = static_cast<int>(options.sort);
        catalog["descending"] = options.descending;
        catalog["filter"] = static_cast<int>(options.filter);
        if (remote)
        {
            if (remote->url.empty())
                catalog.erase("url");
            else
                catalog["url"] = remote->url;
            catalog["refresh_seconds"] = remote->refresh_seconds;
        }
        auto &downloads = data["downloads"];
        downloads["sd_format"] = !format ? "Auto" : *format ? "exFAT" : "FAT32";
        downloads["peer_limit"] = swarm.peer_limit;
        downloads["idle_seconds"] = swarm.idle_seconds;
        downloads["dht"] = bool(swarm.dht);
        downloads["pex"] = bool(swarm.pex);
        const auto text = data.dump(2) + '\n';
        if (text.size() > max_settings_size || !storage_mkdirs(settings_directory))
            return false;
        const int fd = open(pending, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0)
            return false;
        const bool written = storage_write(fd, text.data(), text.size()) && fsync(fd) == 0;
        const bool closed = close(fd) == 0;
        if (!written || !closed)
            return false;

        // Preserve the last readable settings while installing the new file on FAT32.
        if (preserve_main)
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

    const char *App::set_remote_catalog(std::string url, uint32_t refresh_seconds)
    {
        if (!url.empty() && !valid_catalog_url(url))
            return "Enter a valid HTTP or HTTPS catalog URL";
        if (!refresh_seconds)
            return "Enter a positive refresh interval in seconds";
        if (remote_catalog_settings.valid && url == remote_catalog_settings.url
            && refresh_seconds == remote_catalog_settings.refresh_seconds)
            return nullptr;

        RemoteCatalogSettings remote{std::move(url), refresh_seconds};
        if (!save_settings(&remote))
        {
            diagnostics_log("settings: could not save remote catalog settings");
            return "Could not save catalog settings to the microSD card";
        }
        remote_catalog_settings = std::move(remote);
        settings_dirty = false;
        return nullptr;
    }

    void App::settings_changed()
    {
        settings_dirty = !save_settings();
        if (settings_dirty)
            diagnostics_log("settings: could not save settings.json");
    }
} // namespace ui
