#include "nsp.hpp"
#include "ncz.hpp"
#include "ticket.hpp"
#include "diagnostics/diagnostics.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <switch.h>
#include <unistd.h>
#include <vector>

extern "C" {
#include "platform/storage.h"
}

namespace install
{
    namespace
    {
        constexpr Result content_meta_not_found = MAKERESULT(5, 7);
        constexpr size_t max_cnmt_size = 16 * 1024 * 1024;

        void check(Result result, const char *operation)
        {
            if (R_FAILED(result))
            {
                char code[32];
                std::snprintf(code, sizeof(code), " (2%03u-%04u)", R_MODULE(result), R_DESCRIPTION(result));
                throw std::runtime_error(std::string(operation) + code);
            }
        }

        NcmStorageId storage_id(Destination destination)
        {
            return destination == Destination::Nand ? NcmStorageId_BuiltInUser : NcmStorageId_SdCard;
        }

        void check_cancel(const std::atomic<bool> &cancel)
        {
            if (cancel.load())
                throw std::runtime_error("Installation cancelled.");
        }

        struct Nca {
            NcmContentId id{};
            uint64_t offset = 0, stored_size = 0, size = 0;
            bool metadata = false;
            bool compressed = false;
            std::optional<Ncz> ncz;
            NcmPlaceHolderId placeholder{};
            bool staged = false, registered = false;
        };

        bool same_id(const NcmContentId &a, const NcmContentId &b)
        {
            return std::memcmp(a.c, b.c, sizeof(a.c)) == 0;
        }

        int hex(char ch)
        {
            if (ch >= '0' && ch <= '9') return ch - '0';
            if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
            if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
            return -1;
        }

        bool read_hex(std::string_view text, uint8_t *bytes, size_t size)
        {
            if (text.size() != 2 * size)
                return false;
            for (size_t i = 0; i < size; ++i)
            {
                const int high = hex(text[2 * i]), low = hex(text[2 * i + 1]);
                if (high < 0 || low < 0)
                    return false;
                bytes[i] = static_cast<uint8_t>(high * 16 + low);
            }
            return true;
        }

        struct ArchiveEntry {
            uint64_t offset = 0;
            size_t size = 0;
        };

        struct TicketFiles {
            FsRightsId rights{};
            ArchiveEntry ticket, cert;
        };

        struct Package {
            const int fd;
            explicit Package(const std::string &path) : fd(open(path.c_str(), O_RDONLY)) {}
            ~Package() { if (fd >= 0) close(fd); }

            void read(uint64_t offset, void *data, size_t size) const
            {
                if (!storage_seek(fd, offset) || !storage_read(fd, data, size))
                    throw std::runtime_error("Could not read the package from microSD.");
            }

