#include "screens.hpp"
#include "widgets.hpp"
#include "diagnostics/diagnostics.hpp"

#include <algorithm>
#include <cinttypes>
#include <switch.h>
#include <unordered_set>
#include <utility>

extern "C"
{
#include "platform/runtime.h"
}

namespace ui
{
    const char *catalog_filter_name(CatalogOptions::Filter filter)
    {
        switch (filter)
        {
        case CatalogOptions::Filter::Downloaded: return "Downloaded";
        case CatalogOptions::Filter::Favorites: return "Favorites";
        case CatalogOptions::Filter::All: return "All games";
        }
        return "All games";
    }

    CatalogOptions::Filter next_catalog_filter(CatalogOptions::Filter filter)
    {
        switch (filter)
        {
        case CatalogOptions::Filter::All: return CatalogOptions::Filter::Downloaded;
        case CatalogOptions::Filter::Downloaded: return CatalogOptions::Filter::Favorites;
        case CatalogOptions::Filter::Favorites: return CatalogOptions::Filter::All;
        }
        return CatalogOptions::Filter::All;
    }

    class CatalogTile : public brls::Box
    {
    public:
        CatalogTile(ArtworkLoader &loader, std::function<void()> open) : brls::Box(brls::Axis::COLUMN)
        {
            setCornerRadius(8);
            setHighlightCornerRadius(8);
            setHeight(216);
            setWidthPercentage(32);
            image = new ArtworkView(loader, ArtworkLoader::Size::Thumbnail);
            image->setGrow(1);
            addView(image);
            registerAction("Open", brls::BUTTON_A, [open = std::move(open)](brls::View *)
                           {
            open();
            return true; }, true, brls::SOUND_CLICK);
        }

        void display(const Game *game)
        {
            image->showImage(game ? game->poster : "");
            setFocusable(game != nullptr);
            setVisibility(game ? brls::Visibility::VISIBLE : brls::Visibility::INVISIBLE);
        }

        void set_download_status(std::optional<DownloadQueue::Status> status)
        {
            download_status = status;
        }

        void draw(NVGcontext *vg, float x, float y, float width, float height,
                  brls::Style style, brls::FrameContext *ctx) override
        {
            brls::Box::draw(vg, x, y, width, height, style, ctx);
            if (!download_status)
                return;

            const float center_x = x + width - 22;
            const float center_y = y + 22;
            const bool complete = *download_status == DownloadQueue::Status::Complete;
            nvgBeginPath(vg);
            nvgCircle(vg, center_x, center_y, 14);
            nvgFillColor(vg, a(nvgRGBA(22, 24, 28, 230)));
            nvgFill(vg);

            nvgBeginPath(vg);
            if (complete)
            {
                nvgMoveTo(vg, center_x - 6, center_y);
                nvgLineTo(vg, center_x - 2, center_y + 4);
                nvgLineTo(vg, center_x + 6, center_y - 5);
            }
            else
            {
                nvgMoveTo(vg, center_x, center_y - 6);
                nvgLineTo(vg, center_x, center_y + 5);
                nvgMoveTo(vg, center_x - 5, center_y);
                nvgLineTo(vg, center_x, center_y + 5);
                nvgLineTo(vg, center_x + 5, center_y);
            }
            nvgStrokeColor(vg, a(complete ? nvgRGB(120, 235, 192) : nvgRGB(245, 245, 245)));
            nvgStrokeWidth(vg, 2);
            nvgLineCap(vg, NVG_ROUND);
            nvgLineJoin(vg, NVG_ROUND);
            nvgStroke(vg);
        }

    private:
        ArtworkView *image;
        std::optional<DownloadQueue::Status> download_status;
    };

    class CatalogGridScroll : public brls::ScrollingFrame
    {
    public:
        explicit CatalogGridScroll(brls::Box *grid) : grid(grid)
        {
            setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
            setContentView(grid);
        }

