#pragma once

#include "../xrCore/object_id.h"

// GOAP packs a per-inventory item slot and action into a 32-bit key. These
// slots are private to one planner; runtime object identities remain 32 bit.
class CObjectIDSlots
{
    xr_map<xr_object_id, u16> m_slots;
    xr_map<u16, xr_object_id> m_objects;

public:
    void clear()
    {
        m_slots.clear();
        m_objects.clear();
    }

    u16 add(xr_object_id id)
    {
        R_ASSERT2(valid_object_id_value(id), "Invalid planner object ID");
        const auto existing = m_slots.find(id);
        if (existing != m_slots.end())
            return existing->second;
        xr_object_id slot = id < INVALID_OBJECT_ID && !m_objects.count(u16(id)) ? id : 0;
        while (slot < INVALID_OBJECT_ID && m_objects.count(u16(slot)))
            ++slot;
        R_ASSERT2(slot < INVALID_OBJECT_ID, "Too many items in one object planner");
        m_slots.emplace(id, u16(slot));
        m_objects.emplace(u16(slot), id);
        return u16(slot);
    }

    u16 slot(xr_object_id id) const
    {
        if (id == INVALID_OBJECT_ID)
            return u16(INVALID_OBJECT_ID);
        const auto found = m_slots.find(id);
        R_ASSERT2(found != m_slots.end(), "Object is not registered in its planner");
        return found->second;
    }

    xr_object_id object(u16 slot) const
    {
        const auto found = m_objects.find(slot);
        return found == m_objects.end() ? INVALID_OBJECT_ID : found->second;
    }

    void remove(xr_object_id id)
    {
        const auto found = m_slots.find(id);
        if (found == m_slots.end())
            return;
        m_objects.erase(found->second);
        m_slots.erase(found);
    }
};