            std::vector<Nca> toc(uint64_t expected_size, std::vector<TicketFiles> &tickets) const
            {
                struct stat stat{};
                if (fd < 0 || fstat(fd, &stat) != 0 || !S_ISREG(stat.st_mode) || stat.st_size <= 0
                    || static_cast<uint64_t>(stat.st_size) != expected_size)
                    throw std::runtime_error("The downloaded file is missing or its size changed.");

                struct Header { char magic[4]; uint32_t count, names_size, reserved; } header{};
                struct Entry { uint64_t offset, size; uint32_t name_offset, reserved; };
                static_assert(sizeof(Header) == 16 && sizeof(Entry) == 24);
                read(0, &header, sizeof(header));
                const auto data_offset = sizeof(header) + uint64_t(header.count) * sizeof(Entry) + header.names_size;
                if (std::memcmp(header.magic, "PFS0", 4) != 0 || !header.count || header.count > 512
                    || !header.names_size || header.names_size > 64 * 1024 || data_offset > expected_size)
                    throw std::runtime_error("Invalid or unsupported NSP/NSZ archive.");

                std::vector<Entry> entries(header.count);
                std::vector<char> names(header.names_size);
                read(sizeof(header), entries.data(), entries.size() * sizeof(Entry));
                read(data_offset - names.size(), names.data(), names.size());

                std::vector<Nca> ncas;
                uint64_t total = 0;
                const auto payload = expected_size - data_offset;
                for (const auto &entry : entries)
                {
                    const auto *name = entry.name_offset < names.size() ? names.data() + entry.name_offset : nullptr;
                    const auto *end = name ? static_cast<const char *>(std::memchr(name, 0, names.data() + names.size() - name)) : nullptr;
                    if (!end || end == name || entry.offset > payload || entry.size > payload - entry.offset)
                        throw std::runtime_error("Invalid file entry in the package.");
                    const std::string_view filename(name, end - name);
                    if (filename.size() < 4)
                        continue;
                    const bool ticket = filename.size() == 36 && filename.substr(32) == ".tik";
                    const bool cert = filename.size() == 37 && filename.substr(32) == ".cert";
                    if (ticket || cert)
                    {
                        FsRightsId rights{};
                        if (!read_hex(filename.substr(0, 32), rights.c, sizeof(rights.c)) || !entry.size
                            || entry.size > 64 * 1024)
                            throw std::runtime_error("Invalid ticket or certificate in the package.");
                        auto found = std::find_if(tickets.begin(), tickets.end(), [&](const TicketFiles &files) {
                            return same_rights_id(files.rights, rights);
                        });
                        auto &files = found == tickets.end() ? tickets.emplace_back(TicketFiles{rights}) : *found;
                        auto &file = ticket ? files.ticket : files.cert;
                        if (file.size)
                            throw std::runtime_error("The package contains duplicate ticket files.");
                        file = {data_offset + entry.offset, static_cast<size_t>(entry.size)};
                        continue;
                    }
                    const auto extension = filename.substr(filename.size() - 4);
                    if (extension != ".nca" && extension != ".ncz")
                        continue;

                    Nca nca{};
                    nca.compressed = extension == ".ncz";
                    nca.metadata = filename.size() == 41 && filename.substr(32, 5) == ".cnmt";
                    if ((!nca.metadata && filename.size() != 36) || !entry.size || entry.size >= (1ULL << 40)
                        || entry.size > payload - total)
                        throw std::runtime_error("Invalid NCA entry in the NSP archive.");
                    if (!read_hex(filename.substr(0, 32), nca.id.c, sizeof(nca.id.c)))
                        throw std::runtime_error("Invalid NCA content ID.");
                    if (std::any_of(ncas.begin(), ncas.end(), [&](const Nca &other) { return same_id(other.id, nca.id); }))
                        throw std::runtime_error("The package contains a duplicate content archive.");
                    nca.offset = data_offset + entry.offset;
                    nca.stored_size = nca.size = entry.size;
                    total += entry.size;
                    ncas.push_back(nca);
                }
                std::sort(ncas.begin(), ncas.end(), [](const Nca &a, const Nca &b) { return a.offset < b.offset; });
                for (size_t i = 1; i < ncas.size(); ++i)
                    if (ncas[i - 1].offset + ncas[i - 1].stored_size > ncas[i].offset)
                        throw std::runtime_error("The package contains overlapping content archives.");
                return ncas;
            }

            void prepare_compression(Nca &nca) const
            {
                if (!nca.compressed)
                    return;
                nca.ncz.emplace(nca.stored_size, [this, start = nca.offset, length = nca.stored_size](
                                uint64_t offset, void *data, size_t size) {
                    if (offset > length || size > length - offset)
                        throw std::runtime_error("The NCZ exceeds its archive entry.");
                    read(start + offset, data, size);
                });
                nca.size = nca.ncz->size();
            }

            std::vector<Nca> prepare(uint64_t expected_size, std::vector<TicketFiles> &tickets,
                                     const std::atomic<bool> &cancel) const
            {
                auto ncas = toc(expected_size, tickets);
                if (std::count_if(ncas.begin(), ncas.end(), [](const Nca &nca) { return nca.metadata; }) != 1)
                    throw std::runtime_error("Select a single game, update, or DLC file.");
                for (auto &nca : ncas)
                {
                    check_cancel(cancel);
                    prepare_compression(nca);
                }
                return ncas;
            }
        };

        std::optional<NcmContentId> package_metadata_id(const PackageStatus &status)
        {
            try
            {
                const Package package(status.path);
                std::vector<TicketFiles> tickets;
                const auto ncas = package.toc(status.size, tickets);
                const auto is_meta = [](const Nca &nca) { return nca.metadata; };
                if (std::count_if(ncas.begin(), ncas.end(), is_meta) == 1)
                    return std::find_if(ncas.begin(), ncas.end(), is_meta)->id;
            }
            catch (const std::exception &)
            {
                // Leave unreadable or unsupported packages unmarked.
            }
            return std::nullopt;
        }

