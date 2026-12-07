#include "artwork.hpp"
#include "diagnostics/diagnostics.hpp"

#include <curl/curl.h>
#include <nanovg/stb_image.h>
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <list>
#include <string_view>
#include <unordered_map>
#include <unistd.h>
#include <utility>
#include <vector>

extern "C"
{
#include "platform/runtime.h"
#include "platform/storage.h"
}

struct ImagePixels
{
    std::unique_ptr<unsigned char, decltype(&stbi_image_free)> data{nullptr, stbi_image_free};
    int width = 0, height = 0;
};

struct ArtworkLoader::Request
{
    Request(const std::string &address, Size requested_size) : url(address), size(requested_size) {}

    const std::string url;
    const Size size;
    std::atomic<bool> cancelled{false};
    std::atomic<bool> done{false};
    std::shared_ptr<const ImagePixels> pixels;
    std::string error;
};

namespace
{

    constexpr size_t max_download = 4 * 1024 * 1024;
    constexpr int max_pixels = 4096 * 1024;
    constexpr int thumbnail_width = 320, thumbnail_height = 180;
    constexpr int detail_width = 512, detail_height = 288;
    constexpr size_t thumbnail_cache_size = 24;
    constexpr size_t disk_cache_limit = 4ULL * 1024 * 1024 * 1024;
    constexpr char cache_directory[] = "sdmc:/switch/nxtor/covers-v1";
    constexpr char cache_temp[] = "sdmc:/switch/nxtor/covers-v1/.pending";

    struct ImageSize { int width, height; };
    constexpr ImageSize legacy_detail_limit{768, 432};

    ImageSize image_limit(ArtworkLoader::Size size)
    {
        return size == ArtworkLoader::Size::Thumbnail ? ImageSize{thumbnail_width, thumbnail_height}
                                                       : ImageSize{detail_width, detail_height};
    }

    std::string artwork_key(const ArtworkLoader::Request &request)
    {
        unsigned char digest[SHA256_HASH_SIZE];
        const auto source = request.size == ArtworkLoader::Size::Thumbnail
            ? request.url : "detail-v1:" + request.url;
        sha256CalculateHash(digest, source.data(), source.size());
        constexpr char hex[] = "0123456789abcdef";
        std::string name;
        name.reserve(sizeof digest * 2 + 5);
        for (auto byte : digest)
        {
            name += hex[byte >> 4];
            name += hex[byte & 15];
        }
        return name + ".rgba";
    }

    class ArtworkDiskCache
    {
    public:
        void index()
        {
            if (indexed)
                return;
            indexed = true;
            if (!storage_mkdirs(cache_directory))
                return;
            DIR *dir = opendir(cache_directory);
            if (!dir)
                return;
            enabled = true;
            unlink(cache_temp);
            while (const auto *item = readdir(dir))
            {
                std::string name(item->d_name);
                if (name.size() != SHA256_HASH_SIZE * 2 + 5
                    || name.compare(SHA256_HASH_SIZE * 2, 5, ".rgba") != 0
                    || name.find_first_not_of("0123456789abcdef") != SHA256_HASH_SIZE * 2)
                    continue;
                struct stat info{};
                if (storage_stat(path(name).c_str(), &info) == 0 && S_ISREG(info.st_mode) && info.st_size >= 0)
                {
                    add(std::move(name), static_cast<size_t>(info.st_size), info.st_mtime);
                }
            }
            closedir(dir);
            entries.sort([](const Entry &a, const Entry &b) { return a.modified < b.modified; });
            trim(disk_cache_limit);
        }

        int64_t used_bytes() const { return enabled ? static_cast<int64_t>(total) : -1; }
        bool needs_index() const { return !indexed; }

