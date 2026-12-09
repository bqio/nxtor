#include "screens.hpp"
#include "widgets.hpp"
#include "diagnostics/diagnostics.hpp"

#include <algorithm>
#include <ctime>

namespace ui
{
    std::string published_date(int64_t seconds)
    {
        std::time_t time = static_cast<std::time_t>(seconds);
        std::tm date{};
        char formatted[16];
        return seconds > 0 && gmtime_r(&time, &date) && std::strftime(formatted, sizeof formatted, "%d.%m.%Y", &date)
                   ? formatted
                   : "";
    }

    bool can_download(const App &app)
    {
        if (!app.queue.networking)
        {
            brls::Application::notify("Network unavailable");
        }
        return app.queue.networking;
    }

    class DescriptionScroll : public brls::ScrollingFrame
    {
    public:
        explicit DescriptionScroll(brls::Box *text) : text(text)
        {
            setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
            setContentView(text);
        }

        void draw(NVGcontext *vg, float x, float y, float width, float height,
                  brls::Style style, brls::FrameContext *ctx) override
        {
            // The detached text needs the final viewport position after layout.
            text->setDetachedPosition(x, y);
            if (width != text_width)
            {
                text_width = width;
                text->setWidth(width);
            }
            brls::ScrollingFrame::draw(vg, x, y, width, height, style, ctx);
        }

    private:
        brls::Box *text;
        float text_width = 0;
    };

    brls::View *description_view(const std::string &description)
    {
        auto *text = new brls::Box(brls::Axis::COLUMN);
        text->setPadding(4, 8, 0, 8);
        for (size_t start = 0; start < description.size();)
        {
            // Keep each focusable block short enough to fit inside the panel.
            size_t end = description.find('\n', start);
            if (end == std::string::npos)
                end = description.size();
            if (end - start > 320)
            {
                auto space = description.rfind(' ', start + 320);
                end = space != std::string::npos && space > start ? space : start + 320;
                while (end < description.size() && (static_cast<unsigned char>(description[end]) & 0xc0) == 0x80)
                {
                    ++end;
                }
            }
            if (end != start)
            {
                auto *paragraph = label(description.substr(start, end - start), 20);
                paragraph->setHorizontalAlign(brls::HorizontalAlign::LEFT);
                paragraph->setLineHeight(1.8f);
                paragraph->setMarginBottom(14);
                paragraph->setFocusable(true);
                text->addView(paragraph);
            }
            start = description.find_first_not_of(" \t\r\n", end);
        }
        return new DescriptionScroll(text);
    }

    class CatalogDownloadButton : public brls::Button
    {
    public:
        CatalogDownloadButton(App &app, const Game &game) : app(app), game(game)
        {
            setHeight(46);
            setMarginTop(20);
            static const auto download_style = [] {
                auto style = brls::BUTTONSTYLE_DEFAULT;
                style.enabledBackgroundColor = "nxtor/download/background";
                style.enabledLabelColor = "nxtor/download/text";
                for (auto theme : {brls::getLightTheme(), brls::getDarkTheme()})
                {
                    theme.addColor(style.enabledBackgroundColor, nvgRGB(36, 101, 209));
                    theme.addColor(style.enabledLabelColor, nvgRGB(255, 255, 255));
                }
                return style;
            }();
            setStyle(&download_style);
            applyXMLAttribute("singleLine", "true");
            registerAction("", brls::BUTTON_A, [this](brls::View *)
                           { activate(); return true; }, true, brls::SOUND_CLICK);
            refresh();
        }

        void willAppear(bool resetState) override
        {
            brls::Button::willAppear(resetState);
            refresh();
        }

        void refresh()
        {
            const auto index = app.queue.index_for_source(game.magnet);
            const bool complete = index && app.queue.items()[*index].state == DownloadQueue::Status::Complete;
            const bool available = !game.magnet.empty() && (!index || (complete && !app.queue.removing(*index)));
            setText(complete ? "Install" : index ? "In Download Queue" : "Download");
            setState(available ? brls::ButtonState::ENABLED : brls::ButtonState::DISABLED);
            setActionAvailable(brls::BUTTON_A, available);
        }

    private:
        void activate()
        {
            if (const auto index = app.queue.index_for_source(game.magnet))
            {
                if (app.queue.items()[*index].state == DownloadQueue::Status::Complete)
                    open_download_files(app.queue, *index);
                return;
            }
            if (game.magnet.empty() || !can_download(app))
                return;
            auto settings = app.settings;
            settings.peer = {};
            settings.managed_output = true;
            if (app.queue.add(game.title, game.magnet, "sdmc:/switch/nxtor/downloads", settings))
            {
                refresh();
                open_downloads(app);
            }
        }