        void find_registered_metadata(NcmStorageId location, const std::vector<NcmContentId> &ids,
                                      bool *orphaned, std::vector<uint8_t> &installed, const std::atomic<bool> &cancel)
        {
            if (cancel.load())
                return;
            NcmContentMetaDatabase db{};
            if (R_FAILED(ncmOpenContentMetaDatabase(&db, location)))
                return;
            const Result lookup = ncmContentMetaDatabaseLookupOrphanContent(&db, orphaned, ids.data(), ids.size());
            ncmContentMetaDatabaseClose(&db);
            if (R_FAILED(lookup) || cancel.load())
                return;

            NcmContentStorage storage{};
            if (R_FAILED(ncmOpenContentStorage(&storage, location)))
                return;
            for (size_t i = 0; i < ids.size() && !cancel.load(); ++i)
            {
                bool present = false;
                if (!orphaned[i] && R_SUCCEEDED(ncmContentStorageHas(&storage, &present, &ids[i])))
                    installed[i] = present;
            }
            ncmContentStorageClose(&storage);
        }

        struct MetaFile {
            FsFileSystem fs{};
            FsDir dir{};
            FsFile file{};
            ~MetaFile()
            {
                if (serviceIsActive(&file.s)) fsFileClose(&file);
                if (serviceIsActive(&dir.s)) fsDirClose(&dir);
                if (serviceIsActive(&fs.s)) fsFsClose(&fs);
            }

            std::vector<u8> read(NcmContentStorage &storage, const Nca &meta)
            {
                char path[FS_MAX_PATH]{};
                check(meta.staged ? ncmContentStorageGetPlaceHolderPath(&storage, path, sizeof(path), &meta.placeholder)
                                  : ncmContentStorageGetPath(&storage, path, sizeof(path), &meta.id),
                      "Could not locate title metadata");
                check(fsOpenFileSystem(&fs, FsFileSystemType_ContentMeta, path), "Could not open the metadata NCA");
                // libnx sends FS_MAX_PATH bytes for both directory and file paths over IPC.
                std::memset(path, 0, sizeof(path));
                path[0] = '/';
                check(fsFsOpenDirectory(&fs, path, FsDirOpenMode_ReadFiles, &dir), "Could not list title metadata");
                FsDirectoryEntry entry{};
                s64 count = 0;
                check(fsDirRead(&dir, &count, 1, &entry), "Could not read the metadata directory");
                const auto name_size = strnlen(entry.name, sizeof(entry.name));
                if (count != 1 || name_size <= 5 || name_size >= sizeof(path) - 1
                    || std::memcmp(entry.name + name_size - 5, ".cnmt", 5) != 0
                    || entry.file_size < 32 || static_cast<u64>(entry.file_size) > max_cnmt_size)
                    throw std::runtime_error("Invalid CNMT in the metadata NCA.");
                const auto size = static_cast<size_t>(entry.file_size);
                std::memcpy(path + 1, entry.name, name_size);
                check(fsDirRead(&dir, &count, 1, &entry), "Could not read the metadata directory");
                if (count)
                    throw std::runtime_error("The metadata NCA contains several files.");

                check(fsFsOpenFile(&fs, path, FsOpenMode_Read, &file), "Could not open the CNMT");
                std::vector<u8> bytes(size);
                u64 read_size = 0;
                check(fsFileRead(&file, 0, bytes.data(), bytes.size(), FsReadOption_None, &read_size),
                      "Could not read the CNMT");
                if (read_size != size)
                    throw std::runtime_error("Incomplete CNMT.");
                return bytes;
            }
        };

        struct PackageMeta {
            NcmContentMetaKey key{};
            u64 application_id = 0;
            std::vector<NcmPackagedContentInfo> contents;
            std::vector<u8> record;

            bool delta_fragment(const NcmPackagedContentInfo &content) const
            {
                return key.type == NcmContentMetaType_Patch && content.info.content_type == NcmContentType_DeltaFragment;
            }

