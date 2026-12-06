#include "screens.hpp"
#include "widgets.hpp"
#include "diagnostics/diagnostics.hpp"
#include "platform/lan_test.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <switch.h>

extern "C"
{
#include "platform/runtime.h"
}

namespace ui
{
    class ClearImageCacheActivity : public brls::Activity
    {
    public:
        explicit ClearImageCacheActivity(ArtworkLoader &artwork) : artwork(artwork) {}

        brls::View *createContentView() override
        {
            auto *overlay = new ModalOverlay();
            auto *panel = modal_panel(540, "Clear image cache?");

            const auto used = artwork.image_cache_used();
            const auto limit = volume(ArtworkLoader::image_cache_limit());
            auto *usage = label(used ? volume(*used) + " used of " + limit
                                     : "Usage unavailable · " + limit + " limit", 20);
            panel->addView(usage);

            auto *controls = new brls::Box(brls::Axis::ROW);
            controls->setMarginTop(24);
            add_controls(controls, {
                button("Cancel", [] { brls::Application::popActivity(); }, brls::SOUND_BACK),
                button("Clear", [this] {
                    brls::Application::notify(artwork.clear_image_cache()
                        ? "Clearing image cache…" : "Could not clear image cache");
                    brls::Application::popActivity();
                })
            });
            panel->addView(controls);
            overlay->addView(panel);
            overlay->hide([] {}, false, 0);
            return overlay;
        }

        void onContentAvailable() override { back(*this, "clear-image-cache"); }

    private:
        ArtworkLoader &artwork;
    };

    brls::Box *add_option(brls::Box *content, const char *title,
                          std::function<void()> action, brls::Label **value = nullptr)
    {
        auto *row = new brls::Box(brls::Axis::ROW);
        row->setHeight(52);
        row->setPadding(0, 12, 0, 12);
        row->setMarginBottom(5);
        row->setAlignItems(brls::AlignItems::CENTER);
        row->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
        row->setFocusable(true);
        row->setHighlightCornerRadius(4);
        row->addView(label(title, 20, true));
        if (value)
        {
            *value = label("", 18, true);
            (*value)->setTextColor(nvgRGB(92, 223, 202));
            row->addView(*value);
        }
        row->registerAction("", brls::BUTTON_A, [action = std::move(action)](brls::View *)
                            { action(); return true; }, true, brls::SOUND_CLICK);
        content->addView(row);
        return row;
    }

    class OptionsOverlay : public brls::Box
    {
    public:
        OptionsOverlay(const char *title, brls::Box *content, const char *action, bool dim_background = false)
            : brls::Box(brls::Axis::ROW)
        {
            auto *panel = ui::frame(title, content, {{"A", action}, {"B", "Back"}}, 10, nullptr, 30, 28);
            panel->setWidth(450);
            panel->setBackgroundColor(nvgRGB(11, 20, 27));
            panel->show([] {}, false, 0);
            setJustifyContent(brls::JustifyContent::FLEX_END);
            if (dim_background)
                setBackgroundColor(nvgRGBA(0, 0, 0, 76));
            addView(panel);
            hide([] {}, false, 0);
        }

        bool isTranslucent() override { return true; }
    };

    class CatalogOptionsActivity : public brls::Activity
    {
    public:
        explicit CatalogOptionsActivity(App &app) : app(app), catalog_options(app.catalog_view.options) {}
        ~CatalogOptionsActivity() override { app.catalog_options = nullptr; }

        brls::View *createContentView() override
        {
            auto *content = new brls::Box(brls::Axis::COLUMN);
            add_option(content, "Sort by", [this]
                       {
                using Sort = CatalogOptions::Sort;
                catalog_options.sort = catalog_options.sort == Sort::Size ? Sort::Catalog
                    : static_cast<Sort>(static_cast<int>(catalog_options.sort) + 1);
                changed(); }, &sort);
            add_option(content, "Order", [this]
                       { catalog_options.descending = !catalog_options.descending; changed(); }, &order);
            add_option(content, "Filter", [this]
                       {
                catalog_options.filter = next_catalog_filter(catalog_options.filter);
                changed(); }, &filter_value);
            if (!app.local_catalog_present)
            {
                add_option(content, "Catalog URL", [this] { edit_url(); }, &url);
                url->setWidth(0);
                url->setGrow(1);
                url->setMarginLeft(12);
                url->setHorizontalAlign(brls::HorizontalAlign::RIGHT);
                add_option(content, "Refresh interval", [this] { edit_interval(); }, &interval);
                check_for_updates = add_option(content, "Check for updates", [this] {
                    if (app.remote_catalog_settings.enabled() && !app.catalog_update.checking)
                        app.catalog_refresh_requested = true;
                });
                status = label("", 16);
                status->setMargins(8, 12, 0, 12);
                content->addView(status);
            }
            update();
            refresh();
            return new OptionsOverlay("Catalog", content, "Select");
        }

