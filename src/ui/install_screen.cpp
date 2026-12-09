#include "screens.hpp"
#include "widgets.hpp"
#include "install/nsp.hpp"

#include <algorithm>
#include <cmath>

extern "C" {
#include "platform/runtime.h"
}

namespace ui
{
    class InstallActivity : public brls::Activity
    {
    public:
        InstallActivity(std::string name, std::string path, uint64_t size, std::function<void()> installed)
            : name(std::move(name)), path(std::move(path)), size(size), installed(std::move(installed)) {}

        ~InstallActivity() override
        {
            poll.stop();
            progress.cancel.store(true);
            stop_worker();
        }

        brls::View *createContentView() override
        {
            auto *overlay = new ModalOverlay();
            auto *panel = modal_panel(940, "Install package");
            auto *filename = label(name, 22, true);
            filename->setAutoAnimate(true);
            panel->addView(filename);
            panel->addView(label("Download size  " + volume(size), 18));

            choices = new brls::Box(brls::Axis::ROW);
            choices->setMarginTop(18);
            micro_sd = button("microSD", [this] { select(install::Destination::MicroSD); });
            nand = button("Internal storage (NAND)", [this] { select(install::Destination::Nand); });
            add_controls(choices, {micro_sd, nand});
            show_choices(false);
            panel->addView(choices);

            space = label("", 19);
            space->setMarginTop(14);
            space->setVisibility(brls::Visibility::GONE);
            panel->addView(space);
            status = label("Checking package and free space…", 20);
            status->setMarginTop(16);
            panel->addView(status);

            track = new brls::Box(brls::Axis::ROW);
            track->setHeight(8);
            track->setMarginTop(12);
            track->setBackgroundColor(nvgRGBA(127, 127, 127, 72));
            fill = new brls::Rectangle(nvgRGB(6, 161, 144));
            fill->setHeight(8);
            fill->setWidthPercentage(0);
            track->addView(fill);
            track->setVisibility(brls::Visibility::GONE);
            panel->addView(track);
            amount = label("", 18);
            amount->setMarginTop(8);
            amount->setVisibility(brls::Visibility::GONE);
            panel->addView(amount);

            auto *controls = new brls::Box(brls::Axis::ROW);
            controls->setMarginTop(22);
            cancel = button("Cancel", [this] { go_back(); }, brls::SOUND_BACK);
            start = button("Install to microSD", [this] { begin(); });
            start->setStyle(&brls::BUTTONSTYLE_PRIMARY);
            start->setVisibility(brls::Visibility::GONE);
            add_controls(controls, {cancel, start});
            panel->addView(controls);
            overlay->addView(panel);
            overlay->hide([] {}, false, 0);
            return overlay;
        }

        void onContentAvailable() override
        {
            registerAction("Back", brls::BUTTON_B, [this](brls::View *) {
                go_back();
                return true;
            }, true, brls::SOUND_BACK);
            worker = worker_start([](void *context) {
                auto &self = *static_cast<InstallActivity *>(context);
                self.error = install::estimate_package(self.path, self.size, self.estimates, self.progress.cancel);
            }, this);
            if (!worker)
            {
                status->setText("Could not check the package.");
                cancel->setText("Close");
                return;
            }
            poll.setCallback([this] { refresh(); });
            poll.start(100);
        }

    private:
        const char *destination_name() const
        {
            return destination == install::Destination::Nand ? "internal storage" : "microSD";
        }

        const std::optional<install::Space> &selected_space() const
        {
            return destination == install::Destination::Nand ? estimates.nand : estimates.micro_sd;
        }

        void show_choices(bool show)
        {
            choices->setVisibility(show ? brls::Visibility::VISIBLE : brls::Visibility::GONE);
            micro_sd->setFocusable(show);
            nand->setFocusable(show);
        }

        void show_space(const install::Space &estimate, bool before_check)
        {
            const auto [required, available] = estimate;
            std::string text = volume(available) + " free on " + destination_name() + " before installation\n";
            if (before_check)
                text += "Up to ";
            text += volume(required) + " needed";
            if (required <= available)
                text += "  ·  About " + volume(available - required) + " free after installation";
            else
                text += (before_check ? "  ·  Estimated shortfall " : "  ·  Short by ") + volume(required - available);
            space->setText(std::move(text));
            space->setVisibility(brls::Visibility::VISIBLE);
        }

        void select(install::Destination selection)
        {
            destination = selection;
            micro_sd->setStyle(destination == install::Destination::MicroSD ? &brls::BUTTONSTYLE_HIGHLIGHT
                                                                           : &brls::BUTTONSTYLE_DEFAULT);
            nand->setStyle(destination == install::Destination::Nand ? &brls::BUTTONSTYLE_HIGHLIGHT
                                                                    : &brls::BUTTONSTYLE_DEFAULT);
            const auto &estimate = selected_space();
            start->setText(std::string("Install to ") + destination_name());
            start->setVisibility(estimate ? brls::Visibility::VISIBLE : brls::Visibility::GONE);
            if (!estimate)
            {
                space->setText(std::string("Could not check free space on ") + destination_name() + ".");
                space->setVisibility(brls::Visibility::VISIBLE);
                return;
            }
            show_space(*estimate, true);
        }

