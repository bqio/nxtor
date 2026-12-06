#include "remote_catalog.hpp"
#include "diagnostics/diagnostics.hpp"

#include <curl/curl.h>
#include <switch.h>

#include <cerrno>
#include <cstdio>
#include <memory>
#include <unistd.h>
#include <utility>

extern "C" {
#include "platform/storage.h"
}

namespace
{
    constexpr char cache_directory[] = "sdmc:/switch/nxtor/catalog-cache";

    struct PendingFile {
        std::string path;
        ~PendingFile() { std::remove(path.c_str()); }
    };

    struct Download {
        std::FILE *file;
        size_t remaining;
        bool too_large = false;
    };

    size_t receive_catalog(char *data, size_t size, size_t count, void *context)
    {
        auto &download = *static_cast<Download *>(context);
        if (size && count > download.remaining / size)
        {
            download.too_large = true;
            return 0;
        }
        const auto written = std::fwrite(data, 1, size * count, download.file);
        download.remaining -= written;
        return written;
    }

    int cancel_download(void *context, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
    {
        return static_cast<const std::atomic_bool *>(context)->load(std::memory_order_relaxed);
    }
}

RemoteCatalog::RemoteCatalog(std::string url) : url(std::move(url))
{
    if (this->url.empty())
        return;
    unsigned char hash[SHA256_HASH_SIZE];
    sha256CalculateHash(hash, this->url.data(), this->url.size());
    constexpr char hex[] = "0123456789abcdef";
    key.reserve(sizeof hash * 2);
    for (auto byte : hash)
    {
        key += hex[byte >> 4];
        key += hex[byte & 15];
    }
}

std::string RemoteCatalog::cache_path(unsigned slot) const
{
    return std::string(cache_directory) + "/" + key + "." + std::to_string(slot) + ".json";
}

bool RemoteCatalog::load_cache(Catalog &catalog, const std::atomic_bool &cancelled)
{
    for (unsigned slot = 0; slot < 2 && !cancelled.load(std::memory_order_relaxed); ++slot)
    {
        const auto path = cache_path(slot);
        if (catalog.load(path, cancelled, true, version) == CatalogLoad::Ready)
        {
            version = catalog.version;
            active_slot = slot;
            struct stat info{};
            updated_at = storage_stat(path.c_str(), &info) ? 0 : info.st_mtime;
        }
    }
    return version != 0;
}

CatalogLoad RemoteCatalog::refresh(Catalog &catalog, bool networking, const std::atomic_bool &cancelled)
{
    if (!networking)
        return CatalogLoad::NetworkError;
    if (cancelled.load(std::memory_order_relaxed))
        return CatalogLoad::Cancelled;
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    if (!curl)
        return CatalogLoad::NetworkError;
    if (!storage_mkdirs(cache_directory))
        return CatalogLoad::CacheError;

    const unsigned slot = 1 - active_slot;
    const auto destination = cache_path(slot);
    const PendingFile pending{destination + ".tmp"};
    auto *file = std::fopen(pending.path.c_str(), "wb");
    if (!file)
        return CatalogLoad::CacheError;

    Download download{file, Catalog::max_file_size};
    auto *request = curl.get();
    curl_easy_setopt(request, CURLOPT_URL, url.c_str());
    constexpr char ca_file[] = "sdmc:/switch/nxtor/cacert.pem";
    if (storage_is_file(ca_file))
        curl_easy_setopt(request, CURLOPT_CAINFO, ca_file);
    curl_easy_setopt(request, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    curl_easy_setopt(request, CURLOPT_REDIR_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    curl_easy_setopt(request, CURLOPT_DISALLOW_USERNAME_IN_URL, 1L);
    curl_easy_setopt(request, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(request, CURLOPT_MAXREDIRS, 4L);
    curl_easy_setopt(request, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(request, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(request, CURLOPT_CONNECTTIMEOUT, 6L);
    curl_easy_setopt(request, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(request, CURLOPT_USERAGENT, "nxtor/0.1");
    curl_easy_setopt(request, CURLOPT_MAXFILESIZE, static_cast<long>(Catalog::max_file_size));
    curl_easy_setopt(request, CURLOPT_WRITEFUNCTION, receive_catalog);
    curl_easy_setopt(request, CURLOPT_WRITEDATA, &download);
    curl_easy_setopt(request, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(request, CURLOPT_XFERINFOFUNCTION, cancel_download);
    curl_easy_setopt(request, CURLOPT_XFERINFODATA, &cancelled);

    const auto result = curl_easy_perform(request);
    long status = 0;
    curl_easy_getinfo(request, CURLINFO_RESPONSE_CODE, &status);
    const bool saved = !std::ferror(file) && std::fflush(file) == 0 && fsync(fileno(file)) == 0;
    const bool closed = std::fclose(file) == 0;
    diagnostics_log("catalog: HTTP curl=%d status=%ld bytes=%zu", result, status,
                    Catalog::max_file_size - download.remaining);
    if (cancelled.load(std::memory_order_relaxed))
        return CatalogLoad::Cancelled;
    if (download.too_large || result == CURLE_FILESIZE_EXCEEDED)
        return CatalogLoad::TooLarge;
    if (!saved || !closed || result == CURLE_WRITE_ERROR)
        return CatalogLoad::CacheError;
    if (result != CURLE_OK || status < 200 || status >= 300 || status == 206)
        return CatalogLoad::NetworkError;

    const auto loaded = catalog.load(pending.path, cancelled, true, version);
    if (loaded != CatalogLoad::Ready)
        return loaded;
    if (cancelled.load(std::memory_order_relaxed))
        return CatalogLoad::Cancelled;
    // Install into the other slot so the current catalog survives an interrupted write.
    if ((std::remove(destination.c_str()) != 0 && errno != ENOENT)
        || std::rename(pending.path.c_str(), destination.c_str()) != 0)
        return CatalogLoad::CacheError;

    version = catalog.version;
    active_slot = slot;
    updated_at = std::time(nullptr);
    return CatalogLoad::Ready;
}
