#pragma once

#include "artwork.hpp"
#include "bittorrent/download_queue.hpp"
#include "catalog/catalog.hpp"
#include "catalog/remote_catalog.hpp"

#include <functional>
#include <optional>
#include <utility>

extern "C"
{
#include "settings.h"
}

namespace ui
{
    class DownloadsActivity;
    class GameActivity;
    class RemoveDownloadActivity;
    class LanTestActivity;
    class CatalogOptionsActivity;

    struct CatalogUpdateStatus
    {
        uint64_t version = 0;
        std::time_t updated_at = 0;
        std::time_t checked_at = 0;
        std::optional<CatalogLoad> result;
        bool checking = false;

        bool operator==(const CatalogUpdateStatus &other) const
        {
            return version == other.version && updated_at == other.updated_at && checked_at == other.checked_at
                   && result == other.result && checking == other.checking;
        }
    };

    struct App
    {
        App(std::string directory, bool networking)
            : directory(std::move(directory)), networking(networking),
              local_catalog_present(Catalog::has_local_file(this->directory)),
              queue(networking, "sdmc:/switch/nxtor"), artwork(networking) {}

        const std::string directory;
        const bool networking;
        bool local_catalog_present;
        Catalog catalog;
        RemoteCatalogSettings remote_catalog_settings;
        CatalogUpdateStatus catalog_update;
        bool catalog_refresh_requested = false;
        DownloadQueue queue;
        ArtworkLoader artwork;
        SwitchOptions settings = switch_default_options();
        CatalogViewState catalog_view;
        GameActivity *game_details = nullptr;
        CatalogOptionsActivity *catalog_options = nullptr;
        DownloadsActivity *downloads = nullptr;
        RemoveDownloadActivity *removal = nullptr;
        LanTestActivity *lan_test = nullptr;
        void load_settings();
        bool save_settings(const RemoteCatalogSettings *remote = nullptr);
        const char *set_remote_catalog(std::string url, uint32_t refresh_seconds);
        void settings_changed();
        bool settings_dirty = false;

        bool reset_requested = false;
    };

    class CatalogActivity;

    CatalogActivity *open_catalog(App &app);
    bool is_catalog_tile(brls::View *view);
    void catalog_queue_changed(CatalogActivity &catalog);
    void refresh_catalog(CatalogActivity &catalog);
    void open_game(App &app, const Game &game, std::function<void()> refresh_favorites);
    void refresh_game_download(App &app);
    void open_options(App &app, std::function<void()> on_return);
    void refresh_catalog_options(App &app);
    void open_about();
    void open_downloads(App &app);
    bool open_download_files(const DownloadQueue &queue, size_t index);
    void open_package_install(std::string name, std::string path, uint64_t size, std::function<void()> installed);
    void refresh_downloads(App &app);
    void refresh_download_removal(App &app);
    void refresh_lan_test(App &app);
    const char *state_name(DownloadQueue::Status status);

    const char *catalog_filter_name(CatalogOptions::Filter filter);
    CatalogOptions::Filter next_catalog_filter(CatalogOptions::Filter filter);
} // namespace ui
