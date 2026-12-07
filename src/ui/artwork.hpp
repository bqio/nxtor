#pragma once

#include <borealis.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class ArtworkLoader {
public:
    enum class Size { Full, Thumbnail };
    struct Request;

    explicit ArtworkLoader(bool networking);
    ~ArtworkLoader();
    ArtworkLoader(const ArtworkLoader &) = delete;
    ArtworkLoader &operator=(const ArtworkLoader &) = delete;
    std::shared_ptr<Request> load(const std::string &url, Size size);
    void prioritize(const std::shared_ptr<Request> &request);
    bool clear_image_cache();
    std::optional<uint64_t> image_cache_used() const;
    static uint64_t image_cache_limit();
    std::optional<bool> take_cache_clear_result();

private:
    struct State;
    std::unique_ptr<State> state;
};

class ArtworkView : public brls::Label {
public:
    explicit ArtworkView(ArtworkLoader &loader, ArtworkLoader::Size size = ArtworkLoader::Size::Full);
    ~ArtworkView() override;
    void showImage(const std::string &url);
    void loadGallery(const std::vector<std::string> &urls);
    void showGalleryImage(size_t index);
    void cancelGallery();
    void draw(NVGcontext *vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext *ctx) override;

private:
    struct GalleryImage {
        std::string url;
        std::shared_ptr<ArtworkLoader::Request> request;
    };

    void clearImage();
    void clearGallery();
    void prefetchGalleryNeighbors();
    void requestImage();
    void showRequest(std::shared_ptr<ArtworkLoader::Request> request);
    ArtworkLoader &loader;
    const ArtworkLoader::Size size;
    std::string displayed_url;
    std::shared_ptr<ArtworkLoader::Request> pending;
    std::vector<GalleryImage> gallery;
    std::optional<size_t> gallery_index;
    bool deferred = false;
    int texture = 0, image_width = 0, image_height = 0;
};
