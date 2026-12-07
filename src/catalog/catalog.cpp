#include "catalog.hpp"
#include "diagnostics/diagnostics.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <limits>
#include <memory>
#include <sstream>
#include <streambuf>
#include <utility>
#include <unistd.h>
#include <switch.h>

extern "C" {
#include "bittorrent/magnet.h"
#include "platform/storage.h"
}

namespace
{

    using Json = nlohmann::json;
    using Clock = std::chrono::steady_clock;
    constexpr char default_directory[] = "sdmc:/switch/nxtor/";
    constexpr long max_view_state_size = 2 * 1024 * 1024;

    std::vector<std::string> local_catalog_paths(const std::string &directory)
    {
        std::vector<std::string> paths;
        for (const auto &candidate : {directory, std::string(default_directory),
                                      std::string("sdmc:/switch/"), std::string("sdmc:/")})
        {
            auto path = candidate + "nxtor.json";
            if (std::find(paths.begin(), paths.end(), path) == paths.end())
                paths.push_back(std::move(path));
        }
        return paths;
    }

    class CatalogInput : public std::streambuf
    {
    public:
        CatalogInput(std::FILE *file, size_t size, const std::atomic_bool *cancelled = nullptr)
            : file(file), size(size), cancelled(cancelled) {}

        size_t position() const
        {
            return bytes_read - (gptr() ? static_cast<size_t>(egptr() - gptr()) : 0);
        }

        Clock::duration read_time{};

    protected:
        int_type underflow() override
        {
            if (bytes_read == size || (cancelled && cancelled->load(std::memory_order_relaxed)))
                return traits_type::eof();
            const auto start = Clock::now();
            const size_t count = std::fread(buffer, 1, std::min(sizeof buffer, size - bytes_read), file);
            read_time += Clock::now() - start;
            if (count == 0)
                return traits_type::eof();
            bytes_read += count;
            setg(buffer, buffer, buffer + count);
            return traits_type::to_int_type(*gptr());
        }

    private:
        std::FILE *file;
        size_t size, bytes_read = 0;
        const std::atomic_bool *cancelled;
        char buffer[32 * 1024];
    };

    std::string view_state_path(uint64_t revision)
    {
        return std::string(default_directory) + (revision % 2 ? "catalog.1.json" : "catalog.0.json");
    }

    std::string fold(std::string text)
    {
        for (size_t i = 0; i < text.size(); ++i)
        {
            auto byte = static_cast<unsigned char>(text[i]);
            if (byte >= 'A' && byte <= 'Z')
            {
                text[i] += 'a' - 'A';
            }
            else if (byte == 0xd0 && i + 1 < text.size())
            {
                auto next = static_cast<unsigned char>(text[i + 1]);
                if (next >= 0x90 && next <= 0x9f)
                {
                    text[++i] = static_cast<char>(next + 0x20);
                }
                else if (next >= 0xa0 && next <= 0xaf)
                {
                    text[i++] = static_cast<char>(0xd1);
                    text[i] = static_cast<char>(next - 0x20);
                }
                else if (next == 0x81)
                {
                    text[i++] = static_cast<char>(0xd1);
                    text[i] = static_cast<char>(0x91);
                }
            }
        }
        return text;
    }

    std::string string_field(const Json &object, const char *key)
    {
        auto value = object.find(key);
        return value != object.end() && value->is_string() ? value->get<std::string>() : std::string{};
    }

    template <typename T>
    T positive_integer(const Json &object, const char *key)
    {
        auto value = object.find(key);
        if (value == object.end() || !value->is_number_integer() || *value <= 0 || *value > std::numeric_limits<T>::max())
        {
            return 0;
        }
        return value->get<T>();
    }

    std::string favorite_id(const Game &game)
    {
        unsigned char digest[SHA256_HASH_SIZE];
        size_t length = 20;
        if (!magnet_info_hash(game.magnet.c_str(), digest))
        {
            const auto identity = game.magnet.empty()
                ? game.title + "\n" + std::to_string(game.published) + "\n" + std::to_string(game.size)
                : game.magnet;
            sha256CalculateHash(digest, identity.data(), identity.size());
            length = sizeof digest;
        }
        constexpr char hex[] = "0123456789abcdef";
        std::string key;
        key.reserve(length * 2);
        for (size_t i = 0; i < length; ++i)
        {
            key += hex[digest[i] >> 4];
            key += hex[digest[i] & 15];
        }
        return key;
    }