        std::shared_ptr<ImagePixels> read(const std::string &key, ImageSize limit)
        {
            const auto target = path(key);
            const int fd = open(target.c_str(), O_RDONLY);
            if (fd < 0)
            {
                if (indexed && errno == ENOENT)
                {
                    const auto entry = find(key);
                    if (entry != entries.end())
                        erase(entry);
                }
                return nullptr;
            }
            const auto entry = find(key);
            struct stat info{};
            uint32_t header[3]{};
            std::shared_ptr<ImagePixels> image;
            if (fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && storage_read(fd, header, sizeof header)
                && header[0] > 0 && header[0] <= static_cast<uint32_t>(limit.width)
                && header[1] > 0 && header[1] <= static_cast<uint32_t>(limit.height))
            {
                const size_t size = 4 * header[0] * header[1];
                if (info.st_size == static_cast<off_t>(sizeof header + size))
                {
                    image = std::make_shared<ImagePixels>();
                    image->width = header[0];
                    image->height = header[1];
                    image->data.reset(static_cast<unsigned char *>(std::malloc(size)));
                    if (!image->data || !storage_read(fd, image->data.get(), size)
                        || crc32(0, image->data.get(), size) != header[2])
                        image.reset();
                }
            }
            close(fd);
            if (image)
            {
                if (entry != entries.end())
                    entries.splice(entries.end(), entries, entry);
                else if (enabled)
                {
                    add(key, static_cast<size_t>(info.st_size), info.st_mtime);
                    trim(disk_cache_limit);
                }
            }
            else if (entry != entries.end())
                erase(entry);
            else
                unlink(target.c_str());
            return image;
        }

        void write(const std::string &key, const ImagePixels &image)
        {
            index();
            if (!enabled || find(key) != entries.end())
                return;
            const size_t size = 4 * image.width * image.height;
            const uint32_t header[] = {static_cast<uint32_t>(image.width), static_cast<uint32_t>(image.height),
                                      static_cast<uint32_t>(crc32(0, image.data.get(), size))};
            const size_t file_size = sizeof header + size;
            if (!trim(disk_cache_limit - file_size))
                return;
            const auto target = path(key);
            const int fd = open(cache_temp, O_WRONLY | O_CREAT | O_EXCL, 0666);
            if (fd < 0)
                return;
            const bool written = storage_write(fd, header, sizeof header) && storage_write(fd, image.data.get(), size);
            const bool closed = close(fd) == 0;
            if (written && closed && rename(cache_temp, target.c_str()) == 0)
            {
                add(key, file_size, 0);
            }
            else
                unlink(cache_temp);
        }

        bool clear()
        {
            index();
            bool success = enabled;
            for (auto it = entries.begin(); it != entries.end();)
                success = erase(it++) && success;
            return success;
        }

    private:
        struct Entry { std::string name; size_t size; time_t modified; };
        std::list<Entry> entries;
        std::unordered_map<std::string_view, std::list<Entry>::iterator> entries_by_name;
        size_t total = 0;
        bool indexed = false;
        bool enabled = false;

        static std::string path(const std::string &key) { return std::string(cache_directory) + "/" + key; }

        std::list<Entry>::iterator find(const std::string &key)
        {
            const auto found = entries_by_name.find(key);
            return found == entries_by_name.end() ? entries.end() : found->second;
        }

        void add(std::string name, size_t size, time_t modified)
        {
            const auto entry = entries.insert(entries.end(), {std::move(name), size, modified});
            entries_by_name.emplace(entry->name, entry);
            total += size;
        }

        bool erase(std::list<Entry>::iterator entry)
        {
            if (unlink(path(entry->name).c_str()) != 0 && errno != ENOENT)
                return false;
            total -= entry->size;
            entries_by_name.erase(entry->name);
            entries.erase(entry);
            return true;
        }

        bool trim(size_t limit)
        {
            while (total > limit && !entries.empty())
                if (!erase(entries.begin()))
                    return false;
            return total <= limit;
        }
    };

    size_t receive_image(char *data, size_t size, size_t count, void *context)
    {
        auto &bytes = *static_cast<std::vector<unsigned char> *>(context);
        size_t length = size * count;
        if (length > max_download - bytes.size())
        {
            return 0;
        }
        bytes.insert(bytes.end(), data, data + length);
        return length;
    }

