#include "screens.hpp"
#include "widgets.hpp"
#include "install/nsp.hpp"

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
            progress.cancel.store(true);
            stop_worker();
        }

        brls::View *createContentView() override
        {
            auto *overlay = new ModalOverlay();
            auto *panel = modal_panel(850, "Install to microSD?");
            auto *filename = label(name, 22, true);
            filename->setAutoAnimate(true);
            panel->addView(filename);
            status = label("Package size: " + volume(size), 20);
            status->setMarginTop(14);
            panel->addView(status);

            auto *controls = new brls::Box(brls::Axis::ROW);
            controls->setMarginTop(22);
            cancel = button("Cancel", [this] { go_back(); }, brls::SOUND_BACK);
            start = button("Install", [this] { begin(); });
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
        }

    private:
        void begin()
        {
            if (worker || started)
                return;
            started = true;
            brls::Application::giveFocus(cancel);
            start->setVisibility(brls::Visibility::GONE);
            locked = R_SUCCEEDED(appletLockExit());
            if (!locked)
            {
                status->setText("Could not prevent the app from closing during installation.");
                cancel->setText("Close");
                return;
            }
            worker = worker_start([](void *context) {
                auto &self = *static_cast<InstallActivity *>(context);
                self.error = install::package_to_sd(self.path, self.size, self.progress);
            }, this);
            if (!worker)
            {
                stop_worker();
                status->setText("Could not start the installer.");
                cancel->setText("Close");
                return;
            }
            status->setText("Checking package…");
            poll.setCallback([this] { refresh(); });
            poll.start(100);
        }

        void refresh()
        {
            if (worker_done(worker))
            {
                poll.stop();
                stop_worker();
                status->setText(error.empty() ? "Installed on microSD." : error);
                cancel->setText("Close");
                if (error.empty() && installed)
                    installed();
                return;
            }
            if (progress.committing.load())
                status->setText("Registering application…");
            else if (progress.cancel.load())
                status->setText("Cancelling installation…");
            else if (const auto total = progress.total.load())
                status->setText("Installing: " + volume(progress.written.load()) + " / " + volume(total));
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
            if (!worker)
                close_screen("install");
            else if (!progress.committing.load())
                progress.cancel.store(true);
        }

        const std::string name, path;
        const uint64_t size;
        std::function<void()> installed;
        install::Progress progress;
        std::string error;
        Worker *worker = nullptr;
        brls::RepeatingTimer poll;
        brls::Label *status = nullptr;
        brls::Button *start = nullptr, *cancel = nullptr;
        bool locked = false, started = false;
    };

    void open_package_install(std::string name, std::string path, uint64_t size, std::function<void()> installed)
    {
        brls::Application::pushActivity(new InstallActivity(std::move(name), std::move(path), size, std::move(installed)));
    }
}