            PackageMeta(const std::vector<u8> &bytes, const Nca &meta)
            {
                struct Header {
                    uint64_t id;
                    uint32_t version;
                    uint8_t type, platform;
                    uint16_t extended_size, content_count, dependency_count;
                    uint8_t attributes, storage, install_type, state;
                    uint32_t required_download_version, reserved;
                } header{};
                static_assert(sizeof(Header) == 32);
                std::memcpy(&header, bytes.data(), sizeof(header));
                if (header.platform != NcmContentMetaPlatform_Nx || header.install_type != NcmContentInstallType_Full)
                    throw std::runtime_error("Select a full Nintendo Switch game, update, or DLC package.");
                const auto content_offset = sizeof(header) + header.extended_size;
                const auto dependency_offset = content_offset + header.content_count * sizeof(NcmPackagedContentInfo);
                const auto extended_data_offset = dependency_offset + header.dependency_count * sizeof(NcmContentMetaInfo);
                if (header.content_count > 511 || bytes.size() < extended_data_offset + SHA256_HASH_SIZE)
                    throw std::runtime_error("Invalid CNMT content table.");

                const auto *extended_header = bytes.data() + sizeof(header);
                uint32_t extended_data_size = 0;
                switch (header.type)
                {
                case NcmContentMetaType_Application:
                    if (header.extended_size != sizeof(NcmApplicationMetaExtendedHeader))
                        throw std::runtime_error("Invalid base game metadata.");
                    application_id = header.id;
                    break;
                case NcmContentMetaType_Patch:
                {
                    NcmPatchMetaExtendedHeader patch{};
                    if (header.extended_size != sizeof(patch))
                        throw std::runtime_error("Invalid update metadata.");
                    std::memcpy(&patch, extended_header, sizeof(patch));
                    application_id = patch.application_id;
                    extended_data_size = patch.extended_data_size;
                    if (header.id != (application_id | 0x800))
                        throw std::runtime_error("The update title ID does not match its game.");
                    break;
                }
                case NcmContentMetaType_AddOnContent:
                    if (header.extended_size != sizeof(NcmLegacyAddOnContentMetaExtendedHeader)
                        && header.extended_size != sizeof(NcmAddOnContentMetaExtendedHeader))
                        throw std::runtime_error("Invalid DLC metadata.");
                    std::memcpy(&application_id, extended_header, sizeof(application_id));
                    break;
                case NcmContentMetaType_DataPatch:
                {
                    NcmDataPatchMetaExtendedHeader patch{};
                    if (header.extended_size != sizeof(patch))
                        throw std::runtime_error("Invalid DLC update metadata.");
                    std::memcpy(&patch, extended_header, sizeof(patch));
                    application_id = patch.application_id;
                    extended_data_size = patch.extended_data_size;
                    break;
                }
                default:
                    throw std::runtime_error("Select a base game, game update, or DLC package.");
                }
                if (application_id < 0x0100000000010000ULL || application_id >= 0x0200000000000000ULL
                    || (application_id & 0xFFF) != 0 || header.id < 0x0100000000010000ULL
                    || header.id >= 0x0200000000000000ULL
                    || (header.type != NcmContentMetaType_Application && header.id == application_id)
                    || extended_data_size > bytes.size() - extended_data_offset - SHA256_HASH_SIZE)
                    throw std::runtime_error("Invalid title ID or extended data in the CNMT.");

                key.id = header.id;
                key.version = header.version;
                key.type = header.type;
                key.install_type = NcmContentInstallType_Full;
                contents.resize(header.content_count);
                if (!contents.empty())
                    std::memcpy(contents.data(), bytes.data() + content_offset, contents.size() * sizeof(contents[0]));
                const auto fragments = std::count_if(contents.begin(), contents.end(),
                    [&](const NcmPackagedContentInfo &content) { return delta_fragment(content); });
                if (key.type == NcmContentMetaType_Patch && static_cast<size_t>(fragments) == contents.size())
                    throw std::runtime_error("This update needs a full package with the updated content archives.");
                if (key.type == NcmContentMetaType_Application &&
                    std::none_of(contents.begin(), contents.end(), [](const NcmPackagedContentInfo &content) {
                        return content.info.content_type == NcmContentType_Program && content.info.id_offset == 0;
                    }))
                    throw std::runtime_error("The package has no base program archive.");

                NcmContentMetaHeader installed{};
                installed.extended_header_size = header.extended_size;
                installed.content_count = header.content_count + 1 - fragments;
                installed.content_meta_count = header.dependency_count;
                installed.attributes = header.attributes;
                NcmContentInfo meta_info{};
                meta_info.content_id = meta.id;
                meta_info.content_type = NcmContentType_Meta;
                ncmU64ToContentInfoSize(meta.size, &meta_info);
                const size_t dependencies_size = header.dependency_count * sizeof(NcmContentMetaInfo);
                record.resize(sizeof(installed) + header.extended_size + installed.content_count * sizeof(meta_info)
                              + dependencies_size);
                std::memcpy(record.data(), &installed, sizeof(installed));
                std::memcpy(record.data() + sizeof(installed), extended_header, header.extended_size);
                auto *out = record.data() + sizeof(installed) + header.extended_size;
                std::memcpy(out, &meta_info, sizeof(meta_info));
                out += sizeof(meta_info);
                for (const auto &content : contents)
                {
                    if (delta_fragment(content))
                        continue;
                    std::memcpy(out, &content.info, sizeof(content.info));
                    out += sizeof(content.info);
                }
                // Patch history stays in the original CNMT archive. The installed record stores the full content set.
                if (dependencies_size)
                    std::memcpy(out, bytes.data() + dependency_offset, dependencies_size);
            }
        };