        void draw(NVGcontext *vg, float x, float y, float width, float height,
                  brls::Style style, brls::FrameContext *ctx) override
        {
            // The detached grid needs the final viewport position after Yoga lays out its ancestors.
            grid->setDetachedPosition(x, y);
            if (width != grid_width)
            {
                grid_width = width;
                grid->setWidth(width);
            }
            brls::ScrollingFrame::draw(vg, x, y, width, height, style, ctx);
        }

        void reset()
        {
            willAppear(true);
            grid->setTranslationY(0);
        }

    private:
        brls::Box *grid;
        float grid_width = 0;
    };

    class CatalogActivity : public brls::Activity
    {
    public:
        explicit CatalogActivity(App &app)
            : app(app), active_settings(source_settings()), remote(active_settings.url),
              query(app.catalog_view.query) {}

        ~CatalogActivity() override
        {
            load_cancelled.store(true, std::memory_order_relaxed);
            worker_join(load_worker);
            if (focus_subscription)
                brls::Application::getGlobalFocusChangeEvent()->unsubscribe(*focus_subscription);
        }

        void poll_load()
        {
            if (std::exchange(startup_sound_pending, false))
                brls::Application::getAudioPlayer()->play(brls::SOUND_HONK);
            const auto now = monotonic_ms();
            const auto &settings = source_settings();
            if (!sync_catalog_source(settings))
                return;
            if (load_worker && worker_done(load_worker))
            {
                worker_join(load_worker);
                load_worker = nullptr;
                last_catalog_check = loaded_cache ? 0 : now;
                auto &update = app.catalog_update;
                update.checking = false;
                if (settings.enabled())
                {
                    update.version = remote.current_version();
                    update.updated_at = remote.last_updated();
                    if (!loaded_cache)
                        record_catalog_check(loaded_source.status);
                }
                diagnostics_log("catalog: load_ms=%" PRIu64 " status=%d", now - load_started,
                                static_cast<int>(loaded_source.status));
                if (loaded_source.status == CatalogLoad::Ready)
                    pending_catalog = std::move(loaded_catalog);
                loaded_catalog = Catalog{};
                if (loaded_source.status == CatalogLoad::Ready
                    || (!pending_catalog && (replacing_catalog || source.status != CatalogLoad::Ready)))
                    pending_source = std::move(loaded_source);
            }
            // Apply the result when changing catalog focus will not affect another screen.
            if (pending_source && has_catalog_focus())
            {
                const bool was_ready = source.status == CatalogLoad::Ready;
                source = std::move(*pending_source);
                pending_source.reset();
                if (pending_catalog)
                {
                    app.catalog = std::move(*pending_catalog);
                    pending_catalog.reset();
                }
                else if (replacing_catalog)
                    app.catalog = Catalog{};
                replacing_catalog = false;
                const auto page_started = monotonic_ms();
                filter(true, true);
                diagnostics_log("catalog: page_ms=%" PRIu64, monotonic_ms() - page_started);
                startup_sound_pending = !was_ready && source.status == CatalogLoad::Ready;
            }
            const bool due = settings.enabled()
                && (!last_catalog_check || now - last_catalog_check >= uint64_t{settings.refresh_seconds} * 1000);
            if (load_worker || (!load_requested && !due && !app.catalog_refresh_requested))
                return;
            load_requested = false;
            app.catalog_refresh_requested = false;
            load_started = now;
            load_worker = worker_start(load_catalog, this);
            app.catalog_update.checking = load_worker && settings.enabled();
            if (!load_worker)
            {
                last_catalog_check = now;
                if (settings.enabled())
                    record_catalog_check(CatalogLoad::WorkerError);
                if (!pending_catalog && (replacing_catalog || source.status != CatalogLoad::Ready))
                    pending_source = CatalogSource{{}, CatalogLoad::WorkerError};
            }
        }

