#include "screens.hpp"
#include "widgets.hpp"
#include "diagnostics/diagnostics.hpp"
#include "install/nsp.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <limits>
#include <strings.h>
#include <switch.h>

extern "C"
{
#include "bittorrent/bencode.h"
#include "platform/runtime.h"
#include "platform/storage.h"
}

namespace ui
{
    const char *state_name(DownloadQueue::Status status)
    {
        using Status = DownloadQueue::Status;
        switch (status)
        {
        case Status::Queued:
            return "Queued";
        case Status::Running:
            return "Downloading";
        case Status::Pausing:
            return "Pausing…";
        case Status::Paused:
            return "Paused";
        case Status::Complete:
            return "Completed";
        case Status::Failed:
            return "Error";
        }
        return "";
    }

    const char *stage_name(const char *phase)
    {
        return phase[0] ? phase : "Starting";
    }

    class RemoveDownloadActivity : public brls::Activity
    {
    public:
        RemoveDownloadActivity(App &app, size_t index) : app(app), index(index) {}

        ~RemoveDownloadActivity() override
        {
            stop_removal_preview();
            app.removal = nullptr;
        }

        brls::View *createContentView() override
        {
            app.removal = this;
            auto *overlay = new ModalOverlay();
            auto *panel = modal_panel(960, "Remove download?");

            auto *title = label(app.queue.items()[index].title, 23, true);
            title->setWidthPercentage(100);
            title->setAutoAnimate(false);
            panel->addView(title);
            confirmation_size = label("", 20, true);
            confirmation_size->setMarginTop(16);
            panel->addView(confirmation_size);
            confirmation_path = label("", 16);
            confirmation_path->setMarginTop(6);
            panel->addView(confirmation_path);

            auto *controls = new brls::Box(brls::Axis::ROW);
            controls->setMarginTop(24);
            cancel = button("Cancel", [this] { close(); }, brls::SOUND_BACK);
            auto *remove_only = button("Remove from queue", [this] { remove_selected(false); });
            remove_files = button("Remove and delete files", [this] { remove_selected(true); });
            add_controls(controls, {cancel, remove_only, remove_files});
            panel->addView(controls);
            overlay->addView(panel);
            overlay->hide([] {}, false, 0);
            refresh();
            return overlay;
        }

        void onContentAvailable() override
        {
            registerAction("Cancel", brls::BUTTON_B, [this](brls::View *) {
                close();
                return true;
            }, true, brls::SOUND_BACK);
        }

        void refresh()
        {
            if (closing)
                return;
            refresh_removal_preview(app.queue.items()[index]);
            tick_removal_preview();
        }

    private:
        void close()
        {
            closing = true;
            preview.cancelled.store(true);
            close_screen("remove-download");
        }

        void remove_selected(bool delete_files)
        {
            if (delete_files && !can_delete_files)
                return;
            closing = true;
            preview.cancelled.store(true);
            auto *queue = &app.queue;
            brls::Application::popActivity(brls::TransitionAnimation::FADE, [queue, index = index, delete_files] {
                if (!queue->remove(index, delete_files))
                    brls::Application::notify("Could not verify or delete the download files");
            });
        }

        struct RemovalPreview
        {
            std::string path;
            bool active = false, complete = false, measured = false;
            uint64_t bytes = 0;
            std::atomic<bool> cancelled{false};

            bool measure(const std::string &file, size_t depth = 0)
            {
                if (cancelled.load() || depth > 64)
                    return false;
                struct stat info{};
                if (storage_stat(file.c_str(), &info) != 0)
                    return depth == 0 && errno == ENOENT;
                if (S_ISREG(info.st_mode))
                {
                    if (info.st_size < 0 || static_cast<uint64_t>(info.st_size) > std::numeric_limits<uint64_t>::max() - bytes)
                        return false;
                    bytes += static_cast<uint64_t>(info.st_size);
                    return true;
                }
                if (!S_ISDIR(info.st_mode))
                    return false;
                std::unique_ptr<DIR, decltype(&closedir)> dir(opendir(file.c_str()), closedir);
                if (!dir)
                    return false;
                while (!cancelled.load())
                {
                    errno = 0;
                    const auto *entry = readdir(dir.get());
                    if (!entry)
                        return errno == 0;
                    const std::string name = entry->d_name;
                    if (name != "." && name != ".." && !measure(file + "/" + name, depth + 1))
                        return false;
                }
                return false;
            }

