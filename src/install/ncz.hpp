#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace install
{
    class Ncz {
    public:
        using Read = std::function<void(uint64_t, void *, size_t)>;
        using Write = std::function<void(const uint8_t *, size_t)>;

        Ncz(uint64_t stored_size, Read read);
        uint64_t size() const { return restored_size; }
        void restore(const Write &write, const std::atomic<bool> &cancel) const;

    private:
        struct Section {
            uint64_t end;
            bool ctr = false;
            std::array<uint8_t, 16> key{}, counter{};
        };

        Read read;
        uint64_t stored_size, restored_size = 0;
        uint64_t data_offset = 0, block_table = 0, block_size = 0;
        uint32_t block_count = 0;
        std::vector<Section> sections;
    };
}