        void refresh_storage()
        {
            const auto now = monotonic_ms();
            if (now < next_storage_refresh)
                return;
            next_storage_refresh = now + 5000;
            const auto free_space = [](FsFileSystem *fs) -> std::string {
                s64 free = 0;
                if (!fs || R_FAILED(fsFsGetFreeSpace(fs, "/", &free)) || free < 0)
                    return "—";
                return volume(free);
            };

            auto text = "Free · SD " + free_space(fsdevGetDeviceFileSystem("sdmc")) + " · NAND ";
            FsFileSystem nand{};
            if (R_SUCCEEDED(fsOpenContentStorageFileSystem(&nand, FsContentStorageId_User)))
            {
                text += free_space(&nand);
                fsFsClose(&nand);
            }
            else
                text += "—";
            if (storage->getFullText() != text)
                storage->setText(std::move(text));
        }

        void download_queue_changed()
        {
            if (app.catalog_view.options.filter == CatalogOptions::Filter::Downloaded)
                download_filter_dirty = completed_sources() != downloaded_sources;
            refresh_download_status();
            refresh_selection();
        }

        void sync_download_filter()
        {
            if (download_filter_dirty && has_catalog_focus())
                filter();
        }

        void refresh_download_status()
        {
            const size_t start = page * page_size;
            const size_t visible = std::min(page_size, matches.size() - start);
            for (size_t i = 0; i < visible; ++i)
            {
                const auto &game = app.catalog.games()[matches[start + i]];
                tiles[i]->set_download_status(app.queue.status_for_source(game.magnet));
            }
        }

        brls::View *createContentView() override
        {
            auto *content = new brls::Box(brls::Axis::COLUMN);
            heading = label("", 19, true);
            heading->setMargins(4, 0, 8, 0);
            content->addView(heading);
            diagnostic = label("", 18);
            diagnostic->setHorizontalAlign(brls::HorizontalAlign::LEFT);
            content->addView(diagnostic);
            auto *grid = new brls::Box(brls::Axis::COLUMN);
            grid->setPadding(6, 6, 6, 6);
            for (size_t row = 0; row < grid_rows; ++row)
            {
                auto *line = new brls::Box(brls::Axis::ROW);
                line->setJustifyContent(brls::JustifyContent::CENTER);
                line->setMarginBottom(8);
                rows.push_back(line);
                for (size_t col = 0; col < columns; ++col)
                {
                    size_t index = row * columns + col;
                    auto *tile = new CatalogTile(app.artwork, [this, index]
                                                 { open(index); });
                    if (col + 1 < columns)
                        tile->setMarginRight(12);
                    line->addView(tile);
                    tiles.push_back(tile);
                }
                grid->addView(line);
            }
            scroll = new CatalogGridScroll(grid);
            scroll->setGrow(1);
            content->addView(scroll);
            selection = new brls::Box(brls::Axis::ROW);
            selection->setAlignItems(brls::AlignItems::CENTER);
            selection->setPadding(0, 12, 0, 12);
            selection->setMarginTop(8);
            selection->setHeight(38);
            selection->setCornerRadius(6);
            selection->setBackgroundColor(nvgRGBA(127, 127, 127, 24));
            selected_title = label("", 19, true);
            selected_title->setAutoAnimate(false);
            selected_title->setWidth(0);
            selected_title->setGrow(1);
            selected_title->setShrink(1);
            selected_meta = label("", 16, true);
            selected_meta->setMarginLeft(12);
            selected_meta->setShrink(0);
            selection->addView(selected_title);
            selection->addView(selected_meta);
            content->addView(selection);
            auto *header_info = new brls::Box(brls::Axis::ROW);
            header_info->setAlignItems(brls::AlignItems::CENTER);
            header_info->setMarginLeft(16);
            filter_summary = label("", 14, true);
            filter_summary->setMarginRight(16);
            header_info->addView(filter_summary);
            storage = label("", 14, true);
            storage->setHorizontalAlign(brls::HorizontalAlign::RIGHT);
            header_info->addView(storage);
            auto *view = frame("nxtor", content, {}, 14, &help, 30, 36, "For the community, with love", header_info);
            refresh();
            return view;
        }