        void onContentAvailable() override
        {
            app.catalog_options = this;
            back(*this, "catalog-options");
        }

        void refresh()
        {
            const auto &update = app.catalog_update;
            if (!status || (shown_update && *shown_update == update))
                return;
            shown_update = update;
            std::string text = "Version " + (update.version ? std::to_string(update.version) : "—");
            text += "\nLast updated " + format_time(update.updated_at);
            if (update.checking)
                text += "\nChecking for updates…";
            else
            {
                text += "\nLast checked " + format_time(update.checked_at);
                if (update.result)
                    text += std::string(" · ") + check_result(*update.result);
            }
            status->setText(text);
        }

    private:
        static std::string format_time(std::time_t value)
        {
            std::tm local{};
            char text[24];
            if (value > 0 && localtime_r(&value, &local) && std::strftime(text, sizeof text, "%Y-%m-%d %H:%M:%S", &local))
                return text;
            return "—";
        }

        static const char *check_result(CatalogLoad result)
        {
            switch (result)
            {
            case CatalogLoad::Ready: return "Updated";
            case CatalogLoad::Unchanged: return "No newer version";
            case CatalogLoad::NetworkError: return "Network error";
            case CatalogLoad::InvalidJson: return "Invalid catalog";
            case CatalogLoad::CacheError: return "Save failed";
            case CatalogLoad::TooLarge: return "Catalog too large";
            default: return "Check failed";
            }
        }

        void edit_url()
        {
            const auto &remote = app.remote_catalog_settings;
            char input[4096]{};
            if (switch_keyboard("Catalog URL (HTTP or HTTPS)", remote.url.c_str(), input, sizeof input))
                save_remote(input, remote.refresh_seconds);
        }

        void edit_interval()
        {
            const auto &remote = app.remote_catalog_settings;
            const auto current = std::to_string(remote.refresh_seconds);
            char input[32]{};
            if (!switch_keyboard("Refresh interval in seconds", current.c_str(), input, sizeof input))
                return;

            uint32_t seconds = 0;
            const auto result = std::from_chars(input, input + std::strlen(input), seconds);
            if (result.ec != std::errc{} || *result.ptr != '\0' || !seconds)
            {
                brls::Application::notify("Enter a positive refresh interval in seconds");
                return;
            }
            save_remote(remote.url, seconds);
        }

        void save_remote(std::string address, uint32_t seconds)
        {
            if (const char *error = app.set_remote_catalog(std::move(address), seconds))
                brls::Application::notify(error);
            else
                update();
        }

        void update()
        {
            const char *sort_names[] = {"Catalog order", "Title", "Release date", "Size"};
            sort->setText(sort_names[static_cast<int>(catalog_options.sort)]);
            order->setText(catalog_options.descending ? "Descending" : "Ascending");
            filter_value->setText(catalog_filter_name(catalog_options.filter));
            if (url)
            {
                const auto &remote = app.remote_catalog_settings;
                url->setText(remote.url.empty() ? (remote.valid ? "Not set" : "Invalid URL") : remote.url);
                interval->setText(std::to_string(remote.refresh_seconds) + " s");
                const auto visibility = remote.enabled() ? brls::Visibility::VISIBLE : brls::Visibility::GONE;
                check_for_updates->setVisibility(visibility);
                check_for_updates->setFocusable(remote.enabled());
                status->setVisibility(visibility);
            }
        }

        void changed()
        {
            app.settings_changed();
            update();
        }

