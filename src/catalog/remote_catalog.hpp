#pragma once

#include "catalog.hpp"

struct RemoteCatalogSettings {
    std::string url;
    uint32_t refresh_seconds = 3600;
    bool valid = true;
};

class RemoteCatalog {
public:
    explicit RemoteCatalog(std::string url);
    bool load_cache(Catalog &catalog, const std::atomic_bool &cancelled);
    CatalogLoad refresh(Catalog &catalog, bool networking, const std::atomic_bool &cancelled);

private:
    std::string cache_path(unsigned slot) const;
    std::string url;
    std::string key;
    uint64_t version = 0;
    unsigned active_slot = 0;
};