        void onContentAvailable() override
        {
            focus_subscription = brls::Application::getGlobalFocusChangeEvent()->subscribe(
                [this](auto *) { refresh_selection(); });
            registerExitAction();
            registerAction("Search / Retry", brls::BUTTON_X, [this](brls::View *) {
                if (source.status == CatalogLoad::Loading || source.status == CatalogLoad::InvalidSettings)
                    return false;
                search();
                return true;
            });
            registerAction("Downloads", brls::BUTTON_Y, [this](brls::View *)
                           { open_downloads(app); return true; });
            registerAction("Filter", brls::BUTTON_LT, [this](brls::View *) {
                if (source.status != CatalogLoad::Ready)
                    return false;
                auto &mode = app.catalog_view.options.filter;
                mode = next_catalog_filter(mode);
                app.settings_changed();
                filter();
                return true;
            });
            registerAction("Settings", brls::BUTTON_BACK, [this](brls::View *)
                           {
                open_options(app, [this] { filter(); });
                return true;
            });
            registerAction("Clear search", brls::BUTTON_B, [this](brls::View *)
                           {
                if (query.empty() || source.status == CatalogLoad::Loading)
                    return false;
                query.clear();
                filter();
                return true;
            }, true, brls::SOUND_BACK);
            registerAction("Previous page", brls::BUTTON_LB, [this](brls::View *)
                           { return turn(-1); });
            registerAction("Next page", brls::BUTTON_RB, [this](brls::View *)
                           { return turn(1); });
        }

    private:
        const RemoteCatalogSettings &source_settings() const
        {
            static const RemoteCatalogSettings local_settings;
            return app.local_catalog_present ? local_settings : app.remote_catalog_settings;
        }

        bool sync_catalog_source(const RemoteCatalogSettings &settings)
        {
            if (settings.url == active_settings.url && settings.valid == active_settings.valid
                && !load_cancelled.load(std::memory_order_relaxed))
                return true;

            // The worker owns the old source until it stops. Discard its result on a URL change.
            if (load_worker && !worker_done(load_worker))
            {
                load_cancelled.store(true, std::memory_order_relaxed);
                return false;
            }
            worker_join(load_worker);
            load_worker = nullptr;
            load_cancelled.store(false, std::memory_order_relaxed);
            active_settings = settings;
            remote = RemoteCatalog(settings.url);
            checked_cache = false;
            last_catalog_check = 0;
            loaded_catalog = Catalog{};
            pending_catalog.reset();
            pending_source.reset();
            app.catalog_update = CatalogUpdateStatus{};
            load_requested = true;
            replacing_catalog = true;
            return true;
        }

        void record_catalog_check(CatalogLoad result)
        {
            app.catalog_update.checked_at = std::time(nullptr);
            app.catalog_update.result = result;
        }

        static void load_catalog(void *context)
        {
            auto &screen = *static_cast<CatalogActivity *>(context);
            auto &catalog = screen.loaded_catalog;
            const auto &settings = screen.active_settings;
            screen.loaded_cache = false;
            if (!settings.valid)
                screen.loaded_source = {"settings.json", CatalogLoad::InvalidSettings};
            else if (settings.url.empty())
                screen.loaded_source = catalog.load_from_sd(screen.app.directory, screen.load_cancelled);
            else
            {
                if (!std::exchange(screen.checked_cache, true))
                    screen.loaded_cache = screen.remote.load_cache(catalog, screen.load_cancelled);
                const auto status = screen.loaded_cache ? CatalogLoad::Ready
                    : screen.remote.refresh(catalog, screen.app.networking, screen.load_cancelled);
                screen.loaded_source = {"settings.json", status};
            }
        }

        bool has_catalog_focus()
        {
            for (auto *view = brls::Application::getCurrentFocus(); view; view = view->getParent())
                if (view == getContentView())
                    return true;
            return false;
        }