        App &app;
        const Game &game;
    };

    class GameDetailsPanel : public brls::Box
    {
    public:
        GameDetailsPanel(brls::Button *download, brls::Button *favorite)
            : brls::Box(brls::Axis::COLUMN), download(download), favorite(favorite) {}

        brls::View *getDefaultFocus() override
        {
            auto *focus = download->getDefaultFocus();
            return focus ? focus : favorite->getDefaultFocus();
        }

    private:
        brls::Button *download;
        brls::Button *favorite;
    };

    class GalleryArrow : public brls::Button
    {
    public:
        GalleryArrow(bool next, std::function<void()> action) : next(next)
        {
            setWidth(46);
            setHeight(46);
            registerAction(next ? "Next image" : "Previous image", brls::BUTTON_A,
                           [action = std::move(action)](brls::View *) {
                action();
                return true;
            }, true, brls::SOUND_CLICK);
        }

        void draw(NVGcontext *vg, float x, float y, float width, float height,
                  brls::Style style, brls::FrameContext *ctx) override
        {
            brls::Button::draw(vg, x, y, width, height, style, ctx);
            const float center_x = x + width / 2;
            const float center_y = y + height / 2;
            const float direction = next ? 1 : -1;
            nvgSave(vg);
            nvgBeginPath(vg);
            nvgMoveTo(vg, center_x - direction * 4, center_y - 8);
            nvgLineTo(vg, center_x + direction * 4, center_y);
            nvgLineTo(vg, center_x - direction * 4, center_y + 8);
            nvgStrokeColor(vg, a(ctx->theme["brls/text"]));
            nvgStrokeWidth(vg, 3);
            nvgLineCap(vg, NVG_ROUND);
            nvgLineJoin(vg, NVG_ROUND);
            nvgStroke(vg);
            nvgRestore(vg);
        }

    private:
        const bool next;
    };

    class GameColumns : public brls::Box
    {
    public:
        explicit GameColumns(GameDetailsPanel *details) : brls::Box(brls::Axis::ROW), details(details) {}
        brls::View *getDefaultFocus() override { return details->getDefaultFocus(); }

    private:
        GameDetailsPanel *details;
    };

    class GameActivity : public brls::Activity
    {
    public:
        GameActivity(App &app, const Game &game, GameDetails details, std::function<void()> refresh_favorites)
            : app(app), game(game), details(std::move(details)), refresh_favorites(std::move(refresh_favorites)),
              initially_favorite(is_favorite()) {}

        ~GameActivity() override
        {
            if (app.game_details == this)
                app.game_details = nullptr;
        }

