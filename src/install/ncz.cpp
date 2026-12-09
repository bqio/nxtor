#include "ncz.hpp"

#include <algorithm>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <switch.h>
#include <zstd.h>

namespace install
{
    namespace
    {
        constexpr uint64_t nca_header_size = 0x4000;
        // A BKTR patch can have one NCZ entry per encryption subsection.
        constexpr uint64_t max_sections = 1ULL << 20;
        constexpr size_t buffer_size = 256 * 1024;

        void check_cancel(const std::atomic<bool> &cancel)
        {
            if (cancel.load())
                throw std::runtime_error("Installation cancelled.");
        }

        void check_zstd(size_t result)
        {
            if (ZSTD_isError(result))
                throw std::runtime_error(std::string("Could not decompress the NSZ: ") + ZSTD_getErrorName(result));
        }

        struct Decoder {
            const Ncz::Read &read;
            const std::atomic<bool> &cancel;
            std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> context{ZSTD_createDCtx(), ZSTD_freeDCtx};
            std::vector<uint8_t> input = std::vector<uint8_t>(buffer_size);
            std::vector<uint8_t> output = std::vector<uint8_t>(buffer_size);

            template <class Emit>
            void frame(uint64_t offset, uint64_t stored, uint64_t unpacked, Emit emit)
            {
                if (!context)
                    throw std::runtime_error("Could not allocate the NSZ decoder.");
                check_zstd(ZSTD_DCtx_reset(context.get(), ZSTD_reset_session_only));
                // Standard high-compression NSZs use up to 128 MiB of history.
                check_zstd(ZSTD_DCtx_setParameter(context.get(), ZSTD_d_windowLogMax, 27));
                const uint64_t end = offset + stored;
                ZSTD_inBuffer source{input.data(), 0, 0};
                for (;;)
                {
                    check_cancel(cancel);
                    if (source.pos == source.size && offset < end)
                    {
                        source = {input.data(), static_cast<size_t>(std::min<uint64_t>(input.size(), end - offset)), 0};
                        read(offset, input.data(), source.size);
                        offset += source.size;
                    }
                    const auto previous = source.pos;
                    ZSTD_outBuffer decoded{output.data(), output.size(), 0};
                    const auto remaining = ZSTD_decompressStream(context.get(), &decoded, &source);
                    check_zstd(remaining);
                    if (decoded.pos > unpacked)
                        throw std::runtime_error("The NCZ expands past the declared content size.");
                    emit(output.data(), decoded.pos);
                    unpacked -= decoded.pos;
                    if (!remaining)
                    {
                        if (offset != end || source.pos != source.size || unpacked)
                            throw std::runtime_error("The NCZ stream size does not match its header.");
                        return;
                    }
                    if (previous == source.pos && !decoded.pos)
                        throw std::runtime_error("Incomplete compressed data in the NSZ.");
                }
            }
        };
    }