        void refresh_selection()
        {
            const auto focus = brls::Application::getCurrentFocus();
            const auto found = std::find(tiles.begin(), tiles.end(), focus);
            if (found != tiles.end())
                selected_tile = static_cast<size_t>(found - tiles.begin());
            const size_t start = page * page_size;
            const size_t visible = std::min(page_size, matches.size() - start);
            selection->setVisibility(visible ? brls::Visibility::VISIBLE : brls::Visibility::GONE);
            if (!visible)
                return;
            const auto &game = app.catalog.games()[matches[start + std::min(selected_tile, visible - 1)]];
            std::string meta = game.size ? volume(game.size) : "";
            const auto append = [&meta](const std::string &text) {
                if (!meta.empty())
                    meta += "   ·   ";
                meta += text;
            };
            if (app.catalog_view.favorites.count(game.favorite_id))
                append("★ Favorite");
            if (const auto state = app.queue.status_for_source(game.magnet))
                append(state_name(*state));
            if (selected_title->getFullText() != game.title)
                selected_title->setText(game.title);
            if (selected_meta->getFullText() != meta)
                selected_meta->setText(meta);
        }

        size_t page_count() const { return std::max<size_t>(1, (matches.size() + page_size - 1) / page_size); }

        void search()
        {
            if (source.status != CatalogLoad::Ready)
            {
                app.local_catalog_present = Catalog::has_local_file(app.directory);
                source.status = CatalogLoad::Loading;
                load_requested = !load_worker;
                refresh();
                return;
            }
            char input[256];
            if (switch_keyboard("Game title", query.c_str(), input, sizeof input))
            {
                query = input;
                filter();
            }
        }

        std::unordered_set<std::string> completed_sources() const
        {
            std::unordered_set<std::string> completed;
            for (const auto &item : app.queue.items())
                if (item.state == DownloadQueue::Status::Complete && !item.source.empty())
                    completed.insert(item.source);
            return completed;
        }

        void filter(bool focus = true, bool restore = false)
        {
            if (source.status == CatalogLoad::Loading)
                return;
            matches = app.catalog.search(query);
            const auto &options = app.catalog_view.options;
            const auto &games = app.catalog.games();
            if (options.filter == CatalogOptions::Filter::Downloaded)
            {
                downloaded_sources = completed_sources();
                matches.erase(std::remove_if(matches.begin(), matches.end(), [&](size_t index) {
                    return downloaded_sources.count(games[index].magnet) == 0;
                }), matches.end());
            }
            else if (options.filter == CatalogOptions::Filter::Favorites)
            {
                const auto &favorites = app.catalog_view.favorites;
                matches.erase(std::remove_if(matches.begin(), matches.end(), [&](size_t index) {
                    return favorites.count(games[index].favorite_id) == 0;
                }), matches.end());
            }
            download_filter_dirty = false;

            using Sort = CatalogOptions::Sort;
            if (options.sort == Sort::Catalog)
            {
                if (options.descending)
                    std::reverse(matches.begin(), matches.end());
            }
            else
            {
                const auto before = [&](const auto &a, const auto &b) {
                    return options.descending ? b < a : a < b;
                };
                std::stable_sort(matches.begin(), matches.end(), [&](size_t left, size_t right) {
                    const auto &a = games[left];
                    const auto &b = games[right];
                    if (options.sort == Sort::Title)
                        return before(a.search_title, b.search_title);
                    if (options.sort == Sort::Size)
                        return !a.size || !b.size ? a.size > b.size : before(a.size, b.size);
                    return a.published <= 0 || b.published <= 0 ? a.published > b.published
                                                                : before(a.published, b.published);
                });
            }
            page = restore ? std::min(app.catalog_view.page, page_count() - 1) : 0;
            if (source.status == CatalogLoad::Ready)
                app.catalog_view.page = page;
            refresh();
            if (focus)
                focus_page_start();
        }

        bool turn(int direction)
        {
            if ((direction < 0 && page == 0) || (direction > 0 && page + 1 >= page_count()))
                return false;
            page = direction < 0 ? page - 1 : page + 1;
            app.catalog_view.page = page;
            refresh();
            focus_page_start();
            return true;
        }

