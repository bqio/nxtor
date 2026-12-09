#include "screens.hpp"
#include "widgets.hpp"
#include "diagnostics/diagnostics.hpp"
#include "platform/benchmark.hpp"
#include "platform/reset.hpp"

#include <borealis/platforms/switch/switch_font.hpp>
#include <curl/curl.h>
#include <switch.h>

#include <algorithm>
#include <cinttypes>
#include <cstdlib>
#include <optional>
#include <string_view>
#include <utility>

extern "C"
{
#include "platform/runtime.h"
}

void brls::SwitchFontLoader::loadFonts()
{
    loadFontFromFile(brls::FONT_REGULAR, "romfs:/inter/Inter-Switch.ttf");
    PlFontData symbols{};
    if (R_SUCCEEDED(plGetSharedFontByType(&symbols, PlSharedFontType_NintendoExt)))
        brls::Application::loadFontFromMemory(brls::FONT_SWITCH_ICONS, symbols.address, symbols.size, false);
    loadMaterialFromResources();
}

namespace
{
    Result network_result;
    Result romfs_result;
    Result fonts_result;

    class TouchInput
    {
    public:
        void poll()
        {
            if (tapped_tile != brls::Application::getCurrentFocus())
                tapped_tile = nullptr;
            HidTouchScreenState state{};
            if (hidGetTouchScreenStates(&state, 1) != 1 || last_sample == state.sampling_number)
                return;
            last_sample = state.sampling_number;
            auto *root = active_root();
            if (state.count == 0)
            {
                if (start_root && start_root == root && !moved)
                    tap(root, last_x, last_y);
                start_root = nullptr;
                wait_for_release = false;
                return;
            }
            if (state.count != 1 || !root || (start_root && start_root != root))
            {
                start_root = nullptr;
                wait_for_release = true;
                return;
            }
            if (wait_for_release)
                return;

            const auto &finger = state.touches[0];
            const bool ended = finger.attributes & HidTouchAttribute_End;
            last_x = finger.x * brls::Application::contentWidth / 1280.0f;
            last_y = finger.y * brls::Application::contentHeight / 720.0f;
            if (!start_root)
            {
                if (ended)
                    return;
                start_root = root;
                start_x = last_x;
                start_y = scroll_y = last_y;
                moved = false;
                dragging = false;
                scroll_frame = static_cast<brls::ScrollingFrame *>(find_at(root, start_x, start_y, [](brls::View *view) {
                    return dynamic_cast<brls::ScrollingFrame *>(view) != nullptr;
                }));
            }
            moved = moved || std::abs(last_x - start_x) > 14 || std::abs(last_y - start_y) > 14;
            constexpr float drag_threshold = 8;
            const float displacement = last_y - start_y;
            if (scroll_frame && !dragging && std::abs(displacement) >= drag_threshold
                && std::abs(displacement) >= std::abs(last_x - start_x))
            {
                dragging = true;
                moved = true;
                tapped_tile = nullptr;
                scroll_y = start_y + (displacement > 0 ? drag_threshold : -drag_threshold);
            }
            if (dragging && last_y != scroll_y)
            {
                scroll_frame->scrollBy(scroll_y - last_y);
                scroll_y = last_y;
            }
            if (ended)
            {
                if (!moved)
                    tap(root, last_x, last_y);
                start_root = nullptr;
                wait_for_release = true;
            }
        }

    private:
        static brls::View *active_root()
        {
            auto *view = brls::Application::getCurrentFocus();
            while (view && view->getParent())
                view = view->getParent();
            return view && !view->isHidden() && view->getAlpha() >= 1.0f ? view : nullptr;
        }

        template<class Matches>
        static brls::View *find_at(brls::View *view, float x, float y, const Matches &matches)
        {
            if (view->isHidden() || x < view->getX() || y < view->getY()
                || x >= view->getX() + view->getWidth() || y >= view->getY() + view->getHeight())
                return nullptr;
            if (auto *box = dynamic_cast<brls::Box *>(view))
            {
                const auto &children = box->getChildren();
                for (auto it = children.rbegin(); it != children.rend(); ++it)
                    if (auto *hit = find_at(*it, x, y, matches))
                        return hit;
            }
            return matches(view) ? view : nullptr;
        }

        void tap(brls::View *root, float x, float y)
        {
            auto *previous_tile = std::exchange(tapped_tile, nullptr);
            auto *hint_view = find_at(root, x, y, [](brls::View *view) {
                return ui::control_hints(view) != nullptr;
            });
            if (auto *hints = ui::control_hints(hint_view))
            {
                ui::tap_hints(*hints, x);
                return;
            }
            auto *target = find_at(root, x, y, [](brls::View *view) {
                return view->isFocusable() && std::any_of(view->getActions().begin(), view->getActions().end(),
                    [](const auto &action) { return action.button == brls::BUTTON_A && action.available; });
            });
            if (target)
            {
                if (ui::is_catalog_tile(target)
                    && (previous_tile != target || brls::Application::getCurrentFocus() != target))
                {
                    tapped_tile = target;
                    brls::Application::giveFocus(target);
                    return;
                }
                brls::Application::giveFocus(target);
                brls::Application::onControllerButtonPressed(brls::BUTTON_A, false);
            }
        }