    int cancel_image(void *context, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
    {
        return static_cast<ArtworkLoader::Request *>(context)->cancelled.load();
    }

    struct ImageResponse
    {
        std::vector<unsigned char> bytes;
        CURLcode result = CURLE_OK;
        long status = 0;
    };

    ImageResponse fetch_image(CURL *curl, ArtworkLoader::Request &request)
    {
        ImageResponse response;
        curl_easy_reset(curl);
        curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
        constexpr char ca_file[] = "sdmc:/switch/nxtor/cacert.pem";
        if (storage_is_file(ca_file))
            curl_easy_setopt(curl, CURLOPT_CAINFO, ca_file);
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
        curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
        curl_easy_setopt(curl, CURLOPT_DISALLOW_USERNAME_IN_URL, 1L);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 4L);
        curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 6000L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, request.size == ArtworkLoader::Size::Thumbnail ? 8000L : 12000L);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "nxtor/0.1");
        curl_easy_setopt(curl, CURLOPT_MAXFILESIZE, static_cast<long>(max_download));
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, receive_image);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response.bytes);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, cancel_image);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &request);
        response.result = curl_easy_perform(curl);
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.status);
        return response;
    }

    std::shared_ptr<ImagePixels> downscale(std::shared_ptr<ImagePixels> image, ImageSize limit)
    {
        if (image->width <= limit.width && image->height <= limit.height)
            return image;
        auto scaled = std::make_shared<ImagePixels>();
        float scale = std::min(static_cast<float>(limit.width) / image->width,
                               static_cast<float>(limit.height) / image->height);
        scaled->width = std::max(1, static_cast<int>(image->width * scale));
        scaled->height = std::max(1, static_cast<int>(image->height * scale));
        scaled->data.reset(static_cast<unsigned char *>(std::malloc(4 * scaled->width * scaled->height)));
        if (!scaled->data)
            return nullptr;
        for (int y = 0; y < scaled->height; ++y)
        {
            int source_y = (2 * y + 1) * image->height / (2 * scaled->height);
            for (int x = 0; x < scaled->width; ++x)
            {
                int source_x = (2 * x + 1) * image->width / (2 * scaled->width);
                std::memcpy(scaled->data.get() + 4 * (y * scaled->width + x),
                            image->data.get() + 4 * (source_y * image->width + source_x), 4);
            }
        }
        return scaled;
    }

    std::shared_ptr<const ImagePixels> decode_image(const ArtworkLoader::Request &request,
                                                    const std::vector<unsigned char> &bytes)
    {
        int width, height, channels;
        if (bytes.empty() || request.cancelled.load() || !stbi_info_from_memory(bytes.data(), bytes.size(), &width, &height, &channels) || width <= 0 || height <= 0 || width > 4096 || height > 4096 || width > max_pixels / height)
        {
            return nullptr;
        }
        auto image = std::make_shared<ImagePixels>();
        image->data.reset(stbi_load_from_memory(bytes.data(), bytes.size(), &image->width, &image->height,
                                                &channels, 4));
        if (!image->data)
            return nullptr;
        return downscale(std::move(image), image_limit(request.size));
    }

    std::string image_error(const ImageResponse &response)
    {
        switch (response.result)
        {
        case CURLE_OPERATION_TIMEDOUT:
            return "Request timed out";
        case CURLE_COULDNT_RESOLVE_HOST:
        case CURLE_COULDNT_RESOLVE_PROXY:
            return "DNS lookup failed";
        case CURLE_COULDNT_CONNECT:
            return "Connection failed";
        case CURLE_SSL_CONNECT_ERROR:
        case CURLE_PEER_FAILED_VERIFICATION:
        case CURLE_SSL_CACERT_BADFILE:
            return "HTTPS error";
        case CURLE_HTTP_RETURNED_ERROR:
            return "HTTP " + std::to_string(response.status);
        case CURLE_FILESIZE_EXCEEDED:
            return "Image is too large";
        case CURLE_OK:
            return "Unsupported image format";
        default:
            return "Download failed (" + std::to_string(response.result) + ")";
        }
    }

    void load_image(CURL *curl, ArtworkLoader::Request &request)
    {
        auto response = fetch_image(curl, request);
        if (response.result == CURLE_OK)
        {
            request.pixels = decode_image(request, response.bytes);
        }
        if (!request.pixels && !request.cancelled.load())
        {
            request.error = image_error(response);
            diagnostics_log("artwork failed kind=%s curl=%d http=%ld bytes=%zu",
                            request.size == ArtworkLoader::Size::Thumbnail ? "cover" : "detail",
                            static_cast<int>(response.result), response.status, response.bytes.size());
        }
    }

} // namespace

