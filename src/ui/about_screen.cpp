#include "screens.hpp"
#include "widgets.hpp"

namespace ui
{
    namespace
    {
        class AboutActivity : public brls::Activity
        {
        public:
            brls::View *createContentView() override
            {
                auto *overlay = new ModalOverlay();
                auto *panel = modal_panel(540, "About " NXTOR_TITLE);
                panel->addView(label("Author  ·  " NXTOR_AUTHOR, 20, true));
                panel->addView(label("NRO version  ·  " NXTOR_VERSION, 20, true));
                panel->addView(label("Build  ·  " NXTOR_BUILD_TIME, 20, true));

                auto *controls = new brls::Box(brls::Axis::ROW);
                controls->setMarginTop(24);
                add_controls(controls, {
                    button("Close", [] { close_screen("about"); }, brls::SOUND_BACK)
                });
                panel->addView(controls);
                overlay->addView(panel);
                overlay->hide([] {}, false, 0);
                return overlay;
            }

            void onContentAvailable() override { back(*this, "about"); }
        };
    }

    void open_about()
    {
        brls::Application::pushActivity(new AboutActivity());
    }
} // namespace ui
