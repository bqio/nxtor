#pragma once

#include <cstddef>
#include <cstdint>
#include <switch.h>

namespace install
{
    bool same_rights_id(const FsRightsId &left, const FsRightsId &right);
    bool ticket_has_rights(const uint8_t *ticket, size_t size, const FsRightsId &rights);
    Result find_ticket(Service &es, const FsRightsId &rights, bool &found);
    Result import_ticket(Service &es, const void *ticket, size_t ticket_size, const void *cert, size_t cert_size);
    Result remove_ticket(Service &es, const FsRightsId &rights);
}