        void check_installed_version(NcmContentMetaDatabase &db, const PackageMeta &meta)
        {
            NcmContentMetaKey latest{};
            const Result result = ncmContentMetaDatabaseGetLatestContentMetaKey(&db, &latest, meta.key.id);
            if (result == content_meta_not_found)
                return;
            check(result, "Could not check the installed version");
            if (latest.type != meta.key.type)
                throw std::runtime_error("A different content type already uses this title ID.");
            if (meta.key.type == NcmContentMetaType_Application || latest.version == meta.key.version)
                throw std::runtime_error("This package is already installed.");
            if (latest.version > meta.key.version)
                throw std::runtime_error("A newer version of this package is already installed.");
        }

        struct ContentManager {
            ContentManager() { check(ncmInitialize(), "Could not open the content manager"); }
            ~ContentManager() { ncmExit(); }
        };

        struct ContentStorage {
            NcmContentStorage handle{};

            explicit ContentStorage(NcmStorageId location)
            {
                check(ncmOpenContentStorage(&handle, location), "Could not open the selected content storage");
            }

            ~ContentStorage() { ncmContentStorageClose(&handle); }
        };

        struct Session {
            std::vector<Nca> &ncas;
            bool &cleanup_failed;
            NcmContentStorage &storage;
            NcmContentMetaDatabase db{}, other_db{};
            Service manager{}, es{};
            std::vector<FsRightsId> imported_tickets;
            NcmContentMetaKey key{};
            bool ns = false, added_meta = false, success = false;

            ~Session()
            {
                if (!success && added_meta)
                {
                    const Result remove = ncmContentMetaDatabaseRemove(&db, &key);
                    const Result commit = ncmContentMetaDatabaseCommit(&db);
                    if (R_FAILED(remove) || R_FAILED(commit))
                    {
                        cleanup_failed = true;
                        diagnostics_log("Install metadata rollback failed: remove=0x%x commit=0x%x", remove, commit);
                    }
                }
                for (const auto &nca : ncas)
                {
                    Result result = 0;
                    if (nca.staged)
                        result = ncmContentStorageDeletePlaceHolder(&storage, &nca.placeholder);
                    else if (!success && nca.registered)
                        result = ncmContentStorageDelete(&storage, &nca.id);
                    if (R_FAILED(result))
                    {
                        cleanup_failed = true;
                        diagnostics_log("Install content rollback failed: 0x%x", result);
                    }
                }
                if (!success)
                    for (const auto &rights : imported_tickets)
                        if (const Result result = remove_ticket(es, rights); R_FAILED(result))
                        {
                            cleanup_failed = true;
                            diagnostics_log("Install ticket rollback failed: 0x%x", result);
                        }
                if (serviceIsActive(&es)) serviceClose(&es);
                if (serviceIsActive(&manager)) serviceClose(&manager);
                if (serviceIsActive(&other_db.s)) ncmContentMetaDatabaseClose(&other_db);
                if (serviceIsActive(&db.s)) ncmContentMetaDatabaseClose(&db);
                if (ns) nsExit();
            }

            void authorize(const Package &package, const std::vector<TicketFiles> &tickets,
                           const FsRightsId &rights, const Progress &progress)
            {
                if (same_rights_id(rights, FsRightsId{}))
                    return;
                check_cancel(progress.cancel);
                if (!serviceIsActive(&es))
                    check(smGetService(&es, "es"), "Could not open the Switch ticket service");
                bool existing = false;
                check(find_ticket(es, rights, existing), "Could not check the console's existing tickets");
                if (existing)
                    return;

                const auto found = std::find_if(tickets.begin(), tickets.end(), [&](const TicketFiles &files) {
                    return same_rights_id(files.rights, rights);
                });
                if (found == tickets.end() || !found->ticket.size)
                    throw std::runtime_error("The package has no matching ticket for this content.");
                std::vector<uint8_t> ticket(found->ticket.size), cert(found->cert.size);
                package.read(found->ticket.offset, ticket.data(), ticket.size());
                if (!ticket_has_rights(ticket.data(), ticket.size(), rights))
                    throw std::runtime_error("The ticket does not match the rights ID of this content.");
                if (!cert.empty())
                    package.read(found->cert.offset, cert.data(), cert.size());

                check_cancel(progress.cancel);
                // Reserve the rollback entry before asking ES to change the license database.
                imported_tickets.push_back(rights);
                const Result result = import_ticket(es, ticket.data(), ticket.size(), cert.data(), cert.size());
                if (R_FAILED(result))
                {
                    imported_tickets.pop_back();
                    check(result, cert.empty() ? "The Switch rejected the ticket. The package has no certificate"
                                               : "The Switch rejected the ticket or its certificate");
                }
            }

