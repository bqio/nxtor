#include "remote_catalog.hpp"
#include "diagnostics/diagnostics.hpp"

#include <curl/curl.h>
#include <switch.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <memory>
#include <optional>
#include <string_view>
#include <strings.h>
#include <unistd.h>
#include <utility>

extern "C" {
#include "platform/storage.h"
}

namespace
{
    constexpr char cache_directory[] = "sdmc:/switch/nxtor/catalog-cache";
    constexpr size_t max_etag_size = 512;

    void skip_json_space(std::string_view &input)
    {
        input.remove_prefix(std::min(input.size(), input.find_first_not_of(" \t\r\n")));
    }

    // A missing file has no value. Zero means the slot needs a full parse to identify its version.
    std::optional<uint64_t> cache_version_hint(const std::string &path)
    {
        auto *file = std::fopen(path.c_str(), "rb");
        if (!file)
        {
            if (errno == ENOENT || errno == ENOTDIR)
                return std::nullopt;
            return 0;
        }
        char buffer[128];
        const auto size = std::fread(buffer, 1, sizeof buffer, file);
        const bool ok = !std::ferror(file);
        std::fclose(file);
        if (!ok)
            return 0;

        std::string_view input(buffer, size);
        if (input.substr(0, 3) == "\xef\xbb\xbf")
            input.remove_prefix(3);
        const auto take = [&](std::string_view token) {
            skip_json_space(input);
            if (input.substr(0, token.size()) != token)
                return false;
            input.remove_prefix(token.size());
            return true;
        };
        if (!take("{") || !take("\"version\"") || !take(":"))
            return 0;
        skip_json_space(input);
        if (input.empty() || input.front() < '1' || input.front() > '9')
            return 0;
        uint64_t version = 0;
        const auto end = input.data() + input.size();
        const auto parsed = std::from_chars(input.data(), end, version);
        if (parsed.ec != std::errc{})
            return 0;
        input.remove_prefix(static_cast<size_t>(parsed.ptr - input.data()));
        skip_json_space(input);
        return !input.empty() && (input.front() == ',' || input.front() == '}') ? version : 0;
    }

    bool valid_etag(std::string_view value)
    {
        if (value.size() > max_etag_size)
            return false;
        if (value.substr(0, 2) == "W/")
            value.remove_prefix(2);
        if (value.size() < 2 || value.front() != '"' || value.back() != '"')
            return false;
        value.remove_prefix(1);
        value.remove_suffix(1);
        return std::all_of(value.begin(), value.end(), [](unsigned char ch) {
            return ch >= 0x21 && ch <= 0x7e && ch != '"';
        });
    }

    std::string read_etag(const std::string &path)
    {
        auto *file = std::fopen(path.c_str(), "rb");
        if (!file)
            return {};
        char buffer[max_etag_size + 1];
        const auto size = std::fread(buffer, 1, sizeof buffer, file);
        const bool ok = !std::ferror(file);
        std::fclose(file);
        const std::string_view value(buffer, size);
        return ok && valid_etag(value) ? std::string(value) : std::string{};
    }

    struct PendingFile {
        std::string path;
        bool created = false;
        ~PendingFile() { if (created) std::remove(path.c_str()); }
    };

    struct Download {
        PendingFile &pending;
        size_t remaining;
        std::FILE *file = nullptr;
        bool too_large = false;
        bool write_error = false;
        std::string etag;
    };

    size_t receive_header(char *data, size_t size, size_t count, void *context)
    {
        auto &download = *static_cast<Download *>(context);
        const size_t bytes = size * count;
        const std::string_view header(data, bytes);
        if (header.substr(0, 5) == "HTTP/")
            download.etag.clear();
        if (bytes >= 5 && strncasecmp(data, "ETag:", 5) == 0)
        {
            std::string_view value = header.substr(5);
            while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
                value.remove_prefix(1);
            while (!value.empty() && (value.back() == ' ' || value.back() == '\t'
                                      || value.back() == '\r' || value.back() == '\n'))
                value.remove_suffix(1);
            download.etag = valid_etag(value) ? std::string(value) : std::string{};
        }
        return bytes;
    }