struct ArtworkLoader::State
{
    Mutex lock;
    CondVar wake;
    std::deque<std::shared_ptr<Request>> queued;
    std::shared_ptr<Request> active;
    bool stopping = false;
    bool networking = false;
    bool clear_pending = false;
    std::atomic<int> clear_result{0};
    std::atomic<int64_t> cache_used{-1};
    Worker *worker = nullptr;

    static void run(void *context)
    {
        auto &self = *static_cast<State *>(context);
        std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(
            self.networking ? curl_easy_init() : nullptr, curl_easy_cleanup);
        if (self.networking && !curl)
            diagnostics_log("artwork: curl_easy_init failed");
        ArtworkDiskCache disk_cache;
        bool index_when_idle = false;
        std::list<std::pair<std::string, std::shared_ptr<const ImagePixels>>> thumbnails;
        mutexLock(&self.lock);
        while (!self.stopping)
        {
            while (self.queued.empty() && !self.clear_pending && !self.stopping)
            {
                if (index_when_idle)
                {
                    index_when_idle = false;
                    mutexUnlock(&self.lock);
                    disk_cache.index();
                    self.cache_used.store(disk_cache.used_bytes());
                    mutexLock(&self.lock);
                }
                else
                    condvarWait(&self.wake, &self.lock);
            }
            if (self.stopping)
            {
                break;
            }
            if (self.clear_pending)
            {
                self.clear_pending = false;
                mutexUnlock(&self.lock);
                thumbnails.clear();
                const bool cleared = disk_cache.clear();
                self.cache_used.store(disk_cache.used_bytes());
                self.clear_result.store(cleared ? 1 : -1);
                mutexLock(&self.lock);
                continue;
            }
            auto job = std::move(self.queued.front());
            self.queued.pop_front();
            self.active = job;
            mutexUnlock(&self.lock);
            std::string key;
            bool cache_download = false;
            if (!job->cancelled.load())
            {
                if (job->size == Size::Thumbnail)
                {
                    auto cached = std::find_if(thumbnails.begin(), thumbnails.end(), [&](const auto &entry)
                                               { return entry.first == job->url; });
                    if (cached != thumbnails.end())
                    {
                        job->pixels = cached->second;
                        thumbnails.splice(thumbnails.begin(), thumbnails, cached);
                    }
                }
                if (!job->pixels)
                {
                    key = artwork_key(*job);
                    const auto limit = image_limit(job->size);
                    auto cached = disk_cache.read(key, job->size == Size::Full ? legacy_detail_limit : limit);
                    if (cached)
                        job->pixels = downscale(std::move(cached), limit);
                    if (!job->pixels && curl && !job->cancelled.load())
                    {
                        load_image(curl.get(), *job);
                        cache_download = job->pixels != nullptr;
                    }
                    self.cache_used.store(disk_cache.used_bytes());
                    if (job->size == Size::Thumbnail && job->pixels && !job->cancelled.load())
                    {
                        thumbnails.emplace_front(job->url, job->pixels);
                        if (thumbnails.size() > thumbnail_cache_size)
                            thumbnails.pop_back();
                    }
                }
                if (!job->pixels && !curl)
                    job->error = "Network unavailable";
            }
            job->done.store(true);
            if (cache_download && !job->cancelled.load())
            {
                disk_cache.write(key, *job->pixels);
                self.cache_used.store(disk_cache.used_bytes());
            }
            index_when_idle = disk_cache.needs_index();
            mutexLock(&self.lock);
            self.active.reset();
        }
        mutexUnlock(&self.lock);
    }
};

ArtworkLoader::ArtworkLoader(bool networking) : state(std::make_unique<State>())
{
    mutexInit(&state->lock);
    condvarInit(&state->wake);
    state->networking = networking;
    state->worker = worker_start(State::run, state.get());
    if (!state->worker)
        diagnostics_log("artwork: could not start worker");
}

bool ArtworkLoader::clear_image_cache()
{
    if (!state->worker)
        return false;
    mutexLock(&state->lock);
    state->clear_pending = true;
    condvarWakeAll(&state->wake);
    mutexUnlock(&state->lock);
    return true;
}

std::optional<uint64_t> ArtworkLoader::image_cache_used() const
{
    const auto used = state->cache_used.load();
    if (used < 0)
        return std::nullopt;
    return static_cast<uint64_t>(used);
}