            static void run(void *context)
            {
                auto &preview = *static_cast<RemovalPreview *>(context);
                preview.measured = preview.measure(preview.path)
                                   && (preview.complete || preview.measure(preview.path + ".resume"));
            }
        };

        void tick_removal_preview()
        {
            if (!preview_worker || !worker_done(preview_worker))
                return;
            worker_join(preview_worker);
            preview_worker = nullptr;
            confirmation_size->setText(preview.measured
                ? "Files on microSD: " + volume(preview.bytes) + (preview.active ? " so far" : "")
                : "Could not measure the files on microSD");
        }

        void refresh_removal_preview(const DownloadQueue::Item &item)
        {
            if (preview_state == item.state)
                return;
            stop_removal_preview();
            preview_state = item.state;
            const bool complete = item.state == DownloadQueue::Status::Complete;
            std::unique_ptr<char, decltype(&std::free)> target(
                item.started ? switch_download_target(item.source.c_str(), item.destination.c_str(),
                                                     item.options, complete) : nullptr, std::free);
            can_delete_files = target != nullptr;
            if (target)
            {
                std::string path = target.get();
                const bool active = item.state == DownloadQueue::Status::Running
                                    || item.state == DownloadQueue::Status::Pausing;
                std::string text = "Files to delete:\n" + path;
                if (!complete)
                    text += "\n" + path + ".resume";
                if (active && path.size() >= 5)
                    text += "\nIf the download finishes before stopping:\n" + path.substr(0, path.size() - 5);
                confirmation_path->setText(text);
                preview.path = std::move(path);
                preview.complete = complete;
                preview.active = active;
                preview.bytes = 0;
                preview.measured = false;
                preview.cancelled.store(false);
                preview_worker = worker_start(RemovalPreview::run, &preview);
                confirmation_size->setText(preview_worker ? "Measuring files on microSD…"
                                                          : "Could not measure the files on microSD");
            }
            else
            {
                confirmation_size->setText("");
                confirmation_path->setText(item.started ? "Could not determine the path on microSD."
                                                        : "This download has not created any files.");
            }
            if (!can_delete_files && brls::Application::getCurrentFocus() == remove_files)
                brls::Application::giveFocus(cancel);
            remove_files->setState(can_delete_files ? brls::ButtonState::ENABLED : brls::ButtonState::DISABLED);
            remove_files->setActionAvailable(brls::BUTTON_A, can_delete_files);
        }

        void stop_removal_preview()
        {
            if (preview_worker)
            {
                preview.cancelled.store(true);
                worker_join(preview_worker);
                preview_worker = nullptr;
            }
        }

        App &app;
        const size_t index;
        bool closing = false;
        bool can_delete_files = false;
        std::optional<DownloadQueue::Status> preview_state;
        RemovalPreview preview;
        Worker *preview_worker = nullptr;
        brls::Label *confirmation_size = nullptr, *confirmation_path = nullptr;
        brls::Button *cancel = nullptr, *remove_files = nullptr;
    };

    class DownloadFilesActivity : public brls::Activity
    {
    public:
        explicit DownloadFilesActivity(const DownloadQueue::Item &item)
            : title(item.title), source(item.source), destination(item.destination), options(item.options),
              complete(item.state == DownloadQueue::Status::Complete) {}

        ~DownloadFilesActivity() override
        {
            cancel_installed_scan.store(true);
            worker_join(installed_worker);
            worker_join(worker);
        }