            void publish(const PackageMeta &meta, NcmStorageId location)
            {
                for (auto &nca : ncas)
                {
                    if (!nca.staged)
                        continue;
                    check(ncmContentStorageRegister(&storage, &nca.id, &nca.placeholder), "Could not register game content");
                    nca.staged = false;
                    nca.registered = true;
                }
                key = meta.key;
                check(ncmContentMetaDatabaseSet(&db, &key, meta.record.data(), meta.record.size()),
                      "Could not update the content database");
                added_meta = true;
                check(ncmContentMetaDatabaseCommit(&db), "Could not commit the content database");

                // Add this content record to the owning game through NS.
                struct Request { uint8_t event; uint8_t reserved[7]; uint64_t id; } request{3, {}, meta.application_id};
                struct Record { NcmContentMetaKey key; uint8_t storage; uint8_t reserved[7]; } record{key, location, {}};
                check(serviceDispatchIn(&manager, 16, request,
                      .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In },
                      .buffers = { { &record, sizeof(record) } }), "Could not register the application in HOME");
                success = true;
            }
        };

        bool content_exists(NcmContentStorage &storage, const Nca &nca)
        {
            bool exists = false;
            check(ncmContentStorageHas(&storage, &exists, &nca.id), "Could not check existing content");
            return exists;
        }

        uint64_t free_space(NcmContentStorage &storage)
        {
            s64 available = 0;
            check(ncmContentStorageGetFreeSpaceSize(&storage, &available), "Could not check free space");
            if (available < 0)
                throw std::runtime_error("The storage reported an invalid amount of free space.");
            return static_cast<uint64_t>(available);
        }

        void check_space(uint64_t available, uint64_t needed)
        {
            if (available < needed)
                throw std::runtime_error("Not enough free space on the selected storage.");
        }

        std::optional<Space> estimate_space(NcmStorageId location, const std::vector<Nca> &ncas,
                                            const std::atomic<bool> &cancel)
        {
            try
            {
                ContentStorage storage(location);
                uint64_t required = 0;
                // CNMT is read during installation. Until then, include possible delta fragments.
                for (const auto &nca : ncas)
                {
                    check_cancel(cancel);
                    if (!content_exists(storage.handle, nca))
                        required += nca.size;
                }
                return Space{required, free_space(storage.handle)};
            }
            catch (const std::exception &error)
            {
                diagnostics_log("Package space estimate failed: storage=%d: %s", location, error.what());
                return std::nullopt;
            }
        }