uint64_t ArtworkLoader::image_cache_limit() { return disk_cache_limit; }

std::optional<bool> ArtworkLoader::take_cache_clear_result()
{
    const int result = state->clear_result.exchange(0);
    return result == 0 ? std::nullopt : std::optional<bool>(result > 0);
}

ArtworkLoader::~ArtworkLoader()
{
    mutexLock(&state->lock);
    state->stopping = true;
    if (state->active)
    {
        state->active->cancelled.store(true);
    }
    condvarWakeAll(&state->wake);
    mutexUnlock(&state->lock);
    worker_join(state->worker);
}

std::shared_ptr<ArtworkLoader::Request> ArtworkLoader::load(const std::string &url, Size size)
{
    if (!state->worker || (url.compare(0, 8, "https://") != 0 && url.compare(0, 7, "http://") != 0))
    {
        return nullptr;
    }
    auto job = std::make_shared<Request>(url, size);
    mutexLock(&state->lock);
    auto &queued = state->queued;
    queued.erase(std::remove_if(queued.begin(), queued.end(), [](const auto &request)
                                { return request->cancelled.load(); }),
                 queued.end());
    if (size == Size::Full)
    {
        const auto first_thumbnail = std::find_if(queued.begin(), queued.end(), [](const auto &request)
                                                   { return request->size == Size::Thumbnail; });
        queued.insert(first_thumbnail, job);
    }
    else
        queued.push_back(job);
    condvarWakeAll(&state->wake);
    mutexUnlock(&state->lock);
    return job;
}

void ArtworkLoader::prioritize(const std::shared_ptr<Request> &request)
{
    if (!request || request->done.load())
        return;
    mutexLock(&state->lock);
    auto &queued = state->queued;
    const auto position = std::find(queued.begin(), queued.end(), request);
    if (position != queued.end())
        std::rotate(queued.begin(), position, position + 1);
    mutexUnlock(&state->lock);
}

ArtworkView::ArtworkView(ArtworkLoader &loader, ArtworkLoader::Size size) : loader(loader), size(size)
{
    setFontSize(size == ArtworkLoader::Size::Thumbnail ? 14 : 18);
    setHorizontalAlign(brls::HorizontalAlign::CENTER);
    setVerticalAlign(brls::VerticalAlign::CENTER);
    setBackgroundColor(nvgRGBA(127, 127, 127, 25));
    setText(size == ArtworkLoader::Size::Thumbnail ? "No Image" : "Image unavailable");
}

ArtworkView::~ArtworkView()
{
    clearImage();
    clearGallery();
}

void ArtworkView::clearImage()
{
    if (pending)
    {
        if (gallery.empty())
            pending->cancelled.store(true);
        pending.reset();
    }
    if (texture)
    {
        nvgDeleteImage(brls::Application::getNVGContext(), texture);
        texture = 0;
    }
}

void ArtworkView::clearGallery()
{
    for (const auto &image : gallery)
        if (image.request && !image.request->done.load())
            image.request->cancelled.store(true);
    gallery.clear();
    gallery_index.reset();
}

void ArtworkView::loadGallery(const std::vector<std::string> &urls)
{
    clearImage();
    clearGallery();
    deferred = false;
    displayed_url.clear();
    gallery.reserve(urls.size());
    for (const auto &url : urls)
        gallery.push_back({url, nullptr});
}

void ArtworkView::showGalleryImage(size_t index)
{
    if (index >= gallery.size())
    {
        clearImage();
        clearGallery();
        showRequest(nullptr);
        return;
    }

    gallery_index = index;
    const size_t count = gallery.size();
    const size_t previous = (index + count - 1) % count;
    const size_t next = (index + 1) % count;
    for (size_t i = 0; i < count; ++i)
    {
        auto &request = gallery[i].request;
        if (!request || i == index)
            continue;
        if (!request->done.load())
        {
            request->cancelled.store(true);
            request.reset();
        }
        else if (i != previous && i != next)
        {
            request.reset();
        }
    }

    auto &request = gallery[index].request;
    if (!request)
        request = loader.load(gallery[index].url, size);
    loader.prioritize(request);
    if (!request)
        clearImage();
    showRequest(request);
    if (!request)
        prefetchGalleryNeighbors();
}