        brls::View *createContentView() override
        {
            auto *content = new brls::Box(brls::Axis::COLUMN);
            auto *header = new brls::Box(brls::Axis::ROW);
            header->setMarginBottom(8);
            auto *name = label(title, 22, true);
            name->setGrow(1);
            name->setShrink(1);
            name->setAutoAnimate(false);
            header->addView(name);
            pages = label("", 16, true);
            pages->setMarginLeft(16);
            pages->setShrink(0);
            header->addView(pages);
            content->addView(header);

            message = label("Reading torrent metadata…", 18, true);
            message->setFocusable(true);
            content->addView(message);
            const auto installed_color = brls::Application::getThemeVariant() == brls::ThemeVariant::DARK
                ? nvgRGB(108, 226, 146) : nvgRGB(19, 107, 53);
            for (auto &row : rows)
            {
                row.view = new brls::Box(brls::Axis::ROW);
                row.view->setAlignItems(brls::AlignItems::CENTER);
                row.view->setHeight(44);
                row.view->setShrink(0);
                row.view->setPadding(0, 12, 0, 12);
                row.view->setHighlightCornerRadius(6);
                row.view->setFocusable(true);
                row.view->setVisibility(brls::Visibility::GONE);
                row.view->registerAction("Install", brls::BUTTON_A, [this, file = &row](brls::View *) {
                    if (file->install_path.empty())
                        return false;
                    open_package_install(file->display_name, file->install_path, file->file_size, [this] {
                        refresh_installed();
                    });
                    return true;
                });
                row.view->setActionAvailable(brls::BUTTON_A, false);
                row.path = label("", 18, true);
                row.path->setGrow(1);
                row.path->setShrink(1);
                row.path->setAutoAnimate(true);
                row.size = label("", 16, true);
                row.size->setMarginLeft(16);
                row.size->setShrink(0);
                row.installed = label("", 16, true);
                row.installed->setTextColor(installed_color);
                row.installed->setMarginLeft(12);
                row.installed->setShrink(0);
                row.installed->setVisibility(brls::Visibility::GONE);
                row.view->addView(row.path);
                row.view->addView(row.size);
                row.view->addView(row.installed);
                content->addView(row.view);
            }
            return frame("Torrent files", content, {{"B", "Back"}}, 10, &help);
        }

        void onContentAvailable() override
        {
            registerAction("Back", brls::BUTTON_B, [this](brls::View *) {
                poll.stop();
                installed_poll.stop();
                cancel_installed_scan.store(true);
                close_screen("download-files");
                return true;
            }, true, brls::SOUND_BACK);
            registerAction("Previous", brls::BUTTON_LB, [this](brls::View *) { return turn(-1); });
            registerAction("Next", brls::BUTTON_RB, [this](brls::View *) { return turn(1); });
            installed_poll.setCallback([this] { finish_installed_scan(); });
            worker = worker_start([](void *context) { static_cast<DownloadFilesActivity *>(context)->read_files(); },
                                  this);
            if (worker)
            {
                poll.setCallback([this] { finish_loading(); });
                poll.start(50);
            }
            else
            {
                message->setText("Could not read torrent metadata.");
            }
        }

    private:
        struct FileRow
        {
            brls::Box *view;
            brls::Label *path;
            brls::Label *size;
            brls::Label *installed;
            std::string display_name, install_path;
            uint64_t file_size = 0;
        };

        void read_files()
        {
            metadata.reset(switch_read_download_metadata(source.c_str(), &info));
            if (!metadata)
                return;
            if (!info.multi_file)
            {
                file_count = 1;
                page_offsets.push_back(1);
                return;
            }
            size_t cursor = 1;
            int result;
            TorrentFile file;
            for (size_t start = cursor; (result = torrent_next_file(&info, &cursor, &file)) == 1; start = cursor)
            {
                if (file_count % page_size == 0)
                    page_offsets.push_back(start);
                ++file_count;
            }
            if (result < 0)
                page_offsets.clear();
        }

        static std::string file_path(const TorrentFile &file)
        {
            std::string path;
            for (size_t pos = 1; pos < file.path_len - 1;)
            {
                const unsigned char *component;
                size_t len, consumed;
                if (!bencode_read_string(file.path + pos, file.path_len - pos, &component, &len, &consumed)
                    || len == 0)
                    return "Invalid path";
                if (!path.empty())
                    path += '/';
                path.append(reinterpret_cast<const char *>(component), len);
                pos += consumed;
            }
            return path;
        }