    Game read_game(const Json &row)
    {
        Game game;
        game.title = string_field(row, "title");
        game.search_title = fold(game.title);
        game.magnet = string_field(row, "magnetURI");
        game.poster = string_field(row, "poster");
        game.size = positive_integer<uint64_t>(row, "size");
        game.published = positive_integer<int64_t>(row, "published_date");
        game.favorite_id = favorite_id(game);
        return game;
    }

    GameDetails read_details(const Json &row)
    {
        GameDetails details;
        details.description = string_field(row, "description");
        auto screenshots = row.find("screenshots");
        if (screenshots != row.end() && screenshots->is_array())
        {
            for (const auto &image : *screenshots)
            {
                if (image.is_string() && !image.get_ref<const std::string &>().empty())
                {
                    details.screenshots.push_back(image.get<std::string>());
                }
            }
        }
        return details;
    }

} // namespace

void CatalogViewState::load()
{
    for (uint64_t slot_number = 0; slot_number < 2; ++slot_number)
    {
        const auto path = view_state_path(slot_number);
        std::unique_ptr<std::FILE, decltype(&std::fclose)> file(std::fopen(path.c_str(), "rb"), std::fclose);
        if (!file)
            continue;
        if (std::fseek(file.get(), 0, SEEK_END) != 0)
            continue;
        const long size = std::ftell(file.get());
        if (size <= 0 || size > max_view_state_size || std::fseek(file.get(), 0, SEEK_SET) != 0)
            continue;
        std::string data(static_cast<size_t>(size), '\0');
        if (std::fread(data.data(), 1, data.size(), file.get()) != data.size())
            continue;
        const auto state = Json::parse(data, nullptr, false);
        if (!state.is_object() || !state.contains("revision") || !state["revision"].is_number_unsigned())
            continue;
        const auto next = state["revision"].get<uint64_t>();
        if (next <= revision || next % 2 != slot_number)
            continue;
        try
        {
            CatalogViewState restored;
            const auto sort = state.value("sort", static_cast<int>(restored.options.sort));
            if (sort >= 0 && sort <= static_cast<int>(CatalogOptions::Sort::Size))
                restored.options.sort = static_cast<CatalogOptions::Sort>(sort);
            restored.options.descending = state.value("descending", restored.options.descending);
            using Filter = CatalogOptions::Filter;
            const auto legacy_filter = state.value("downloaded_only", false) ? Filter::Downloaded : Filter::All;
            const auto filter = state.value("filter", static_cast<int>(legacy_filter));
            if (filter >= 0 && filter <= static_cast<int>(Filter::Favorites))
                restored.options.filter = static_cast<Filter>(filter);
            if (const auto favorites = state.find("favorites"); favorites != state.end() && favorites->is_array())
                for (const auto &entry : *favorites)
                    if (entry.is_string())
                    {
                        const auto &id = entry.get_ref<const std::string &>();
                        if ((id.size() == 40 || id.size() == SHA256_HASH_SIZE * 2)
                            && id.find_first_not_of("0123456789abcdef") == std::string::npos)
                            restored.favorites.insert(id);
                    }
            restored.query = state.value("query", std::string{}).substr(0, 255);
            restored.page = state.value("page", size_t{0});
            restored.revision = next;
            *this = std::move(restored);
        }
        catch (const Json::exception &)
        {
            continue;
        }
    }
}

bool CatalogViewState::save()
{
    const uint64_t next = revision + 1;
    Json state{{"revision", next}, {"query", query}, {"page", page}, {"favorites", favorites}};
    if (save_legacy_settings)
    {
        state["sort"] = static_cast<int>(options.sort);
        state["descending"] = options.descending;
        state["filter"] = static_cast<int>(options.filter);
    }
    const auto data = state.dump(-1, ' ', false, Json::error_handler_t::replace);
    if (data.size() > max_view_state_size || !storage_mkdirs(default_directory))
        return false;
    const auto path = view_state_path(next);
    auto *file = std::fopen(path.c_str(), "wb");
    if (!file)
        return false;
    const bool written = std::fwrite(data.data(), 1, data.size(), file) == data.size()
                         && std::fflush(file) == 0 && fsync(fileno(file)) == 0;
    const bool closed = std::fclose(file) == 0;
    if (written && closed)
        revision = next;
    return written && closed;
}