        std::optional<uint64_t> last_sample;
        brls::View *start_root = nullptr;
        brls::View *tapped_tile = nullptr;
        brls::ScrollingFrame *scroll_frame = nullptr;
        float start_x = 0, start_y = 0, last_x = 0, last_y = 0, scroll_y = 0;
        bool wait_for_release = false, moved = false, dragging = false;
    };
} // namespace

extern "C" void userAppInit()
{
    romfs_result = romfsInit();
    fonts_result = plInitialize(PlServiceType_User);
    SocketInitConfig sockets = *socketGetDefaultInitConfig();
    // Peer polling can occupy several BSD sessions while artwork also needs sockets.
    sockets.num_bsd_sessions = 12;
    network_result = socketInitialize(&sockets);
    if (R_FAILED(network_result))
        network_result = socketInitializeDefault();
    setsysInitialize();
    setInitialize();
}

extern "C" void userAppExit()
{
    setExit();
    setsysExit();
    if (R_SUCCEEDED(fonts_result))
        plExit();
    if (R_SUCCEEDED(network_result))
        socketExit();
    if (R_SUCCEEDED(romfs_result))
        romfsExit();
}

int main(int argc, char **argv)
{
    const auto startup_started = monotonic_ms();
    diagnostics_init();
    if (argc >= 3 && std::string_view(argv[1]) == "--benchmark")
    {
        const int result = R_SUCCEEDED(network_result) ? run_benchmark(argv[2]) : EXIT_FAILURE;
        diagnostics_shutdown();
        return result;
    }
    u64 total_memory = 0;
    svcGetInfo(&total_memory, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    diagnostics_log("session start: applet_type=%d memory_limit_mib=%llu romfs=0x%08x socket=0x%08x",
                    static_cast<int>(appletGetAppletType()),
                    static_cast<unsigned long long>(total_memory / (1024 * 1024)),
                    romfs_result, network_result);
    const auto ui_started = monotonic_ms();
    if (R_FAILED(romfs_result) || !brls::Application::init())
    {
        diagnostics_log("startup: UI initialization failed");
        diagnostics_shutdown();
        return EXIT_FAILURE;
    }
    const auto ui_initialized = monotonic_ms();
    diagnostics_log("startup: creating window");
    const auto window_started = monotonic_ms();
    brls::Application::createWindow("nxtor");
    const auto window_created = monotonic_ms();
    hidInitializeTouchScreen();
    switch_progress_init();
    bool networking = R_SUCCEEDED(network_result) && curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    diagnostics_log("startup: window ready networking=%d", networking);
    const char *executable = argc > 0 ? argv[0] : nullptr;
    bool reset_requested = false;
    {
        const auto state_started = monotonic_ms();
        ui::App app(application_directory(executable), networking);
        app.load_settings();
        const auto state_loaded = monotonic_ms();
        auto *catalog = ui::open_catalog(app);
        const auto view_created = monotonic_ms();
        TouchInput touch;
        bool reported_storage_error = false;
        bool first_frame = true;
        while (brls::Application::mainLoop())
        {
            if (std::exchange(first_frame, false))
                diagnostics_log("startup: first_frame_ms=%" PRIu64 " ui_init_ms=%" PRIu64 " window_ms=%" PRIu64
                                " state_ms=%" PRIu64 " catalog_view_ms=%" PRIu64,
                                monotonic_ms() - startup_started, ui_initialized - ui_started, window_created - window_started,
                                state_loaded - state_started, view_created - state_loaded);
            touch.poll();
            if (app.reset_requested)
                continue;
            const auto queue_update = app.queue.tick();
            if (queue_update == DownloadQueue::Update::State)
            {
                ui::catalog_queue_changed(*catalog);
                ui::refresh_game_download(app);
            }
            if (queue_update != DownloadQueue::Update::None)
                ui::refresh_downloads(app);
            ui::refresh_catalog(*catalog);
            ui::refresh_catalog_options(app);
            ui::refresh_download_removal(app);
            ui::refresh_lan_test(app);
            if (const auto cleared = app.artwork.take_cache_clear_result())
                brls::Application::notify(*cleared ? "Image cache cleared" : "Could not clear image cache");
            if (const char *error = app.queue.take_delete_error())
            {
                diagnostics_log("queue: file cleanup failed");
                brls::Application::notify(error);
            }
            if (app.queue.storage_error() && !reported_storage_error)
            {
                diagnostics_log("queue: could not save state to microSD");
                brls::Application::notify("Could not save the download queue to microSD");
            }
            reported_storage_error = app.queue.storage_error();
        }
        reset_requested = app.reset_requested;
        if (!reset_requested && app.settings_dirty && !app.save_settings())
            diagnostics_log("settings: could not save settings.json at shutdown");
        if (!reset_requested && !app.catalog_view.save())
            diagnostics_log("catalog: could not save view state");
        diagnostics_log("shutdown: UI loop ended");
    }
    if (networking)
        curl_global_cleanup();
    diagnostics_log("session end");
    diagnostics_shutdown();
    if (reset_requested && !reset_application_data(executable))
    {
        ErrorSystemConfig error{};
        if (R_SUCCEEDED(errorSystemCreate(&error, "Could not reset all nxtor data on the microSD card.", nullptr)))
            errorSystemShow(&error);
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
