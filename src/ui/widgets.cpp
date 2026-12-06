#include "widgets.hpp"

#include "diagnostics/diagnostics.hpp"

#include <algorithm>
#include <cstdio>
#include <iterator>

namespace ui
{
    brls::Label *label(const std::string &text, float font_size, bool single_line)
    {
        auto *view = new brls::Label();
        view->setFontSize(font_size);
        view->setSingleLine(single_line);
        if (single_line)
        {
            view->setHeight(font_size + 9);
            view->setVerticalAlign(brls::VerticalAlign::CENTER);
        }
        view->setText(text);
        return view;
    }

    class ControlHints : public brls::View
    {
    public:

        ControlHints()
            : text_font(brls::Application::getFont(brls::FONT_REGULAR)),
              symbol_font(brls::Application::getFont(brls::FONT_SWITCH_ICONS))
        {
            setHeight(46);
        }

        void setHints(Hints hints)
        {
            if (current == hints)
                return;
            current = std::move(hints);
            touch_hints.clear();
            preferred_width = 0;
        }

        void tap(float x) const
        {
            for (const auto &hint : touch_hints)
            {
                if (x < hint.left || x >= hint.right)
                    continue;
                const std::pair<const char *, brls::ControllerButton> buttons[] = {
                    {"A", brls::BUTTON_A}, {"B", brls::BUTTON_B}, {"X", brls::BUTTON_X},
                    {"Y", brls::BUTTON_Y}, {"ZL", brls::BUTTON_LT}, {"−", brls::BUTTON_BACK},
                    {"+", brls::BUTTON_START}
                };
                for (const auto &[key, button] : buttons)
                    if (hint.key == key)
                    {
                        brls::Application::onControllerButtonPressed(button, false);
                        return;
                    }
                if (hint.key == "L / R")
                    brls::Application::onControllerButtonPressed(
                        x < (hint.left + hint.right) / 2 ? brls::BUTTON_LB : brls::BUTTON_RB, false);
                return;
            }
        }

        void draw(NVGcontext *vg, float x, float y, float width, float height,
                  brls::Style, brls::FrameContext *ctx) override
        {
            constexpr float inset = 4;
            constexpr float key_spacing = 6;
            constexpr float hint_spacing = 20;

            nvgSave(vg);
            nvgBeginPath(vg);
            nvgRect(vg, x, y, width, 1);
            nvgFillColor(vg, a(nvgRGBA(127, 127, 127, 100)));
            nvgFill(vg);
            touch_hints.clear();
            const float available_width = width - 2 * inset;
            if (current.empty() || available_width <= 0)
            {
                nvgRestore(vg);
                return;
            }
            nvgIntersectScissor(vg, x, y, width, height);
            nvgFillColor(vg, a(ctx->theme["brls/text"]));
            nvgTextAlign(vg, NVG_ALIGN_RIGHT | NVG_ALIGN_BASELINE);

            const bool has_symbols = symbol_font != brls::FONT_INVALID;
            const auto select_font = [&](bool symbol, float scale) {
                nvgFontFaceId(vg, symbol ? symbol_font : text_font);
                nvgFontSize(vg, (symbol ? 22.0f : 17.0f) * scale);
            };
            const auto measure = [&](float scale) {
                float measured = (hint_spacing * (current.size() - 1) + key_spacing * current.size()) * scale;
                for (const auto &[key, action] : current)
                {
                    select_font(false, scale);
                    measured += nvgTextBounds(vg, 0, 0, action.c_str(), nullptr, nullptr);
                    const char *glyph = has_symbols ? buttonGlyph(key) : nullptr;
                    select_font(glyph != nullptr, scale);
                    measured += nvgTextBounds(vg, 0, 0, glyph ? glyph : key.c_str(), nullptr, nullptr);
                }
                return measured;
            };
            if (preferred_width == 0)
                preferred_width = measure(1);
            float scale = std::min(1.0f, available_width / preferred_width);
            if (scale < 1)
                scale = std::min(scale, scale * available_width / measure(scale));

            select_font(has_symbols, scale);
            float ascender = 0, descender = 0;
            nvgTextMetrics(vg, &ascender, &descender, nullptr);
            const float baseline = y + (height + ascender + descender) / 2;
            const float gap = hint_spacing * scale;
            float right = x + width - inset;
            for (auto it = current.rbegin(); it != current.rend(); ++it)
            {
                const auto &[key, action] = *it;
                const float end = right;
                select_font(false, scale);
                nvgText(vg, right, baseline, action.c_str(), nullptr);
                right -= nvgTextBounds(vg, right, baseline, action.c_str(), nullptr, nullptr) + key_spacing * scale;

                const char *glyph = has_symbols ? buttonGlyph(key) : nullptr;
                select_font(glyph != nullptr, scale);
                const char *text = glyph ? glyph : key.c_str();
                nvgText(vg, right, baseline, text, nullptr);
                right -= nvgTextBounds(vg, right, baseline, text, nullptr, nullptr);
                touch_hints.push_back({key, std::max(x, right - gap / 2), std::min(x + width, end + gap / 2)});
                right -= gap;
            }
            nvgRestore(vg);
        }

