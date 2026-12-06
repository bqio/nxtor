#pragma once

#include <borealis.hpp>

#include <cstdint>
#include <functional>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

namespace ui
{
    class ControlHints;
    using Hints = std::vector<std::pair<std::string, std::string>>;

    void set_hints(ControlHints &view, Hints hints);
    ControlHints *control_hints(brls::View *view);
    void tap_hints(ControlHints &view, float x);
    brls::Label *label(const std::string &text, float font_size, bool single_line = false);
    brls::Box *frame(const std::string &title, brls::Box *content, Hints controls,
                     float controls_margin = 10, ControlHints **controls_view = nullptr,
                     float title_font_size = 34, float horizontal_padding = 62,
                     const char *subtitle = nullptr, brls::View *header_right = nullptr);
    brls::Button *button(const std::string &text, std::function<void()> action,
                         brls::Sound sound = brls::SOUND_CLICK);
    void add_controls(brls::Box *row, std::initializer_list<brls::Button *> controls);
    void close_screen(const char *screen, std::function<void()> on_return = {});
    void back(brls::Activity &activity, const char *screen);
    std::string volume(uint64_t bytes);

    class ModalOverlay : public brls::Box
    {
    public:
        ModalOverlay() : brls::Box(brls::Axis::COLUMN)
        {
            setAlignItems(brls::AlignItems::CENTER);
            setJustifyContent(brls::JustifyContent::CENTER);
            setBackgroundColor(nvgRGBA(0, 0, 0, 155));
        }

        bool isTranslucent() override { return true; }
    };

    brls::Box *modal_panel(float width, const char *title);
} // namespace ui
