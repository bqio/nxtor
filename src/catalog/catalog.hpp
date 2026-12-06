#pragma once

#include <atomic>
#include <cstdint>
#include <set>
#include <string>
#include <vector>

struct Game {
    std::string title, search_title, magnet, poster, description;
    std::string favorite_id;
    std::vector<std::string> screenshots;
    uint64_t size = 0;
    int64_t published = 0;
};

enum class CatalogLoad {
    Ready, Missing, OpenError, ReadError, Empty, TooLarge, InvalidJson, Loading, WorkerError, Cancelled,
    Unchanged, InvalidSettings, NetworkError, CacheError
};

struct CatalogSource {
    std::string path;
    CatalogLoad status;
};

struct CatalogOptions {
    enum class Sort { Catalog, Title, Date, Size };
    enum class Filter { All, Downloaded, Favorites };
    Sort sort = Sort::Date;
    bool descending = true;
    Filter filter = Filter::All;

    bool operator==(const CatalogOptions &other) const
    {
        return sort == other.sort && descending == other.descending
               && filter == other.filter;
    }
};

struct CatalogViewState {
    CatalogOptions options;
    std::string query;
    size_t page = 0;
    std::set<std::string> favorites;

    void load();
    bool save();
    void settings_migrated() { save_legacy_settings = false; }
    bool set_favorite(const Game &game, bool favorite);

private:
    bool save_legacy_settings = true;
    uint64_t revision = 0;
};

class Catalog {
public:
    static bool has_local_file(const std::string &directory);
    CatalogSource load_from_sd(const std::string &directory, const std::atomic_bool &cancelled);
    std::vector<size_t> search(const std::string &query) const;
    const std::vector<Game> &games() const { return entries; }

private:
    friend class RemoteCatalog;
    static constexpr size_t max_file_size = 32 * 1024 * 1024;
    CatalogLoad load(const std::string &path, const std::atomic_bool &cancelled,
                     bool require_version = false, uint64_t current_version = 0);
    std::vector<Game> entries;
    uint64_t version = 0;
};

std::string application_directory(const char *executable);