    private:
        static const char *buttonGlyph(const std::string &key)
        {
            // Nintendo Extended shared font code points.
            if (key == "A") return "\uE0E0";
            if (key == "B") return "\uE0E1";
            if (key == "X") return "\uE0E2";
            if (key == "Y") return "\uE0E3";
            if (key == "L / R") return "\uE0E4\uE0E5";
            if (key == "ZL") return "\uE0E6";
            if (key == "↑ / ↓") return "\uE0EB\uE0EC";
            if (key == "+") return "\uE0EF";
            if (key == "−") return "\uE0F0";
            return nullptr;
        }

        const int text_font, symbol_font;
        Hints current;
        float preferred_width = 0;
        struct TouchHint { std::string key; float left, right; };
        std::vector<TouchHint> touch_hints;
    };
    brls::Box *frame(const std::string &title, brls::Box *content, Hints controls,
                     float controls_margin, ControlHints **controls_view,
                     float title_font_size, float horizontal_padding,
                     const char *subtitle, brls::View *header_right)
    {
        auto *view = new brls::Box(brls::Axis::COLUMN);
        view->setPadding(28, horizontal_padding, 18, horizontal_padding);
        auto *heading = label(title, title_font_size, true);
        heading->setAutoAnimate(false);
        if (!subtitle && !header_right)
            heading->setWidthPercentage(100);
        brls::View *header = heading;
        if (subtitle || header_right)
        {
            auto *row = new brls::Box(brls::Axis::ROW);
            row->setAlignItems(brls::AlignItems::CENTER);
            row->addView(heading);
            if (subtitle)
            {
                heading->setMarginRight(12);
                row->addView(label(subtitle, 14, true));
            }
            if (header_right)
            {
                auto *spacer = new brls::Box(brls::Axis::ROW);
                spacer->setGrow(1);
                row->addView(spacer);
                row->addView(header_right);
            }
            header = row;
        }
        header->setMarginBottom(16);
        view->addView(header);
        auto *divider = new brls::Rectangle(nvgRGBA(127, 127, 127, 100));
        divider->setHeight(1);
        view->addView(divider);
        content->setMarginTop(14);
        content->setGrow(1);
        view->addView(content);
        auto *help = new ControlHints();
        help->setHints(std::move(controls));
        if (controls_view)
            *controls_view = help;
        help->setMarginTop(controls_margin);
        view->addView(help);
        // Borealis only restores opacity on show() if the activity root starts hidden.
        view->hide([] {}, false, 0);
        return view;
    }

    brls::Button *button(const std::string &text, std::function<void()> action, brls::Sound sound)
    {
        auto *view = new brls::Button();
        view->setText(text);
        view->setHeight(46);
        view->applyXMLAttribute("singleLine", "true");
        view->registerAction("", brls::BUTTON_A, [action = std::move(action)](brls::View *)
                             {
        action();
        return true; }, true, sound);
        return view;
    }

    void add_controls(brls::Box *row, std::initializer_list<brls::Button *> controls)
    {
        for (auto *control : controls)
        {
            control->setGrow(1);
            control->setMarginRight(control == *(controls.end() - 1) ? 0 : 12);
            row->addView(control);
        }
    }

    void close_screen(const char *screen, std::function<void()> on_return)
    {
        diagnostics_log("ui: close screen=%s", screen);
        brls::Application::popActivity(brls::TransitionAnimation::FADE, [screen, on_return = std::move(on_return)] {
            if (on_return)
                on_return();
            diagnostics_log("ui: return complete screen=%s", screen);
        });
    }

    void back(brls::Activity &activity, const char *screen)
    {
        activity.registerAction("Back", brls::BUTTON_B, [screen](brls::View *) {
            close_screen(screen);
            return true;
        }, true, brls::SOUND_BACK);
    }

    std::string volume(uint64_t bytes)
    {
        const char *units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
        double value = bytes;
        size_t unit = 0;
        while (value >= 1024 && unit + 1 < std::size(units))
        {
            value /= 1024;
            ++unit;
        }
        char result[48];
        std::snprintf(result, sizeof result, unit ? "%.1f %s" : "%.0f %s", value, units[unit]);
        return result;
    }
    brls::Box *modal_panel(float width, const char *title)
    {
        auto *panel = new brls::Box(brls::Axis::COLUMN);
        panel->setWidth(width);
        panel->setPadding(36, 38, 34, 38);
        panel->setCornerRadius(12);
        panel->setBackgroundColor(brls::Application::getTheme()["brls/background"]);
        auto *heading = label(title, 28, true);
        heading->setMarginBottom(20);
        panel->addView(heading);
        return panel;
    }

    void set_hints(ControlHints &view, Hints hints)
    {
        view.setHints(std::move(hints));
    }

    ControlHints *control_hints(brls::View *view)
    {
        return dynamic_cast<ControlHints *>(view);
    }

    void tap_hints(ControlHints &view, float x)
    {
        view.tap(x);
    }
} // namespace ui