        void begin()
        {
            if (worker || installing || !selected_space())
                return;
            installing = true;
            brls::Application::giveFocus(cancel);
            show_choices(false);
            start->setVisibility(brls::Visibility::GONE);
            status->setVisibility(brls::Visibility::VISIBLE);
            locked = R_SUCCEEDED(appletLockExit());
            if (!locked)
            {
                status->setText("Could not prevent the app from closing during installation.");
                cancel->setText("Close");
                return;
            }
            worker = worker_start([](void *context) {
                auto &self = *static_cast<InstallActivity *>(context);
                self.error = install::install_package(self.path, self.size, self.destination, self.progress);
            }, this);
            if (!worker)
            {
                stop_worker();
                status->setText("Could not start the installer.");
                cancel->setText("Close");
                return;
            }
            status->setText("Checking package metadata…");
            track->setVisibility(brls::Visibility::VISIBLE);
            poll.start(100);
        }

        void refresh()
        {
            if (worker_done(worker))
            {
                poll.stop();
                stop_worker();
                if (!installing && error.empty())
                {
                    status->setVisibility(brls::Visibility::GONE);
                    show_choices(true);
                    select(destination);
                    return;
                }
                if (const auto total = progress.total.load())
                    update_progress(total, std::min(progress.processed.load(), total), false);
                else
                    track->setVisibility(brls::Visibility::GONE);
                if (error.empty() && progress.available_after)
                    space->setText(volume(*progress.available_after) + " now free on " + destination_name());
                status->setText(error.empty() ? std::string("Installed on ") + destination_name() + "." : error);
                cancel->setText("Close");
                if (error.empty() && installed)
                    installed();
                return;
            }
            if (!installing)
                return;
            const auto total = progress.total.load();
            const auto processed = std::min(progress.processed.load(), total);
            const bool committing = progress.committing.load();
            const bool cancelling = progress.cancel.load() && !committing;
            if (total)
                update_progress(total, processed, !cancelling && !committing);

            std::string stage = "Checking package metadata…";
            if (committing)
                stage = "Registering in HOME…";
            else if (cancelling)
                stage = "Cancelling installation…";
            else if (total && processed == total)
                stage = "Finalizing content…";
            else if (total)
                stage = std::string("Installing on ") + destination_name() + "…";
            if (status->getFullText() != stage)
                status->setText(std::move(stage));
        }

        void update_progress(uint64_t total, uint64_t processed, bool active)
        {
            const auto required = progress.required.load();
            if (!progress_started_at)
            {
                show_space({required, progress.available.load()}, false);
                progress_started_at = monotonic_ms();
                initial_processed = processed;
                amount->setVisibility(brls::Visibility::VISIBLE);
            }
            const auto elapsed = monotonic_ms() - progress_started_at;
            const auto written = std::min(progress.written.load(), required);
            const auto percent = 100.0 * processed / total;
            fill->setWidthPercentage(static_cast<float>(percent));
            std::string text = std::to_string(static_cast<unsigned>(percent)) + "%  ·  ";
            if (required)
                text += volume(written) + " / " + volume(required) + " written  ·  " + volume(required - written) + " left to write";
            else
                text += volume(processed) + " / " + volume(total) + " verified";

            if (active && processed < total && processed > initial_processed && elapsed >= 3000)
            {
                const double seconds = std::ceil(elapsed / 1000.0 * (total - processed) / (processed - initial_processed));
                if (seconds < 86400)
                {
                    const auto remaining = static_cast<unsigned>(seconds);
                    text += "  ·  ETA ~" + (remaining < 60 ? std::to_string(remaining) + " s"
                                                            : std::to_string((remaining + 59) / 60) + " min");
                }
            }
            if (amount->getFullText() != text)
                amount->setText(std::move(text));
        }

        void stop_worker()
        {
            worker_join(worker);
            worker = nullptr;
            if (locked)
            {
                appletUnlockExit();
                locked = false;
            }
        }

        void go_back()
        {
            if (!installing || !worker)
            {
                progress.cancel.store(true);
                poll.stop();
                close_screen("install");
            }
            else if (!progress.committing.load())
                progress.cancel.store(true);
        }

        const std::string name, path;
        const uint64_t size;
        std::function<void()> installed;
        install::Destination destination = install::Destination::MicroSD;
        install::Estimates estimates;
        install::Progress progress;
        std::string error;
        Worker *worker = nullptr;
        brls::RepeatingTimer poll;
        brls::Label *status = nullptr, *space = nullptr, *amount = nullptr;
        brls::Box *choices = nullptr, *track = nullptr;
        brls::Rectangle *fill = nullptr;
        brls::Button *start = nullptr, *cancel = nullptr, *micro_sd = nullptr, *nand = nullptr;
        uint64_t progress_started_at = 0, initial_processed = 0;
        bool locked = false, installing = false;
    };

    void open_package_install(std::string name, std::string path, uint64_t size, std::function<void()> installed)
    {
        brls::Application::pushActivity(new InstallActivity(std::move(name), std::move(path), size, std::move(installed)));
    }
}
