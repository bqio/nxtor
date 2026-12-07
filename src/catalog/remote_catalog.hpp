#pragma once

#include "catalog.hpp"

#include <ctime>

struct RemoteCatalogSettings {
    std::string url;
    uint32_t refresh_seconds = 3600;
    bool valid = true;

    bool enabled() const { return valid && !url.empty(); }
};

class RemoteCatalog {
public:
    explicit RemoteCatalog(std::string url);
    bool load_cache(Catalog &catalog, const std::atomic_bool &cancelled);
    CatalogLoad refresh(Catalog &catalog, bool networking, const std::atomic_bool &cancelled);
    uint64_t current_version() const { return version; }
    std::time_t last_updated() const { return updated_at; }

private:
    std::string cache_path(unsigned slot) const;
    void save_etag(std::string value);
    std::string url;
    std::string key;
    std::string etag;
    uint64_t version = 0;
    std::time_t updated_at = 0;
    unsigned active_slot = 0;
};