        FsRightsId stage(Session &session, const Package &package, Nca &nca, std::vector<u8> &buffer,
                         const uint8_t *hash, bool reuse, Progress &progress)
        {
            check_cancel(progress.cancel);
            auto &storage = session.storage;
            if (reuse)
            {
                s64 size = 0;
                check(ncmContentStorageGetSizeFromContentId(&storage, &size, &nca.id), "Could not measure existing content");
                if (size < 0 || static_cast<u64>(size) != nca.size)
                    throw std::runtime_error("The existing content archive has the wrong size.");
            }
            else
            {
                check(ncmContentStorageGeneratePlaceHolderId(&storage, &nca.placeholder), "Could not reserve a content ID");
                check(ncmContentStorageCreatePlaceHolder(&storage, &nca.id, &nca.placeholder, nca.size),
                      "Could not allocate space for game content");
                nca.staged = true;
            }
            Sha256Context sha{};
            sha256ContextCreate(&sha);
            uint64_t offset = 0;
            const auto process = [&](const uint8_t *data, size_t size) {
                check_cancel(progress.cancel);
                sha256ContextUpdate(&sha, data, size);
                if (!reuse)
                {
                    check(ncmContentStorageWritePlaceHolder(&storage, &nca.placeholder, offset, data, size),
                          "Could not write game content");
                    progress.written.fetch_add(size);
                }
                offset += size;
                progress.processed.fetch_add(size);
            };
            if (nca.ncz && !reuse)
                nca.ncz->restore(process, progress.cancel);
            else
            {
                while (offset < nca.size)
                {
                    check_cancel(progress.cancel);
                    const auto size = static_cast<size_t>(std::min<uint64_t>(buffer.size(), nca.size - offset));
                    if (reuse)
                        check(ncmContentStorageReadContentIdFile(&storage, buffer.data(), size, &nca.id, offset),
                              "Could not verify existing content");
                    else
                        package.read(nca.offset + offset, buffer.data(), size);
                    process(buffer.data(), size);
                }
            }
            uint8_t digest[SHA256_HASH_SIZE]{};
            sha256ContextGetHash(&sha, digest);
            if (hash ? std::memcmp(digest, hash, sizeof(digest)) != 0 :
                       std::memcmp(digest, nca.id.c, sizeof(nca.id.c)) != 0)
                throw std::runtime_error("A content archive failed its SHA-256 check.");

            NcmRightsId rights{};
            check(reuse ? ncmContentStorageGetRightsIdFromContentId(&storage, &rights, &nca.id, FsContentAttributes_None)
                        : ncmContentStorageGetRightsIdFromPlaceHolderId(&storage, &rights, &nca.placeholder, FsContentAttributes_None),
                  "Could not validate the content archive");
            return rights.rights_id;
        }