        App &app;
        CatalogOptions &catalog_options;
        brls::Label *sort = nullptr, *order = nullptr, *filter_value = nullptr;
        brls::Label *url = nullptr, *interval = nullptr, *status = nullptr;
        brls::Box *check_for_updates = nullptr;
        std::optional<CatalogUpdateStatus> shown_update;
    };

    class DownloadOptionsActivity : public brls::Activity
    {
    public:
        explicit DownloadOptionsActivity(App &app) : app(app), settings(app.settings), queue(app.queue) {}

        brls::View *createContentView() override
        {
            auto *content = new brls::Box(brls::Axis::COLUMN);
            add_option(content, "microSD format", [this]
                       { queue.cycle_sd_format(); changed(); }, &sd_format);
            add_option(content, "Peer limit", [this]
                           {
            const size_t choices[] = {1, 2, 4, 8, 12, 16, 24, 32};
            const auto *next = std::upper_bound(std::begin(choices), std::end(choices),
                                                settings.swarm.peer_limit);
            settings.swarm.peer_limit = next == std::end(choices) ? choices[0] : *next;
            changed(); }, &peers);
            add_option(content, "Idle timeout", [this]
                          {
            const unsigned choices[] = {30, 60, 120, 300, 600};
            const auto *next = std::upper_bound(std::begin(choices), std::end(choices),
                                                settings.swarm.idle_seconds);
            settings.swarm.idle_seconds = next == std::end(choices) ? choices[0] : *next;
            changed(); }, &idle);
            add_option(content, "DHT", [this]
                       { settings.swarm.dht = !settings.swarm.dht; changed(); }, &dht);
            add_option(content, "PEX", [this]
                       { settings.swarm.pex = !settings.swarm.pex; changed(); }, &pex);
            update();
            return new OptionsOverlay("BitTorrent", content, "Change");
        }

        void onContentAvailable() override { back(*this, "download-options"); }

    private:
        void update()
        {
            peers->setText(std::to_string(settings.swarm.peer_limit));
            idle->setText(std::to_string(settings.swarm.idle_seconds) + " s");
            dht->setText(settings.swarm.dht ? "On" : "Off");
            pex->setText(settings.swarm.pex ? "On" : "Off");
            sd_format->setText(queue.sd_format_label());
        }

        void changed()
        {
            app.settings_changed();
            update();
        }

        App &app;
        SwitchOptions &settings;
        DownloadQueue &queue;
        brls::Label *peers = nullptr, *idle = nullptr, *dht = nullptr, *pex = nullptr, *sd_format = nullptr;
    };

    class ResetSettingsActivity : public brls::Activity
    {
    public:
        explicit ResetSettingsActivity(App &app) : app(app) {}

        brls::View *createContentView() override
        {
            auto *overlay = new ModalOverlay();
            auto *panel = modal_panel(660, "Reset to default?");
            auto *message = label("This permanently deletes downloads, favorites, settings, and other data in "
                                  "/switch/nxtor. The NRO, nxtor.json, and cacert.pem are kept. The app will close.", 20);
            panel->addView(message);

            auto *controls = new brls::Box(brls::Axis::ROW);
            controls->setMarginTop(24);
            add_controls(controls, {
                button("Cancel", [] { close_screen("reset"); }, brls::SOUND_BACK),
                button("Reset and close", [this] {
                    app.reset_requested = true;
                    brls::Application::quit();
                })
            });
            panel->addView(controls);
            overlay->addView(panel);
            overlay->hide([] {}, false, 0);
            return overlay;
        }

        void onContentAvailable() override { back(*this, "reset"); }

    private:
        App &app;
    };

    class LanTestActivity : public brls::Activity
    {
    public:
        LanTestActivity(App &app, std::string address) : app(app), address(std::move(address)) {}
        ~LanTestActivity() override { app.lan_test = nullptr; }

        brls::View *createContentView() override
        {
            app.lan_test = this;
            auto *content = new brls::Box(brls::Axis::COLUMN);
            content->addView(label(address + ":" + std::to_string(LanTest::port), 20, true));
            status = label("Connecting…", 20, true);
            status->setMarginTop(12);
            content->addView(status);
            if (!test.start(address.c_str()))
                status->setText("Could not start the test. Enter the PC's IPv4 address.");
            return frame("LAN TCP speed test", content, {{"B", "Back"}});
        }