void ArtworkView::prefetchGalleryNeighbors()
{
    const size_t count = gallery.size();
    if (!gallery_index || count < 2)
        return;
    const size_t index = *gallery_index;
    for (const size_t neighbor : {(index + 1) % count, (index + count - 1) % count})
    {
        auto &image = gallery[neighbor];
        if (!image.request)
            image.request = loader.load(image.url, size);
    }
}

void ArtworkView::cancelGallery()
{
    clearImage();
    clearGallery();
}

void ArtworkView::showImage(const std::string &url)
{
    if (size == ArtworkLoader::Size::Thumbnail && url == displayed_url
        && (deferred || pending || texture || url.empty()))
    {
        return;
    }
    clearImage();
    clearGallery();
    displayed_url = url;
    deferred = size == ArtworkLoader::Size::Thumbnail && !url.empty();
    if (!deferred)
        requestImage();
}

void ArtworkView::requestImage()
{
    deferred = false;
    showRequest(loader.load(displayed_url, size));
}

void ArtworkView::showRequest(std::shared_ptr<ArtworkLoader::Request> request)
{
    pending = std::move(request);
    if (pending)
        setBackground(brls::ViewBackground::NONE);
    else
        setBackgroundColor(nvgRGBA(127, 127, 127, 25));
    if (size == ArtworkLoader::Size::Thumbnail)
    {
        setText(pending ? "" : displayed_url.empty() ? "No Image" : "Could not load cover");
    }
    else
    {
        setText(pending ? "Loading image…" : "Image unavailable");
    }
}

void ArtworkView::draw(NVGcontext *vg, float x, float y, float width, float height,
                       brls::Style style, brls::FrameContext *ctx)
{
    // Borealis culls this leaf view before calling draw on offscreen covers.
    if (deferred)
        requestImage();
    if (pending && pending->done.load())
    {
        if (pending->pixels)
        {
            const auto &pixels = *pending->pixels;
            if (texture && image_width == pixels.width && image_height == pixels.height)
                nvgUpdateImage(vg, texture, pixels.data.get());
            else
            {
                if (texture)
                    nvgDeleteImage(vg, texture);
                image_width = pixels.width;
                image_height = pixels.height;
                texture = nvgCreateImageRGBA(vg, image_width, image_height, 0, pixels.data.get());
            }
            if (!texture)
                diagnostics_log("artwork: texture allocation failed kind=%s size=%dx%d",
                                size == ArtworkLoader::Size::Thumbnail ? "cover" : "detail", image_width, image_height);
        }
        else if (texture)
        {
            nvgDeleteImage(vg, texture);
            texture = 0;
        }
        if (!texture)
        {
            setText(pending->error.empty() ? "Image unavailable" : pending->error);
        }
        pending.reset();
        prefetchGalleryNeighbors();
        if (texture && size == ArtworkLoader::Size::Full)
            setBackground(brls::ViewBackground::NONE);
        else
            setBackgroundColor(nvgRGBA(127, 127, 127, 25));
    }
    if (pending)
    {
        constexpr uint64_t pulse_ms = 2000;
        const float phase = static_cast<float>(monotonic_ms() % pulse_ms) / pulse_ms;
        NVGcolor color = ctx->theme["brls/text"];
        color.a = 0.12f + 0.04f * std::cos(6.2831853f * phase);
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, width, height, 8);
        nvgFillColor(vg, a(color));
        nvgFill(vg);
        if (size == ArtworkLoader::Size::Full)
            brls::Label::draw(vg, x, y, width, height, style, ctx);
        return;
    }
    if (!texture)
    {
        brls::Label::draw(vg, x, y, width, height, style, ctx);
        return;
    }

    const float scale = std::min(width / image_width, height / image_height);
    const float image_w = scale * image_width;
    const float image_h = scale * image_height;
    const float image_x = x + (width - image_w) / 2;
    const float image_y = y + (height - image_h) / 2;
    nvgBeginPath(vg);
    nvgRoundedRect(vg, image_x, image_y, image_w, image_h, 8);
    nvgFillPaint(vg, a(nvgImagePattern(vg, image_x, image_y, image_w, image_h, 0, texture, 1)));
    nvgFill(vg);
}
