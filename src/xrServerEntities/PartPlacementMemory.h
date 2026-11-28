////////////////////////////////////////////////////////////////////////////
//	Module 		: PartPlacementMemory.h
//	Description : The player's part placements: where they last had a part on a
//	              mount, per mount set (WEAPON_ENGINE_PLAN.md 8.4)
////////////////////////////////////////////////////////////////////////////

#pragma once

class NET_Packet;

// One remembered placement. mounts is the mount set section (the `part_mounts` a gun or part names), so guns that
// share a mount set share what the player tuned on it. The values are the part's rail_pos and mount_adjust props as
// they were (normalised); an empty one means the part's default.
struct SPartPlacementMemo
{
	shared_str mounts;
	shared_str mount;
	shared_str part;
	shared_str rail_pos;
	shared_str mount_adjust;
};

// Kept on the actor's server entity and saved with it. Oldest entries go first past the cap.
class CPartPlacementMemory
{
public:
	enum { CAP = 256 };

	const SPartPlacementMemo* find(const shared_str& mounts, const shared_str& mount, const shared_str& part) const;
	// Remembers the values (most recent last). Both empty: forgets the entry. true when something changed.
	bool remember(const shared_str& mounts, const shared_str& mount, const shared_str& part, LPCSTR rail_pos, LPCSTR mount_adjust);
	bool forget(const shared_str& mounts, const shared_str& mount, const shared_str& part);
	void clear() { m_entries.clear(); }
	const xr_vector<SPartPlacementMemo>& entries() const { return m_entries; }

	// A tagged block, so a reader can tell it from other trailing bytes and skip a newer layout
	void write(NET_Packet& P) const;
	bool read(NET_Packet& P);

private:
	xr_vector<SPartPlacementMemo> m_entries;
};