        void onContentAvailable() override
        {
            registerAction("Back", brls::BUTTON_B, [this](brls::View *) {
                test.cancel();
                close_screen("lan-test");
                return true;
            }, true, brls::SOUND_BACK);
        }

        void refresh()
        {
            if (reported)
                return;
            if (test.done()) {
                reported = true;
                const uint64_t bytes = test.received.load(), elapsed = test.elapsed_ms;
                const uint64_t rate = elapsed ? bytes * 1000 / elapsed : 0;
                diagnostics_log("lan-test: host=%s bytes=%llu elapsed_ms=%llu bytes_s=%llu result=%s",
                                address.c_str(), static_cast<unsigned long long>(bytes),
                                static_cast<unsigned long long>(elapsed), static_cast<unsigned long long>(rate),
                                test.error ? test.error : "complete");
                status->setText(test.error ? test.error : "Average: " + volume(rate) + "/s");
            } else {
                const auto now = monotonic_ms();
                if (now < next_update)
                    return;
                next_update = now + 250;
                const auto bytes = test.received.load();
                if (bytes != displayed_bytes) {
                    displayed_bytes = bytes;
                    status->setText(volume(bytes) + " / " + volume(LanTest::target_bytes));
                }
            }
        }

    private:
        App &app;
        const std::string address;
        LanTest test;
        brls::Label *status = nullptr;
        uint64_t displayed_bytes = 0;
        uint64_t next_update = 0;
        bool reported = false;
    };

    class MaintenanceActivity : public brls::Activity
    {
    public:
        explicit MaintenanceActivity(App &app) : app(app) {}

        brls::View *createContentView() override
        {
            auto *content = new brls::Box(brls::Axis::COLUMN);
            add_option(content, "Clear image cache", [this] {
                brls::Application::pushActivity(new ClearImageCacheActivity(app.artwork));
            });
            add_option(content, "LAN TCP speed test", [this] {
                char address[16]{};
                if (switch_keyboard("PC IPv4 address", "", address, sizeof address) && address[0])
                    brls::Application::pushActivity(new LanTestActivity(app, address));
            });
            add_option(content, "Reset to default", [this] {
                brls::Application::pushActivity(new ResetSettingsActivity(app));
            });
            return new OptionsOverlay("Maintenance", content, "Select");
        }

        void onContentAvailable() override { back(*this, "maintenance"); }

    private:
        App &app;
    };

    class OptionsActivity : public brls::Activity
    {
    public:
        OptionsActivity(App &app, std::function<void()> apply)
            : app(app), initial_catalog_options(app.catalog_view.options), apply(std::move(apply)) {}

        brls::View *createContentView() override
        {
            auto *content = new brls::Box(brls::Axis::COLUMN);
            add_option(content, "Catalog", [this] {
                brls::Application::pushActivity(new CatalogOptionsActivity(app));
            });
            add_option(content, "BitTorrent", [this] {
                brls::Application::pushActivity(new DownloadOptionsActivity(app));
            });
            add_option(content, "Maintenance", [this] {
                brls::Application::pushActivity(new MaintenanceActivity(app));
            });
            add_option(content, "About", open_about);
            return new OptionsOverlay("Settings", content, "Open", true);
        }

        void onContentAvailable() override
        {
            registerAction("Back", brls::BUTTON_B, [this](brls::View *) {
                close_screen("settings", app.catalog_view.options == initial_catalog_options
                    ? std::function<void()>() : apply);
                return true;
            }, true, brls::SOUND_BACK);
        }

    private:
        App &app;
        const CatalogOptions initial_catalog_options;
        std::function<void()> apply;
    };

    void open_options(App &app, std::function<void()> on_return)
    {
        brls::Application::pushActivity(new OptionsActivity(app, std::move(on_return)));
    }

    void refresh_catalog_options(App &app)
    {
        if (app.catalog_options)
            app.catalog_options->refresh();
    }

    void refresh_lan_test(App &app)
    {
        if (app.lan_test)
            app.lan_test->refresh();
    }
} // namespace ui