    size_t receive_catalog(char *data, size_t size, size_t count, void *context)
    {
        auto &download = *static_cast<Download *>(context);
        if (size == 0 || count == 0)
            return 0;
        if (count > download.remaining / size)
        {
            download.too_large = true;
            return 0;
        }
        if (!download.file)
        {
            if (storage_mkdirs(cache_directory))
                download.file = std::fopen(download.pending.path.c_str(), "wb");
            if (!download.file)
            {
                download.write_error = true;
                return 0;
            }
            download.pending.created = true;
        }
        const auto written = std::fwrite(data, 1, size * count, download.file);
        download.write_error = written != size * count;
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

void RemoteCatalog::save_etag(std::string value)
{
    const auto path = cache_path(active_slot) + ".etag";
    etag = std::move(value);
    if (etag.empty())
    {
        std::remove(path.c_str());
        return;
    }
    if (auto *file = std::fopen(path.c_str(), "wb"))
    {
        const bool written = std::fwrite(etag.data(), 1, etag.size(), file) == etag.size();
        const bool closed = std::fclose(file) == 0;
        if (!written || !closed)
            std::remove(path.c_str());
    }
}

bool RemoteCatalog::load_cache(Catalog &catalog, const std::atomic_bool &cancelled)
{
    if (cancelled.load(std::memory_order_relaxed))
        return false;
    const std::string paths[] = {cache_path(0), cache_path(1)};
    const std::optional<uint64_t> hints[] = {cache_version_hint(paths[0]), cache_version_hint(paths[1])};
    const auto load_slot = [&](unsigned slot) {
        if (!hints[slot] || cancelled.load(std::memory_order_relaxed)
            || catalog.load(paths[slot], cancelled, true, version) != CatalogLoad::Ready)
            return false;
        version = catalog.version;
        active_slot = slot;
        struct stat info{};
        updated_at = storage_stat(paths[slot].c_str(), &info) ? 0 : info.st_mtime;
        return true;
    };
    const bool ordered = hints[0].value_or(0) && hints[1].value_or(0);
    const unsigned first = ordered && *hints[1] > *hints[0] ? 1 : 0;
    const bool loaded_first = load_slot(first);
    if (!ordered || !loaded_first || version != *hints[first])
        load_slot(1 - first);
    if (version)
        etag = read_etag(paths[active_slot] + ".etag");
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
    const unsigned slot = 1 - active_slot;
    const auto destination = cache_path(slot);
    PendingFile pending{destination + ".tmp"};
    auto *request = curl.get();
    curl_easy_setopt(request, CURLOPT_URL, url.c_str());
    constexpr char ca_file[] = "sdmc:/switch/nxtor/cacert.pem";
    if (storage_is_file(ca_file))
        curl_easy_setopt(request, CURLOPT_CAINFO, ca_file);
    curl_easy_setopt(request, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    curl_easy_setopt(request, CURLOPT_REDIR_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    curl_easy_setopt(request, CURLOPT_DISALLOW_USERNAME_IN_URL, 1L);
    curl_easy_setopt(request, CURLOPT_MAXREDIRS, 4L);
    curl_easy_setopt(request, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(request, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(request, CURLOPT_CONNECTTIMEOUT, 6L);
    curl_easy_setopt(request, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(request, CURLOPT_USERAGENT, "nxtor/0.1");
    curl_easy_setopt(request, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(request, CURLOPT_MAXFILESIZE, static_cast<long>(Catalog::max_file_size));
    curl_easy_setopt(request, CURLOPT_HEADERFUNCTION, receive_header);
    curl_easy_setopt(request, CURLOPT_WRITEFUNCTION, receive_catalog);
    curl_easy_setopt(request, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(request, CURLOPT_XFERINFOFUNCTION, cancel_download);
    curl_easy_setopt(request, CURLOPT_XFERINFODATA, &cancelled);

    const std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(
        etag.empty() ? nullptr : curl_slist_append(nullptr, ("If-None-Match: " + etag).c_str()),
        curl_slist_free_all);
    // A redirect may point at a different representation. Retry it without the validator.
    for (bool conditional = headers != nullptr;; conditional = false)
    {
        Download download{pending, Catalog::max_file_size};
        curl_easy_setopt(request, CURLOPT_HTTPHEADER, conditional ? headers.get() : nullptr);
        curl_easy_setopt(request, CURLOPT_FOLLOWLOCATION, conditional ? 0L : 1L);
        curl_easy_setopt(request, CURLOPT_HEADERDATA, &download);
        curl_easy_setopt(request, CURLOPT_WRITEDATA, &download);
        const auto result = curl_easy_perform(request);
        long status = 0, redirects = 0;
        curl_easy_getinfo(request, CURLINFO_RESPONSE_CODE, &status);
        curl_easy_getinfo(request, CURLINFO_REDIRECT_COUNT, &redirects);
        const bool success = result == CURLE_OK && status >= 200 && status < 300 && status != 206;
        if (download.file)
        {
            if (success && (std::fflush(download.file) != 0 || fsync(fileno(download.file)) != 0))
                download.write_error = true;
            if (std::fclose(download.file) != 0)
                download.write_error = true;
        }
        diagnostics_log("catalog: HTTP curl=%d status=%ld bytes=%zu", result, status,
                        Catalog::max_file_size - download.remaining);
        if (cancelled.load(std::memory_order_relaxed))
            return CatalogLoad::Cancelled;
        if (conditional && status >= 300 && status < 400 && status != 304)
            continue;
        if (conditional && result == CURLE_OK && status == 304)
            return CatalogLoad::Unchanged;
        if (download.too_large || result == CURLE_FILESIZE_EXCEEDED)
            return CatalogLoad::TooLarge;
        if (download.write_error)
            return CatalogLoad::CacheError;
        if (!success)
            return CatalogLoad::NetworkError;
        if (!download.file)
            return CatalogLoad::Empty;

        const auto loaded = catalog.load(pending.path, cancelled, true, version);
        if (cancelled.load(std::memory_order_relaxed))
            return CatalogLoad::Cancelled;
        if (redirects)
            download.etag.clear();
        if (loaded == CatalogLoad::Unchanged && etag != download.etag)
            save_etag(std::move(download.etag));
        if (loaded != CatalogLoad::Ready)
            return loaded;

        // Clear any validator for the old contents before installing into the other slot.
        if ((std::remove((destination + ".etag").c_str()) != 0 && errno != ENOENT)
            || (std::remove(destination.c_str()) != 0 && errno != ENOENT)
            || std::rename(pending.path.c_str(), destination.c_str()) != 0)
            return CatalogLoad::CacheError;
        pending.created = false;
        catalog.source_path = destination;
        version = catalog.version;
        active_slot = slot;
        updated_at = std::time(nullptr);
        if (!download.etag.empty())
            save_etag(std::move(download.etag));
        else
            etag.clear();
        return CatalogLoad::Ready;
    }
}