bool CatalogViewState::set_favorite(const Game &game, bool favorite)
{
    if (favorite)
    {
        const auto [entry, inserted] = favorites.insert(game.favorite_id);
        if (!inserted || save())
            return true;
        favorites.erase(entry);
        return false;
    }
    auto entry = favorites.extract(game.favorite_id);
    if (entry.empty() || save())
        return true;
    favorites.insert(std::move(entry));
    return false;
}

CatalogLoad Catalog::load(const std::string &path, const std::atomic_bool &cancelled,
                          bool require_version, uint64_t current_version)
{
    const auto started = Clock::now();
    std::unique_ptr<std::FILE, decltype(&std::fclose)> file(std::fopen(path.c_str(), "rb"), std::fclose);
    if (!file)
    {
        return errno == ENOENT || errno == ENOTDIR ? CatalogLoad::Missing : CatalogLoad::OpenError;
    }
    struct stat source{};
    if (fstat(fileno(file.get()), &source) != 0 || !S_ISREG(source.st_mode) || source.st_size < 0)
        return CatalogLoad::ReadError;
    if (source.st_size == 0)
        return CatalogLoad::Empty;
    if (static_cast<uint64_t>(source.st_size) > max_file_size)
        return CatalogLoad::TooLarge;
    const auto size = static_cast<size_t>(source.st_size);
    CatalogInput reader(file.get(), size, &cancelled);
    std::vector<Game> games;
    bool envelope = false, games_array = false;
    std::string key;
    uint64_t next_version = 0;
    bool duplicate_field = false, seen_version = false, seen_games = false;
    std::optional<size_t> record_start;
    // Keep only the fields needed for browsing and remember where to read the full record.
    auto collect = [&](int depth, Json::parse_event_t event, Json &value)
    {
        using Event = Json::parse_event_t;
        if (depth == 0 && event == Event::object_start)
            envelope = true;
        if (envelope && depth == 1)
        {
            if (event == Event::key)
            {
                key = value.get<std::string>();
                if (key == "version")
                    duplicate_field |= std::exchange(seen_version, true);
                if (key == "games")
                    duplicate_field |= std::exchange(seen_games, true);
            }
            if (event == Event::value && key == "version" && value.is_number_unsigned())
                next_version = value.get<uint64_t>();
            if (event == Event::array_start)
                games_array = key == "games";
            if (event == Event::array_end)
                games_array = false;
        }
        const int row_depth = envelope ? 2 : 1;
        if (record_start && depth == row_depth + 1 && event == Event::key
            && (value == "description" || value == "screenshots"))
            return false;
        if (depth == row_depth && (!envelope || games_array))
        {
            // The input adapter has consumed the opening or closing brace at these callbacks.
            if (event == Event::object_start)
                record_start = reader.position() - 1;
            else if (event == Event::object_end && record_start)
            {
                if (!duplicate_field && (!next_version || next_version > current_version))
                {
                    auto game = read_game(value);
                    if (!game.title.empty())
                    {
                        game.record_offset = static_cast<uint32_t>(*record_start);
                        game.record_length = static_cast<uint32_t>(reader.position() - *record_start);
                        games.push_back(std::move(game));
                    }
                }
                record_start.reset();
                return false;
            }
        }
        return true;
    };
    std::istream input(&reader);
    const auto parse_started = Clock::now();
    auto parsed = Json::parse(input, collect, false);
    const auto parse_elapsed = Clock::now() - parse_started;
    if (cancelled.load(std::memory_order_relaxed))
        return CatalogLoad::Cancelled;
    const auto milliseconds = [](Clock::duration duration) {
        return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(duration).count());
    };
    diagnostics_log("catalog: bytes=%zu entries=%zu open_ms=%lld read_ms=%lld parse_ms=%lld",
                    size, games.size(), milliseconds(parse_started - started), milliseconds(reader.read_time),
                    milliseconds(parse_elapsed - reader.read_time));
    if (std::ferror(file.get()))
        return CatalogLoad::ReadError;
    if (envelope)
    {
        const auto array = parsed.find("games");
        if (duplicate_field || !next_version || array == parsed.end() || !array->is_array())
            return CatalogLoad::InvalidJson;
        if (next_version <= current_version)
            return CatalogLoad::Unchanged;
    }
    else if (require_version || !parsed.is_array())
        return CatalogLoad::InvalidJson;
    if (reader.position() != size)
        return CatalogLoad::ReadError;
    entries = std::move(games);
    source_path = path;
    source_size = size;
    source_modified = source.st_mtim;
    version = next_version;
    return CatalogLoad::Ready;
}