        void finish_loading()
        {
            if (!worker_done(worker))
                return;
            poll.stop();
            worker_join(worker);
            worker = nullptr;
            if (page_offsets.empty())
            {
                message->setText("Could not read the file list from torrent metadata.");
                return;
            }
            message->setVisibility(brls::Visibility::GONE);
            show_page();
        }

        void show_page()
        {
            pages->setText(page_offsets.size() > 1
                               ? std::to_string(page + 1) + " / " + std::to_string(page_offsets.size())
                               : "");
            const size_t count = std::min(page_size, file_count - page * page_size);
            size_t cursor = page_offsets[page];
            bool can_install = false;
            for (size_t i = 0; i < page_size; ++i)
            {
                auto &row = rows[i];
                row.install_path.clear();
                row.view->setActionAvailable(brls::BUTTON_A, false);
                row.installed->setVisibility(brls::Visibility::GONE);
                if (i >= count)
                {
                    row.view->setVisibility(brls::Visibility::GONE);
                    continue;
                }
                uint64_t size = info.total_size;
                std::string path;
                TorrentFile file{};
                if (info.multi_file)
                {
                    // The worker has validated the file entries and recorded the page starts.
                    if (torrent_next_file(&info, &cursor, &file) != 1)
                        break;
                    path = file_path(file);
                    size = file.size;
                }
                else
                {
                    path.assign(reinterpret_cast<const char *>(info.name), info.name_len);
                }
                const char *extension = path.c_str() + (path.size() > 4 ? path.size() - 4 : 0);
                if (complete && (strcasecmp(extension, ".nsp") == 0 || strcasecmp(extension, ".nsz") == 0))
                {
                    std::unique_ptr<char, decltype(&std::free)> local(
                        switch_download_file_path(&info, info.multi_file ? &file : nullptr, destination.c_str(), options),
                        std::free);
                    if (local)
                    {
                        row.install_path = local.get();
                        row.file_size = size;
                        row.view->setActionAvailable(brls::BUTTON_A, true);
                        can_install = true;
                    }
                }
                std::replace_if(path.begin(), path.end(), [](unsigned char ch) { return ch < 32 || ch == 127; }, '?');
                row.display_name = std::move(path);
                row.path->setText(row.display_name);
                row.size->setText(volume(size));
                row.view->setVisibility(brls::Visibility::VISIBLE);
            }
            Hints hints;
            if (can_install)
                hints.emplace_back("A", "Install");
            if (page_offsets.size() > 1)
                hints.emplace_back("L / R", "Pages");
            hints.emplace_back("B", "Back");
            set_hints(*help, std::move(hints));
            brls::Application::giveFocus(rows[0].view);
            refresh_installed();
        }

        void refresh_installed()
        {
            if (installed_worker)
                cancel_installed_scan.store(true);
            else
                start_installed_scan();
        }

        void start_installed_scan()
        {
            if (std::none_of(std::begin(rows), std::end(rows), [](const FileRow &row) { return !row.install_path.empty(); }))
                return;
            for (size_t i = 0; i < page_size; ++i)
                scanned_packages[i] = {rows[i].install_path, rows[i].file_size};
            scanned_page = page;
            cancel_installed_scan.store(false);
            installed_worker = worker_start([](void *context) {
                auto &self = *static_cast<DownloadFilesActivity *>(context);
                try
                {
                    install::check_installed(self.scanned_packages.data(), self.scanned_packages.size(),
                                             self.cancel_installed_scan);
                }
                catch (const std::exception &error)
                {
                    diagnostics_log("Could not check installed packages: %s", error.what());
                }
            }, this);
            if (installed_worker)
                installed_poll.start(50);
        }

        void finish_installed_scan()
        {
            if (!worker_done(installed_worker))
                return;
            installed_poll.stop();
            worker_join(installed_worker);
            installed_worker = nullptr;
            if (scanned_page != page || cancel_installed_scan.load())
            {
                start_installed_scan();
                return;
            }
            for (size_t i = 0; i < page_size; ++i)
            {
                const auto &package = scanned_packages[i];
                if (!package.installed_on_micro_sd && !package.installed_on_nand)
                    continue;
                const char *location = package.installed_on_nand && package.installed_on_micro_sd ? "NAND, microSD"
                                     : package.installed_on_nand ? "NAND" : "microSD";
                rows[i].installed->setText(std::string("Installed (") + location + ")");
                rows[i].installed->setVisibility(brls::Visibility::VISIBLE);
            }
        }