    Ncz::Ncz(uint64_t stored_size, Read read) : read(std::move(read)), stored_size(stored_size)
    {
        struct Header { char magic[8]; uint64_t count; } header{};
        struct Entry {
            uint64_t offset, size, mode, reserved;
            std::array<uint8_t, 16> key, counter;
        };
        struct BlockHeader {
            char magic[8];
            uint8_t version, type, reserved, exponent;
            uint32_t count;
            uint64_t unpacked_size;
        } blocks{};
        static_assert(sizeof(Header) == 16 && sizeof(Entry) == 64 && sizeof(BlockHeader) == 24);

        if (stored_size < nca_header_size + sizeof(header))
            throw std::runtime_error("Truncated NCZ header.");
        this->read(nca_header_size, &header, sizeof(header));
        auto cursor = nca_header_size + sizeof(header);
        if (std::memcmp(header.magic, "NCZSECTN", 8) != 0)
            throw std::runtime_error("Missing NCZSECTN signature in the NCZ header.");
        if (!header.count)
            throw std::runtime_error("The NCZ section table is empty.");
        if (stored_size - cursor < sizeof(blocks.magic)
            || header.count > (stored_size - cursor - sizeof(blocks.magic)) / sizeof(Entry))
            throw std::runtime_error("The NCZ section table exceeds the archive entry.");
        if (header.count > max_sections)
            throw std::runtime_error("Too many NCZ sections (" + std::to_string(header.count) + ").");

        std::array<Entry, 128> entries;
        sections.reserve(static_cast<size_t>(header.count) + 1);
        restored_size = nca_header_size;
        uint64_t previous_end = 0;
        constexpr uint64_t size_limit = (1ULL << 40) - 1;
        for (uint64_t index = 0; index < header.count; ++index)
        {
            const auto slot = index % entries.size();
            if (slot == 0)
            {
                const auto bytes = std::min<uint64_t>(entries.size(), header.count - index) * sizeof(Entry);
                this->read(cursor, entries.data(), bytes);
                cursor += bytes;
            }
            const auto &entry = entries[slot];
            if (!entry.size || entry.offset < previous_end || entry.offset > size_limit
                || entry.size > size_limit - entry.offset)
                throw std::runtime_error("Invalid NCZ section range.");
            previous_end = entry.offset + entry.size;
            if (previous_end <= nca_header_size)
                continue;
            if (entry.offset > restored_size)
            {
                if (restored_size != nca_header_size)
                    throw std::runtime_error("Unsupported gap between NCZ sections.");
                sections.push_back({entry.offset});
            }
            restored_size = previous_end;
            sections.push_back({restored_size, entry.mode == 3 || entry.mode == 4, entry.key, entry.counter});
        }
        if (sections.empty())
            throw std::runtime_error("The NCZ has no compressed content.");

        data_offset = cursor;
        this->read(cursor, blocks.magic, sizeof(blocks.magic));
        if (std::memcmp(blocks.magic, "NCZBLOCK", 8) != 0)
            return;
        if (sizeof(blocks) > stored_size - cursor)
            throw std::runtime_error("Truncated NCZ block header.");
        this->read(cursor, &blocks, sizeof(blocks));
        if (blocks.version != 2 || blocks.type != 1 || blocks.exponent < 14 || blocks.exponent > 32)
            throw std::runtime_error("Unsupported NCZ block format.");
        block_size = uint64_t(1) << blocks.exponent;
        block_table = cursor + sizeof(blocks);
        block_count = blocks.count;
        const uint64_t unpacked = restored_size - nca_header_size;
        const uint64_t table_bytes = uint64_t(block_count) * sizeof(uint32_t);
        if (blocks.unpacked_size != unpacked || block_count != (unpacked + block_size - 1) / block_size
            || table_bytes >= stored_size - block_table)
            throw std::runtime_error("Invalid NCZ block table.");
        data_offset = block_table + table_bytes;
    }

    void Ncz::restore(const Write &write, const std::atomic<bool> &cancel) const
    {
        check_cancel(cancel);
        Decoder decoder{read, cancel};
        read(0, decoder.output.data(), nca_header_size);
        write(decoder.output.data(), nca_header_size);

        size_t section_index = 0;
        uint64_t position = nca_header_size;
        const auto emit = [&](uint8_t *data, size_t size) {
            while (size)
            {
                const auto &section = sections[section_index];
                const auto chunk = static_cast<size_t>(std::min<uint64_t>(size, section.end - position));
                if (section.ctr)
                {
                    auto counter = section.counter;
                    uint64_t block = position / 16;
                    for (size_t i = counter.size(); i > 8; --i)
                    {
                        counter[i - 1] = static_cast<uint8_t>(block);
                        block >>= 8;
                    }
                    Aes128CtrContext ctr{};
                    aes128CtrContextCreate(&ctr, section.key.data(), counter.data());
                    if (const auto skip = position % 16)
                    {
                        uint8_t padding[16]{};
                        aes128CtrCrypt(&ctr, padding, padding, skip);
                    }
                    aes128CtrCrypt(&ctr, data, data, chunk);
                }
                write(data, chunk);
                position += chunk;
                data += chunk;
                size -= chunk;
                if (position == section.end)
                    ++section_index;
            }
        };

        if (!block_count)
        {
            decoder.frame(data_offset, stored_size - data_offset, restored_size - nca_header_size, emit);
            return;
        }

        std::array<uint32_t, 1024> compressed_sizes{};
        auto offset = data_offset;
        for (uint32_t index = 0; index < block_count; ++index)
        {
            check_cancel(cancel);
            const size_t slot = index % compressed_sizes.size();
            if (slot == 0)
            {
                const auto count = std::min<size_t>(compressed_sizes.size(), block_count - index);
                read(block_table + uint64_t(index) * sizeof(uint32_t), compressed_sizes.data(), count * sizeof(uint32_t));
            }
            const uint64_t stored = compressed_sizes[slot];
            const uint64_t unpacked = std::min(block_size, restored_size - position);
            if (!stored || stored > unpacked || stored > stored_size - offset)
                throw std::runtime_error("Invalid NCZ block size.");
            if (stored < unpacked)
                decoder.frame(offset, stored, unpacked, emit);
            else
            {
                for (uint64_t copied = 0; copied < stored;)
                {
                    check_cancel(cancel);
                    const auto size = static_cast<size_t>(std::min<uint64_t>(decoder.output.size(), stored - copied));
                    read(offset + copied, decoder.output.data(), size);
                    emit(decoder.output.data(), size);
                    copied += size;
                }
            }
            offset += stored;
        }
        if (offset != stored_size || position != restored_size)
            throw std::runtime_error("The NCZ blocks do not match the archive size.");
    }
}
