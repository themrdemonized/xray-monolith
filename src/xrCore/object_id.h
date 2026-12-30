#pragma once

#include <cstdint>

// Runtime identities are independent of spawn, graph, bone and material IDs.
using xr_object_id = std::uint32_t;
constexpr xr_object_id INVALID_OBJECT_ID = 0xffffu;
constexpr xr_object_id LEGACY_OBJECT_ID_MAX = 0xfffeu;
constexpr xr_object_id EXTENDED_OBJECT_ID_MAX = 0xfffffffeu;

constexpr bool valid_object_id_value(xr_object_id id)
{
    return id != INVALID_OBJECT_ID && id <= EXTENDED_OBJECT_ID_MAX;
}