        brls::View *createContentView() override
        {
            auto *content = new brls::Box(brls::Axis::COLUMN);
            auto *media = new brls::Box(brls::Axis::COLUMN);
            media->setWidthPercentage(64);
            media->setShrink(1);
            media->setMarginRight(24);
            auto *gallery = new brls::Box(brls::Axis::COLUMN);
            if (details.description.empty())
            {
                gallery->setHeight(435);
                gallery->setMaxHeightPercentage(90);
            }
            else
                gallery->setGrow(1);
            image = new ArtworkView(app.artwork);
            image->setGrow(1);
            gallery->addView(image);
            brls::Button *previous = nullptr, *next = nullptr;
            if (image_count() > 1)
            {
                previous = new GalleryArrow(false, [this] { turn(-1); });
                next = new GalleryArrow(true, [this] { turn(1); });
                previous->setPositionLeft(12);
                next->setPositionRight(12);
                for (auto *arrow : {previous, next})
                {
                    arrow->setPositionType(brls::PositionType::ABSOLUTE);
                    arrow->setPositionTopPercentage(50);
                    arrow->setTranslationY(-23);
                    gallery->addView(arrow);
                }
                previous->setCustomNavigationRoute(brls::FocusDirection::RIGHT, next);
                next->setCustomNavigationRoute(brls::FocusDirection::LEFT, previous);
            }
            media->addView(gallery);
            caption = label("", 16, true);
            caption->setHorizontalAlign(brls::HorizontalAlign::CENTER);
            caption->setMarginTop(8);
            media->addView(caption);
            brls::View *description = nullptr;
            if (!details.description.empty())
            {
                description = description_view(details.description);
                description->setMarginTop(12);
                description->setGrow(1);
            }

            download = new CatalogDownloadButton(app, game);
            favorite = button(is_favorite() ? "Remove from favorites" : "Add to favorites", [this] {
                const bool add = !is_favorite();
                if (app.catalog_view.set_favorite(game, add))
                    favorite->setText(add ? "Remove from favorites" : "Add to favorites");
                else
                    brls::Application::notify("Could not save favorites to microSD");
            });
            favorite->setMarginTop(8);
            auto *side = new GameDetailsPanel(download, favorite);
            auto *columns = new GameColumns(side);
            if (description)
                columns->setHeightPercentage(52);
            else
                columns->setGrow(1);
            columns->addView(media);
            if (next)
            {
                next->setCustomNavigationRoute(brls::FocusDirection::RIGHT, download);
                download->setCustomNavigationRoute(brls::FocusDirection::LEFT, next);
                favorite->setCustomNavigationRoute(brls::FocusDirection::LEFT, next);
                if (description)
                {
                    previous->setCustomNavigationRoute(brls::FocusDirection::DOWN, description);
                    next->setCustomNavigationRoute(brls::FocusDirection::DOWN, description);
                }
            }
            if (description)
                favorite->setCustomNavigationRoute(brls::FocusDirection::DOWN, description);
            side->setWidthPercentage(36);
            side->setShrink(1);
            auto *summary = new brls::Box(brls::Axis::COLUMN);
            summary->setPadding(18);
            summary->setCornerRadius(12);
            summary->setBackgroundColor(nvgRGBA(127, 127, 127, 28));
            summary->addView(label(game.size ? "Size: " + volume(game.size) : "Unknown size", 22, true));
            auto date = published_date(game.published);
            if (!date.empty())
            {
                auto *published = label("Published " + date, 16, true);
                published->setMarginTop(4);
                summary->addView(published);
            }
            summary->addView(download);
            summary->addView(favorite);
            side->addView(summary);
            columns->addView(side);
            content->addView(columns);
            if (description)
                content->addView(description);
            std::vector<std::string> image_urls;
            image_urls.reserve(image_count());
            if (!game.poster.empty())
                image_urls.push_back(game.poster);
            image_urls.insert(image_urls.end(), details.screenshots.begin(), details.screenshots.end());
            image->loadGallery(image_urls);
            showImage();
            Hints hints;
            if (image_count() > 1)
                hints.emplace_back("L / R", "Images");
            hints.emplace_back("Y", "Downloads");
            hints.emplace_back("B", "Back");
            return frame(game.title, content, std::move(hints), 10, nullptr, 30, 36);
        }

        void onContentAvailable() override
        {
            app.game_details = this;
            registerAction("Back", brls::BUTTON_B, [this](brls::View *) {
                close_screen("game", initially_favorite != is_favorite()
                    ? refresh_favorites : std::function<void()>());
                return true;
            }, true, brls::SOUND_BACK);
            registerAction("Downloads", brls::BUTTON_Y, [this](brls::View *)
                           { open_downloads(app); return true; });
            registerAction("Previous image", brls::BUTTON_LB, [this](brls::View *)
                           { return turn(-1); });
            registerAction("Next image", brls::BUTTON_RB, [this](brls::View *)
                           { return turn(1); });
        }

        void refresh_download() { download->refresh(); }

    private:
        bool is_favorite() const { return app.catalog_view.favorites.count(game.favorite_id) != 0; }

        size_t image_count() const { return details.screenshots.size() + !game.poster.empty(); }

        bool turn(int direction)
        {
            const size_t count = image_count();
            if (count < 2)
                return false;
            selected = direction < 0 ? (selected + count - 1) % count : (selected + 1) % count;
            showImage();
            return true;
        }

        void showImage()
        {
            if (image_count() == 0)
            {
                caption->setText("No images");
            }
            else
            {
                const bool cover = !game.poster.empty() && selected == 0;
                caption->setText(std::string(cover ? "Cover" : "Screenshot") + "   ·   "
                                 + std::to_string(selected + 1) + " / " + std::to_string(image_count()));
            }
            image->showGalleryImage(selected);
        }

        App &app;
        const Game game;
        const GameDetails details;
        std::function<void()> refresh_favorites;
        const bool initially_favorite;
        size_t selected = 0;
        ArtworkView *image = nullptr;
        brls::Label *caption = nullptr;
        CatalogDownloadButton *download = nullptr;
        brls::Button *favorite = nullptr;
    };

    void open_game(App &app, const Game &game, std::function<void()> refresh_favorites)
    {
        auto details = app.catalog.details(game);
        if (!details)
            brls::Application::notify("Could not read game details");
        brls::Application::pushActivity(new GameActivity(app, game, details ? std::move(*details) : GameDetails{},
                                                        std::move(refresh_favorites)));
    }

    void refresh_game_download(App &app)
    {
        if (app.game_details)
            app.game_details->refresh_download();
    }
} // namespace ui
