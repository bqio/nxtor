#include "ticket.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace install
{
    bool same_rights_id(const FsRightsId &left, const FsRightsId &right)
    {
        return std::memcmp(left.c, right.c, sizeof(left.c)) == 0;
    }

    bool ticket_has_rights(const uint8_t *ticket, size_t size, const FsRightsId &rights)
    {
        uint32_t type = 0;
        if (size < sizeof(type))
            return false;
        std::memcpy(&type, ticket, sizeof(type));
        // Switch tickets encode the signature type in little endian.
        constexpr size_t signature_block_sizes[] = {0x240, 0x140, 0x80, 0x240, 0x140, 0x80, 0x40};
        if (type < 0x10000 || type > 0x10006)
            return false;
        const auto data_offset = signature_block_sizes[type - 0x10000];
        return size >= data_offset + 0x180 && ticket[data_offset + 0x140] == 2
            && std::memcmp(ticket + data_offset + 0x160, rights.c, sizeof(rights.c)) == 0;
    }

    Result find_ticket(Service &es, const FsRightsId &rights, bool &found)
    {
        found = false;
        for (u32 kind = 0; kind < 2; ++kind)
        {
            // ES exposes separate inventories for common and personalized tickets.
            s32 count = 0;
            Result result = serviceDispatchOut(&es, 9 + kind, count);
            if (R_FAILED(result))
                return result;
            constexpr Result bad_inventory = MAKERESULT(Module_Libnx, LibnxError_BadInput);
            if (count < 0 || count > 65536)
                return bad_inventory;
            std::array<FsRightsId, 256> ids{};
            for (s32 offset = 0; offset < count;)
            {
                const auto capacity = std::min<s32>(ids.size(), count - offset);
                s32 written = 0;
                result = serviceDispatchInOut(&es, 11 + kind, offset, written,
                    .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
                    .buffers = { { ids.data(), static_cast<size_t>(capacity) * sizeof(FsRightsId) } });
                if (R_FAILED(result))
                    return result;
                if (written <= 0 || written > capacity)
                    return bad_inventory;
                if (std::any_of(ids.begin(), ids.begin() + written, [&](const FsRightsId &id) {
                        return same_rights_id(id, rights);
                    }))
                {
                    found = true;
                    return 0;
                }
                offset += written;
            }
        }
        return 0;
    }

    Result import_ticket(Service &es, const void *ticket, size_t ticket_size, const void *cert, size_t cert_size)
    {
        return serviceDispatch(&es, 1,
            .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In, SfBufferAttr_HipcMapAlias | SfBufferAttr_In },
            .buffers = { { ticket, ticket_size }, { cert, cert_size } });
    }

    Result remove_ticket(Service &es, const FsRightsId &rights)
    {
        return serviceDispatch(&es, 3,
            .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In },
            .buffers = { { &rights, sizeof(rights) } });
    }
}
