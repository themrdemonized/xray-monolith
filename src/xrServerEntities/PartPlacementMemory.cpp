////////////////////////////////////////////////////////////////////////////
//	Module 		: PartPlacementMemory.cpp
//	Description : The player's part placements (WEAPON_ENGINE_PLAN.md 8.4)
////////////////////////////////////////////////////////////////////////////

#include "stdafx.h"
#include "PartPlacementMemory.h"

static const u32 MEMO_TAG = 0x5050574d; // "MWPP"
static const u8 MEMO_VERSION = 1;

const SPartPlacementMemo* CPartPlacementMemory::find(const shared_str& mounts, const shared_str& mount, const shared_str& part) const
{
	for (const SPartPlacementMemo& e : m_entries)
		if (e.mounts == mounts && e.mount == mount && e.part == part)
			return &e;
	return nullptr;
}

bool CPartPlacementMemory::forget(const shared_str& mounts, const shared_str& mount, const shared_str& part)
{
	for (auto it = m_entries.begin(); it != m_entries.end(); ++it)
		if (it->mounts == mounts && it->mount == mount && it->part == part)
		{
			m_entries.erase(it);
			return true;
		}
	return false;
}

bool CPartPlacementMemory::remember(const shared_str& mounts, const shared_str& mount, const shared_str& part, LPCSTR rail_pos, LPCSTR mount_adjust)
{
	if (!mounts.size() || !mount.size() || !part.size())
		return false;
	const bool none = (!rail_pos || !*rail_pos) && (!mount_adjust || !*mount_adjust);
	if (none)
		return forget(mounts, mount, part);

	SPartPlacementMemo e;
	e.mounts = mounts;
	e.mount = mount;
	e.part = part;
	e.rail_pos = rail_pos && *rail_pos ? rail_pos : nullptr;
	e.mount_adjust = mount_adjust && *mount_adjust ? mount_adjust : nullptr;

	if (const SPartPlacementMemo* old = find(mounts, mount, part))
		if (old->rail_pos == e.rail_pos && old->mount_adjust == e.mount_adjust && &m_entries.back() == old)
			return false;
	forget(mounts, mount, part);
	m_entries.push_back(e);
	if (m_entries.size() > CAP)
		m_entries.erase(m_entries.begin(), m_entries.begin() + (m_entries.size() - CAP));
	return true;
}

void CPartPlacementMemory::write(NET_Packet& P) const
{
	P.w_u32(MEMO_TAG);
	P.w_u8(MEMO_VERSION);
	P.w_u16(u16(m_entries.size()));
	for (const SPartPlacementMemo& e : m_entries)
	{
		P.w_stringZ(e.mounts);
		P.w_stringZ(e.mount);
		P.w_stringZ(e.part);
		P.w_stringZ(e.rail_pos);
		P.w_stringZ(e.mount_adjust);
	}
}

bool CPartPlacementMemory::read(NET_Packet& P)
{
	m_entries.clear();
	if (P.r_elapsed() < 7 || P.r_u32() != MEMO_TAG)
		return false;
	if (P.r_u8() != MEMO_VERSION)
		return false; // a newer layout: start empty rather than misread it
	const u16 n = P.r_u16();
	for (u16 i = 0; i < n && P.r_elapsed() > 0; ++i)
	{
		SPartPlacementMemo e;
		P.r_stringZ(e.mounts);
		P.r_stringZ(e.mount);
		P.r_stringZ(e.part);
		P.r_stringZ(e.rail_pos);
		P.r_stringZ(e.mount_adjust);
		if (e.mounts.size() && e.mount.size() && e.part.size())
			m_entries.push_back(e);
	}
	return true;
}