        void focus_page_start()
        {
            scroll->reset();
            brls::Application::giveFocus(matches.empty() ? static_cast<brls::View *>(heading)
                                                         : tiles.front());
        }

        void open(size_t index)
        {
            size_t selected = page * page_size + index;
            if (selected < matches.size())
            {
                diagnostics_log("ui: open game catalog_index=%zu", matches[selected]);
                open_game(app, app.catalog.games()[matches[selected]], [this] {
                    if (app.catalog_view.options.filter == CatalogOptions::Filter::Favorites)
                        filter(true, true);
                });
            }
        }

        void refresh()
        {
            const bool loading = source.status == CatalogLoad::Loading;
            const auto pages = page_count();
            if (!loading)
                diagnostics_log("catalog: load_status=%d page=%zu/%zu matches=%zu",
                                static_cast<int>(source.status), page + 1, pages, matches.size());
            const bool loaded = source.status == CatalogLoad::Ready;
            std::string summary;
            if (loaded)
            {
                summary = std::string(catalog_filter_name(app.catalog_view.options.filter))
                          + " · " + std::to_string(matches.size());
                if (!matches.empty())
                    summary += " · Page " + std::to_string(page + 1) + " / " + std::to_string(pages);
            }
            filter_summary->setText(summary);
            filter_summary->setVisibility(loaded ? brls::Visibility::VISIBLE : brls::Visibility::GONE);
            heading->setVisibility(!loaded || matches.empty() || !query.empty()
                                       ? brls::Visibility::VISIBLE : brls::Visibility::GONE);
            heading->setFocusable(matches.empty());
            Hints controls;
            if (!matches.empty())
                controls = {{"A", "Open"}, {"↑ / ↓", "Scroll"}};
            if (!loading && source.status != CatalogLoad::InvalidSettings)
                controls.emplace_back("X", loaded ? "Search" : "Retry");
            if (!loading && !query.empty())
                controls.emplace_back("B", "Clear Search");
            controls.emplace_back("Y", "Downloads");
            if (loaded)
                controls.emplace_back("ZL", "Filter");
            if (pages > 1)
                controls.emplace_back("L / R", "Pages");
            controls.emplace_back("−", "Settings");
            controls.emplace_back("+", "Exit");
            set_hints(*help, std::move(controls));
            diagnostic->setVisibility(loaded || loading ? brls::Visibility::GONE : brls::Visibility::VISIBLE);
            if (loading)
                heading->setText("Loading catalog…");
            else if (!loaded)
                showCatalogError();
            else if (matches.empty())
                heading->setText(!query.empty() ? "No results for “" + query + "”"
                                 : app.catalog_view.options.filter == CatalogOptions::Filter::Favorites ? "No favorite games"
                                 : app.catalog_view.options.filter == CatalogOptions::Filter::Downloaded ? "No downloaded games"
                                                                                                         : "The catalog is empty");
            else if (!query.empty())
                heading->setText("Search: " + query);
            size_t start = page * page_size;
            size_t visible = std::min(page_size, matches.size() - start);
            for (size_t i = 0; i < page_size; ++i)
            {
                tiles[i]->display(i < visible ? &app.catalog.games()[matches[start + i]] : nullptr);
                if (i >= visible)
                    continue;
                tiles[i]->setCustomNavigationRoute(brls::FocusDirection::UP, i < columns
                    ? tiles[i] : tiles[i - columns]);
                const size_t next_row = (i / columns + 1) * columns;
                tiles[i]->setCustomNavigationRoute(brls::FocusDirection::DOWN, next_row < visible
                    ? tiles[std::min(i + columns, visible - 1)] : tiles[i]);
            }
            for (size_t row = 0; row < rows.size(); ++row)
                rows[row]->setVisibility(row * columns < visible ? brls::Visibility::VISIBLE
                                                                : brls::Visibility::GONE);
            refresh_download_status();
            refresh_selection();
        }