        bool turn(int direction)
        {
            if (worker || (direction < 0 ? page == 0 : page + 1 >= page_offsets.size()))
                return false;
            page = direction < 0 ? page - 1 : page + 1;
            show_page();
            return true;
        }

        static constexpr size_t page_size = 10;
        const std::string title, source, destination;
        const SwitchOptions options;
        const bool complete;
        Worker *worker = nullptr;
        Worker *installed_worker = nullptr;
        brls::RepeatingTimer poll;
        brls::RepeatingTimer installed_poll;
        std::atomic<bool> cancel_installed_scan{false};
        std::array<install::PackageStatus, page_size> scanned_packages;
        size_t scanned_page = 0;
        TorrentInfo info{};
        std::unique_ptr<unsigned char, decltype(&std::free)> metadata{nullptr, std::free};
        std::vector<size_t> page_offsets;
        size_t page = 0, file_count = 0;
        FileRow rows[page_size]{};
        brls::Label *pages = nullptr, *message = nullptr;
        ControlHints *help = nullptr;
    };

    class DownloadsActivity : public brls::Activity
    {
    public:
        explicit DownloadsActivity(App &app) : app(app) {}
        ~DownloadsActivity() override
        {
            if (focus_subscription)
                brls::Application::getGlobalFocusChangeEvent()->unsubscribe(*focus_subscription);
            if (app.downloads == this)
                app.downloads = nullptr;
        }