std::optional<GameDetails> Catalog::details(const Game &game) const
{
    if (!game.record_length || static_cast<uint64_t>(game.record_offset) + game.record_length > source_size)
        return std::nullopt;
    std::unique_ptr<std::FILE, decltype(&std::fclose)> file(
        std::fopen(source_path.c_str(), "rb"), std::fclose);
    struct stat source{};
    if (!file || fstat(fileno(file.get()), &source) != 0 || !S_ISREG(source.st_mode)
        || source.st_size < 0 || static_cast<uint64_t>(source.st_size) != source_size
        || source.st_mtim.tv_sec != source_modified.tv_sec
        || source.st_mtim.tv_nsec != source_modified.tv_nsec
        || std::fseek(file.get(), game.record_offset, SEEK_SET) != 0)
        return std::nullopt;

    CatalogInput reader(file.get(), game.record_length);
    std::istream input(&reader);
    const auto row = Json::parse(input, nullptr, false);
    if (std::ferror(file.get()) || reader.position() != game.record_length || !row.is_object()
        || string_field(row, "title") != game.title || string_field(row, "magnetURI") != game.magnet)
        return std::nullopt;
    return read_details(row);
}

bool Catalog::has_local_file(const std::string &directory)
{
    const auto paths = local_catalog_paths(directory);
    return std::any_of(paths.begin(), paths.end(), [](const auto &path) { return storage_is_file(path.c_str()); });
}

CatalogSource Catalog::load_from_sd(const std::string &directory, const std::atomic_bool &cancelled)
{
    CatalogSource failure{directory + "nxtor.json", CatalogLoad::Missing};
    for (const auto &path : local_catalog_paths(directory))
    {
        if (cancelled.load(std::memory_order_relaxed))
            return {failure.path, CatalogLoad::Cancelled};
        CatalogSource result{path, load(path, cancelled)};
        if (result.status != CatalogLoad::Missing && result.status != CatalogLoad::OpenError)
        {
            return result;
        }
        if (failure.status == CatalogLoad::Missing && result.status == CatalogLoad::OpenError)
        {
            failure = std::move(result);
        }
    }
    return failure;
}

std::vector<size_t> Catalog::search(const std::string &query) const
{
    std::istringstream words(fold(query));
    std::vector<std::string> tokens;
    for (std::string token; words >> token;)
    {
        tokens.push_back(std::move(token));
    }
    std::vector<size_t> matches;
    matches.reserve(entries.size());
    for (size_t i = 0; i < entries.size(); ++i)
    {
        if (std::all_of(tokens.begin(), tokens.end(), [&](const std::string &token)
                        { return entries[i].search_title.find(token) != std::string::npos; }))
        {
            matches.push_back(i);
        }
    }
    return matches;
}

std::string application_directory(const char *executable)
{
    std::string path = executable ? executable : "";
    std::replace(path.begin(), path.end(), '\\', '/');
    if (path.compare(0, 6, "sdmc:/") == 0)
    {
        return path.substr(0, path.find_last_of('/') + 1);
    }
    const size_t slash = path.find_last_of('/');
    if (slash == std::string::npos || path.find(':') != std::string::npos || path.compare(0, 2, "//") == 0)
    {
        return default_directory;
    }
    path.resize(slash + 1);
    if (path.front() == '/')
    {
        path.insert(0, "sdmc:");
    }
    return path.compare(0, 6, "sdmc:/") == 0 ? path : "sdmc:/" + path;
}