        void run_install(const std::string &path, uint64_t expected_size, Destination destination,
                         Progress &progress, bool &cleanup_failed)
        {
            if (appletGetAppletType() != AppletType_Application && appletGetAppletType() != AppletType_SystemApplication)
                throw std::runtime_error("Launch nxtor in Application Mode to install packages.");
            const Package package(path);
            std::vector<TicketFiles> tickets;
            auto ncas = package.prepare(expected_size, tickets, progress.cancel);
            auto &meta_nca = *std::find_if(ncas.begin(), ncas.end(), [](const Nca &nca) { return nca.metadata; });

            const auto location = storage_id(destination);
            const auto other_location = destination == Destination::Nand ? NcmStorageId_SdCard : NcmStorageId_BuiltInUser;
            const ContentManager content_manager;
            ContentStorage storage(location);
            Session session{ncas, cleanup_failed, storage.handle};
            check(nsInitialize(), "Could not open the application manager");
            session.ns = true;
            check(nsGetApplicationManagerInterface(&session.manager), "Could not open application registration");
            check(ncmOpenContentMetaDatabase(&session.db, location), "Could not open the selected content database");
            check(ncmOpenContentMetaDatabase(&session.other_db, other_location), "Could not open the other content database");

            std::vector<u8> buffer(1024 * 1024);
            const bool reuse_meta = content_exists(session.storage, meta_nca);
            if (!reuse_meta)
                check_space(free_space(session.storage), meta_nca.size);
            const auto meta_rights = stage(session, package, meta_nca, buffer, nullptr, reuse_meta, progress);
            if (meta_nca.staged)
                check(ncmContentStorageFlushPlaceHolder(&session.storage), "Could not flush the title metadata");
            // A rights-encrypted metadata archive needs its ticket before Horizon can mount it.
            session.authorize(package, tickets, meta_rights, progress);
            const PackageMeta meta(MetaFile{}.read(session.storage, meta_nca), meta_nca);
            check_installed_version(session.db, meta);
            check_installed_version(session.other_db, meta);

            struct Job { Nca *archive; const u8 *hash; bool reuse; };
            std::vector<Job> plan;
            std::vector<Nca *> matched;
            uint64_t work_size = meta_nca.size, required_space = 0;
            for (const auto &content : meta.contents)
            {
                check_cancel(progress.cancel);
                const auto found = std::find_if(ncas.begin(), ncas.end(), [&](const Nca &nca) {
                    return !nca.metadata && same_id(nca.id, content.info.content_id);
                });
                const bool fragment = meta.delta_fragment(content);
                if (fragment && found == ncas.end())
                    continue;
                u64 size = 0;
                ncmContentInfoSizeToU64(&content.info, &size);
                if (found == ncas.end() || found->size != size ||
                    std::find(matched.begin(), matched.end(), &*found) != matched.end())
                    throw std::runtime_error("An NCA is missing, duplicated, or the wrong size.");
                matched.push_back(&*found);
                if (fragment)
                    continue;
                const bool reuse = content_exists(session.storage, *found);
                plan.push_back({&*found, content.hash, reuse});
                work_size += found->size;
                if (!reuse)
                    required_space += found->size;
            }
            if (matched.size() + 1 != ncas.size())
                throw std::runtime_error("The package contains archives absent from its CNMT.");
            const auto available = free_space(session.storage);
            const uint64_t staged_meta_size = reuse_meta ? 0 : meta_nca.size;
            progress.required.store(required_space + staged_meta_size);
            progress.available.store(available + staged_meta_size);
            progress.total.store(work_size);
            check_space(available, required_space);

            std::vector<FsRightsId> needed_rights;
            for (const auto &[nca, hash, reuse] : plan)
            {
                const auto rights = stage(session, package, *nca, buffer, hash, reuse, progress);
                if (same_rights_id(rights, FsRightsId{}) || same_rights_id(rights, meta_rights))
                    continue;
                if (std::none_of(needed_rights.begin(), needed_rights.end(), [&](const FsRightsId &needed) {
                        return same_rights_id(needed, rights);
                    }))
                    needed_rights.push_back(rights);
            }
            check(ncmContentStorageFlushPlaceHolder(&session.storage), "Could not flush staged content");
            for (const auto &rights : needed_rights)
                session.authorize(package, tickets, rights, progress);
            progress.committing.store(true);
            check_cancel(progress.cancel);
            session.publish(meta, location);
            s64 available_after = 0;
            if (R_SUCCEEDED(ncmContentStorageGetFreeSpaceSize(&session.storage, &available_after)) && available_after >= 0)
                progress.available_after = static_cast<uint64_t>(available_after);
            diagnostics_log("Package installed: storage=%d title=%016" PRIx64 " application=%016" PRIx64
                            " type=0x%02x version=%u", location, meta.key.id, meta.application_id, meta.key.type, meta.key.version);
        }
    }

    void check_installed(PackageStatus *packages, size_t count, const std::atomic<bool> &cancel)
    {
        std::vector<NcmContentId> ids;
        std::vector<std::optional<size_t>> package_ids(count);
        for (size_t i = 0; i < count && !cancel.load(); ++i)
        {
            if (packages[i].path.empty())
                continue;
            const auto id = package_metadata_id(packages[i]);
            if (!id)
                continue;
            const auto found = std::find_if(ids.begin(), ids.end(), [&](const NcmContentId &entry) {
                return same_id(entry, *id);
            });
            package_ids[i] = found - ids.begin();
            if (found == ids.end())
                ids.push_back(*id);
        }
        if (ids.empty() || cancel.load())
            return;

        const auto orphaned = std::make_unique<bool[]>(ids.size());
        std::vector<uint8_t> on_micro_sd(ids.size()), on_nand(ids.size());
        if (R_FAILED(ncmInitialize()))
            return;
        find_registered_metadata(NcmStorageId_SdCard, ids, orphaned.get(), on_micro_sd, cancel);
        find_registered_metadata(NcmStorageId_BuiltInUser, ids, orphaned.get(), on_nand, cancel);
        ncmExit();

        for (size_t i = 0; i < count; ++i)
        {
            packages[i].installed_on_micro_sd = package_ids[i] && on_micro_sd[*package_ids[i]];
            packages[i].installed_on_nand = package_ids[i] && on_nand[*package_ids[i]];
        }
    }

    std::string estimate_package(const std::string &path, uint64_t expected_size, Estimates &estimates,
                                 const std::atomic<bool> &cancel)
    {
        try
        {
            const Package package(path);
            std::vector<TicketFiles> tickets;
            const auto ncas = package.prepare(expected_size, tickets, cancel);
            check_cancel(cancel);
            const ContentManager content_manager;
            estimates.micro_sd = estimate_space(NcmStorageId_SdCard, ncas, cancel);
            check_cancel(cancel);
            estimates.nand = estimate_space(NcmStorageId_BuiltInUser, ncas, cancel);
            return {};
        }
        catch (const std::exception &error)
        {
            return error.what();
        }
    }

    std::string install_package(const std::string &path, uint64_t expected_size, Destination destination,
                                Progress &progress)
    {
        bool cleanup_failed = false;
        try
        {
            run_install(path, expected_size, destination, progress, cleanup_failed);
            return {};
        }
        catch (const std::exception &error)
        {
            diagnostics_log("Package install failed: %s", error.what());
            return std::string(error.what()) + (cleanup_failed ? " Cleanup did not finish. See nxtor.log." : "");
        }
    }
}