        brls::View *createContentView() override
        {
            app.downloads = this;
            auto *content = new brls::Box(brls::Axis::COLUMN);
            summary = new brls::Box(brls::Axis::COLUMN);
            summary->setPadding(14, 18, 14, 18);
            summary->setCornerRadius(8);
            summary->setBackgroundColor(nvgRGBA(127, 127, 127, 24));
            name = label("", 26, true);
            name->setWidthPercentage(100);
            name->setAutoAnimate(false);
            status = label("", 20, true);
            detail = label("", 16, true);
            for (auto *line : {name, status, detail})
            {
                line->setHorizontalAlign(brls::HorizontalAlign::LEFT);
            }
            status->setMarginTop(5);
            detail->setMarginTop(8);
            summary->addView(name);
            summary->addView(status);
            summary->addView(detail);
            content->addView(summary);

            auto *queue_header = new brls::Box(brls::Axis::ROW);
            queue_header->setAlignItems(brls::AlignItems::CENTER);
            queue_header->setMarginTop(18);
            queue_header->setMarginBottom(6);
            auto *queue_title = label("Queue", 21, true);
            queue_title->setGrow(1);
            queue_header->addView(queue_title);
            pages = label("", 16, true);
            pages->setHorizontalAlign(brls::HorizontalAlign::RIGHT);
            queue_header->addView(pages);
            content->addView(queue_header);

            list = new brls::Box(brls::Axis::COLUMN);
            list->setJustifyContent(brls::JustifyContent::FLEX_START);
            list->setGrow(1);
            empty = label("No downloads. Add a game from the catalog.", 18, true);
            empty->setFocusable(true);
            empty->setCustomNavigationRoute(brls::FocusDirection::UP, empty);
            empty->setCustomNavigationRoute(brls::FocusDirection::DOWN, empty);
            list->addView(empty);
            for (size_t index = 0; index < page_size; ++index)
            {
                auto *item = new brls::Box(brls::Axis::COLUMN);
                item->setFocusable(true);
                item->setHighlightCornerRadius(6);
                item->setPadding(5, 16, 5, 16);
                item->setHeight(45);
                item->setShrink(0);
                item->setMarginBottom(3);
                auto *line = new brls::Box(brls::Axis::ROW);
                line->setAlignItems(brls::AlignItems::CENTER);
                auto *title = label("", 18, true);
                title->setWidth(0);
                title->setGrow(1);
                title->setAutoAnimate(false);
                title->setMarginRight(16);
                auto *state = label("", 15, true);
                state->setShrink(0);
                state->setHorizontalAlign(brls::HorizontalAlign::RIGHT);
                line->addView(title);
                line->addView(state);
                item->addView(line);
                auto *track = new brls::Box(brls::Axis::ROW);
                track->setHeight(3);
                track->setMarginTop(4);
                track->setBackgroundColor(nvgRGBA(127, 127, 127, 72));
                auto *fill = new brls::Rectangle(nvgRGB(6, 161, 144));
                fill->setHeight(3);
                fill->setWidthPercentage(0);
                track->addView(fill);
                item->addView(track);
                item->registerAction("", brls::BUTTON_A, [this, index](brls::View *)
                                     {
                    const size_t selected = queue_index(index);
                    if (selected >= app.queue.items().size()
                        || !row_action(app.queue.items()[selected].state) || app.queue.removing(selected))
                        return false;
                    app.queue.toggle(selected);
                    refresh();
                    return true;
                }, true, brls::SOUND_CLICK);
                item->registerAction("Remove", brls::BUTTON_X, [this, index](brls::View *)
                                     { confirm_removal(queue_index(index)); return true; });
                item->registerAction("Files", brls::BUTTON_Y, [this, index](brls::View *)
                                     { return open_download_files(app.queue, queue_index(index)); });
                item->setActionAvailable(brls::BUTTON_Y, false);
                list->addView(item);
                rows.push_back({item, title, state, fill});
            }
            content->addView(list);
            footer = new brls::Box(brls::Axis::ROW);
            footer->setMarginTop(10);
            footer->setJustifyContent(brls::JustifyContent::FLEX_END);
            previous_page = button("Previous", [this]
                                   { turn(-1); });
            next_page = button("Next", [this]
                               { turn(1); });
            previous_page->setWidth(176);
            next_page->setWidth(176);
            previous_page->setMarginRight(12);
            previous_page->setCustomNavigationRoute(brls::FocusDirection::DOWN, previous_page);
            next_page->setCustomNavigationRoute(brls::FocusDirection::DOWN, next_page);
            footer->addView(previous_page);
            footer->addView(next_page);
            content->addView(footer);
            auto *view = frame("Downloads", content, {}, 10, &help);
            refresh();
            return view;
        }

        void onContentAvailable() override
        {
            focus_subscription = brls::Application::getGlobalFocusChangeEvent()->subscribe(
                [this](auto *) { refresh_summary(); refresh_hints(); });
            back(*this, "downloads");
            registerAction("Previous", brls::BUTTON_LB, [this](brls::View *)
                           { return turn(-1); });
            registerAction("Next", brls::BUTTON_RB, [this](brls::View *)
                           { return turn(1); });
        }