        void showCatalogError()
        {
            switch (source.status)
            {
            case CatalogLoad::Missing:
                heading->setText("No catalog loaded");
                diagnostic->setText("Enter a URL in Settings → Catalog, or copy nxtor.json to /switch/nxtor/ and press X.");
                return;
            case CatalogLoad::OpenError:
                heading->setText("Could not open the catalog");
                break;
            case CatalogLoad::ReadError:
                heading->setText("Could not read the catalog");
                break;
            case CatalogLoad::Empty:
                heading->setText("The catalog file is empty");
                break;
            case CatalogLoad::TooLarge:
                heading->setText("The catalog exceeds 32 MiB");
                break;
            case CatalogLoad::InvalidJson:
                heading->setText(active_settings.url.empty()
                    ? "Expected a valid JSON catalog"
                    : "Expected a JSON catalog with a positive version and a games array");
                break;
            case CatalogLoad::WorkerError:
                heading->setText("Could not start loading the catalog");
                diagnostic->setText("Press X to retry.");
                return;
            case CatalogLoad::InvalidSettings:
                heading->setText("Invalid catalog settings");
                diagnostic->setText("Open Settings → Catalog to check the URL and refresh interval.");
                return;
            case CatalogLoad::NetworkError:
                heading->setText("Could not download the catalog");
                diagnostic->setText("Check the network and the URL in Settings → Catalog. Press X to retry.");
                return;
            case CatalogLoad::CacheError:
                heading->setText("Could not save the catalog to the microSD card");
                diagnostic->setText("Check the available space and press X to retry.");
                return;
            case CatalogLoad::Ready:
            case CatalogLoad::Loading:
            case CatalogLoad::Cancelled:
            case CatalogLoad::Unchanged:
                return;
            }
            diagnostic->setText(source.path + "\nPress X to retry.");
        }

        static constexpr size_t columns = 3, grid_rows = 20, page_size = columns * grid_rows;
        App &app;
        RemoteCatalogSettings active_settings;
        RemoteCatalog remote;
        CatalogSource source{{}, CatalogLoad::Loading};
        Catalog loaded_catalog;
        CatalogSource loaded_source{};
        std::optional<Catalog> pending_catalog;
        std::optional<CatalogSource> pending_source;
        Worker *load_worker = nullptr;
        std::atomic_bool load_cancelled{false};
        uint64_t load_started = 0;
        uint64_t last_catalog_check = 0;
        bool load_requested = true, replacing_catalog = false;
        bool checked_cache = false, loaded_cache = false;
        bool startup_sound_pending = false;
        brls::Label *storage = nullptr;
        brls::Label *filter_summary = nullptr, *selected_title = nullptr, *selected_meta = nullptr;
        brls::Box *selection = nullptr;
        std::optional<brls::GenericEvent::Subscription> focus_subscription;
        size_t selected_tile = 0;
        uint64_t next_storage_refresh = 0;
        size_t page = 0;
        std::string &query;
        std::vector<size_t> matches;
        std::unordered_set<std::string> downloaded_sources;
        bool download_filter_dirty = false;
        std::vector<brls::Box *> rows;
        std::vector<CatalogTile *> tiles;
        brls::Label *heading = nullptr, *diagnostic = nullptr;
        ControlHints *help = nullptr;
        CatalogGridScroll *scroll = nullptr;
    };

    bool is_catalog_tile(brls::View *view)
    {
        return dynamic_cast<CatalogTile *>(view) != nullptr;
    }

    CatalogActivity *open_catalog(App &app)
    {
        auto *catalog = new CatalogActivity(app);
        brls::Application::pushActivity(catalog);
        return catalog;
    }

    void catalog_queue_changed(CatalogActivity &catalog)
    {
        catalog.download_queue_changed();
    }

    void refresh_catalog(CatalogActivity &catalog)
    {
        catalog.poll_load();
        catalog.sync_download_filter();
        catalog.refresh_storage();
    }
} // namespace ui