        void refresh()
        {
            const auto &items = app.queue.items();
            const auto total_pages = page_count();
            page = std::min(page, total_pages - 1);
            std::string page_text = total_pages > 1
                                        ? std::to_string(page + 1) + " / " + std::to_string(total_pages)
                                        : "";
            updateLabel(pages, page_text);
            show(pages, total_pages > 1);
            show(footer, total_pages > 1);
            show(empty, items.empty());
            refresh_summary();
            const auto current = app.queue.current();
            brls::View *focus = brls::Application::getCurrentFocus();
            for (size_t i = 0; i < page_size; ++i)
            {
                const size_t index = queue_index(i);
                auto &row = rows[i];
                show(row.view, index < items.size());
                if (index < items.size())
                {
                    row.view->setCustomNavigationRoute(brls::FocusDirection::UP,
                                                       i > 0 ? rows[i - 1].view : row.view);
                    brls::View *below = row.view;
                    if (i + 1 < page_size && queue_index(i + 1) < items.size())
                        below = rows[i + 1].view;
                    else if (total_pages > 1)
                        below = previous_page;
                    row.view->setCustomNavigationRoute(brls::FocusDirection::DOWN, below);
                    const auto &item = items[index];
                    const auto &progress = item.progress;
                    const bool removing = app.queue.removing(index);
                    const bool checking = current == index && progress.check_total != 0;
                    std::string text = removing ? "Removing…" : state_name(item.state);
                    if (checking)
                        text = "Checking · " + std::to_string(progress.checked_pieces) + " / "
                               + std::to_string(progress.check_total);
                    else if (progress.size)
                        text += " · " + volume(progress.verified) + " / " + volume(progress.size);
                    if (!checking && current == index && item.state == DownloadQueue::Status::Running)
                        text += " · " + volume(app.queue.rate()) + "/s";
                    updateLabel(row.title, item.title);
                    updateLabel(row.state, text);
                    const float percent = item.state == DownloadQueue::Status::Complete ? 100.0f
                        : checking ? 100.0f * progress.checked_pieces / progress.check_total
                        : progress.size ? std::min(100.0f, 100.0f * progress.verified / progress.size) : 0.0f;
                    if (row.percent != percent)
                    {
                        row.fill->setWidthPercentage(percent);
                        row.percent = percent;
                    }
                    row.view->setActionAvailable(brls::BUTTON_A, !removing && row_action(item.state));
                    row.view->setActionAvailable(brls::BUTTON_X, !app.queue.removing());
                }
                else if (focus == row.view)
                {
                    brls::Application::giveFocus(items.empty() ? static_cast<brls::View *>(empty) : rows.front().view);
                }
            }
            if (total_pages == 1 && (focus == previous_page || focus == next_page))
                brls::Application::giveFocus(items.empty() ? static_cast<brls::View *>(empty) : rows.front().view);
            refresh_hints();
        }

    private:
        struct QueueRow
        {
            brls::Box *view;
            brls::Label *title;
            brls::Label *state;
            brls::Rectangle *fill;
            float percent = 0;
        };

        static const char *row_action(DownloadQueue::Status state)
        {
            using Status = DownloadQueue::Status;
            switch (state)
            {
            case Status::Queued:
            case Status::Running:
                return "Pause";
            case Status::Paused:
                return "Resume";
            case Status::Failed:
                return "Retry";
            default:
                return nullptr;
            }
        }

        static std::string eta(uint64_t remaining, uint64_t rate)
        {
            const uint64_t seconds = remaining / rate + (remaining % rate != 0);
            if (seconds < 60)
                return std::to_string(seconds) + "s";
            if (seconds < 3600)
                return std::to_string(seconds / 60 + (seconds % 60 != 0)) + "m";
            if (seconds < 86400)
                return std::to_string(seconds / 3600) + "h " + std::to_string(seconds % 3600 / 60) + "m";
            return std::to_string(seconds / 86400) + "d " + std::to_string(seconds % 86400 / 3600) + "h";
        }

        void refresh_summary()
        {
            const auto &items = app.queue.items();
            const auto current = app.queue.current();
            auto shown = current ? current : app.queue.last();
            auto *focus = brls::Application::getCurrentFocus();
            for (size_t i = 0; i < rows.size(); ++i)
            {
                const size_t index = queue_index(i);
                if (rows[i].view == focus && index < items.size()
                    && items[index].state == DownloadQueue::Status::Failed)
                {
                    shown = index;
                    break;
                }
            }
            updateLabel(name, shown ? items[*shown].title : "No active download");
            std::string line, message;
            if (shown)
            {
                const auto &item = items[*shown];
                const auto &progress = item.progress;
                line = item.state == DownloadQueue::Status::Running ? stage_name(progress.phase)
                                                                    : state_name(item.state);
                if (shown == current && progress.check_total)
                {
                    line += "  |  " + std::to_string(progress.checked_pieces) + " / "
                            + std::to_string(progress.check_total) + " pieces scanned"
                            + "  |  " + volume(progress.verified) + " verified";
                }
                else if (shown == current)
                {
                    line += "  |  Peers " + std::to_string(progress.active) + "/" + std::to_string(progress.peers);
                    if (progress.size > progress.verified)
                    {
                        const auto remaining = progress.size - progress.verified;
                        line += "  |  " + volume(remaining) + " left";
                        const auto rate = app.queue.verified_rate();
                        if (item.state == DownloadQueue::Status::Running)
                            line += rate ? "  |  ETA ~" + eta(remaining, rate) : "  |  ETA —";
                    }
                }
                message = progress.message[0] ? progress.message
                          : item.state == DownloadQueue::Status::Failed ? progress.source_error : "";
            }
            updateLabel(status, line);
            updateLabel(detail, message);
            show(status, !line.empty());
            show(detail, !message.empty());
        }

        void refresh_hints()
        {
            Hints hints;
            auto *focus = brls::Application::getCurrentFocus();
            const auto &items = app.queue.items();
            for (size_t i = 0; i < rows.size(); ++i)
            {
                const size_t index = queue_index(i);
                if (rows[i].view != focus || index >= items.size())
                    continue;
                const bool removing = app.queue.removing(index);
                if (!removing)
                {
                    if (const char *action = row_action(items[index].state))
                        hints.emplace_back("A", action);
                }
                if (!app.queue.removing())
                    hints.emplace_back("X", "Remove");
                const bool files_available = !removing && switch_download_metadata_available(items[index].source.c_str());
                rows[i].view->setActionAvailable(brls::BUTTON_Y, files_available);
                if (files_available)
                    hints.emplace_back("Y", "Files");
                break;
            }
            if (page_count() > 1)
                hints.emplace_back("L / R", "Pages");
            hints.emplace_back("B", "Back");
            set_hints(*help, std::move(hints));
        }

        void confirm_removal(size_t index)
        {
            if (index < app.queue.items().size() && !app.queue.removing() && !app.removal)
                brls::Application::pushActivity(new RemoveDownloadActivity(app, index));
        }

        static void show(brls::View *view, bool visible)
        {
            view->setVisibility(visible ? brls::Visibility::VISIBLE : brls::Visibility::GONE);
        }

        static void updateLabel(brls::Label *view, const std::string &text)
        {
            if (view->getFullText() != text)
                view->setText(text);
        }

        size_t queue_index(size_t row) const
        {
            const auto current = app.queue.current();
            if (!current)
                return page * page_size + row;
            if (row == 0)
                return *current;
            const size_t index = page * (page_size - 1) + row - 1;
            return index < *current ? index : index + 1;
        }

        size_t page_count() const
        {
            const size_t pinned = app.queue.current().has_value();
            const size_t remaining = app.queue.items().size() - pinned;
            const size_t per_page = page_size - pinned;
            return std::max<size_t>(1, (remaining + per_page - 1) / per_page);
        }

        bool turn(int direction)
        {
            if ((direction < 0 && page == 0) || (direction > 0 && page + 1 >= page_count()))
                return false;
            page = direction < 0 ? page - 1 : page + 1;
            refresh();
            brls::Application::giveFocus(rows.front().view);
            return true;
        }


        static constexpr size_t page_size = 6;
        App &app;
        size_t page = 0;
        brls::Label *name = nullptr, *status = nullptr, *detail = nullptr, *pages = nullptr;
        brls::Label *empty = nullptr;
        ControlHints *help = nullptr;
        brls::Box *summary = nullptr, *list = nullptr, *footer = nullptr;
        brls::Button *previous_page = nullptr, *next_page = nullptr;
        std::optional<brls::GenericEvent::Subscription> focus_subscription;
        std::vector<QueueRow> rows;
    };

    void open_downloads(App &app)
    {
        diagnostics_log("ui: open downloads items=%zu", app.queue.items().size());
        brls::Application::pushActivity(new DownloadsActivity(app));
    }

    bool open_download_files(const DownloadQueue &queue, size_t index)
    {
        if (index >= queue.items().size() || queue.removing(index))
            return false;
        brls::Application::pushActivity(new DownloadFilesActivity(queue.items()[index]));
        return true;
    }

    void refresh_downloads(App &app)
    {
        if (app.downloads)
            app.downloads->refresh();
    }

    void refresh_download_removal(App &app)
    {
        if (app.removal)
            app.removal->refresh();
    }
} // namespace ui
