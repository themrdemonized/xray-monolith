// vkSkinBones.h : bone-palette slices for skinned draws. VK-only.
//
// A skinned palette is a cbuffer block (R5_SkeletonBones / R5_SkeletonBonesPrev,
// Rule 6 of vkShaderShim.cpp) when the shader was built with R5_SKIN_BONE_UBO. The
// legacy path copies the rows into the table's CPU shadow and the shadow into the
// ring for every draw: 3,744 B per palette, 7,648 B per draw with the unused prev
// array. Here the rows go straight into a ring slice of the block's declared size,
// once per (skeleton, frame), and every draw of that skeleton in the frame binds the
// slice instead of the shadow.
//
// Validity. The ring is rewound once per frame, so an entry is live only in the frame
// that wrote it (its stamp is Device.dwFrame + 1). Within that frame the current
// palette is keyed by (ucalc_time, visimask), and the previous palette by the frame
// alone: it is written once, in CSkeletonX::_Render's first call of the frame.
// A slice that holds fewer bones than a later draw needs is extended in place while its
// buffer is still one the ring flushes at frame end; the bones it already holds are never
// rewritten. A slice in a spill buffer the ring has since retired is abandoned for a fresh
// one: the retiring flush ran before the extension's rows were written.
//
// Header-only on purpose: vkSkinBones state is one function-local object, shared by
// vkDraw.cpp (which binds it) and SkeletonX.cpp (which packs into it), and no new
// translation unit has to join the project.
#pragma once
#if defined(USE_VK)
#include "vkConstantRing.h"
#include "vkConstantBuffer.h"
#include "../xrRender/r_constants.h"

extern int r__vk_skin_bone_ubo;   // xrRender_console.cpp: startup latch, feeds R5_SKIN_BONE_UBO
extern int r__vk_skin_bone_cache; // xrRender_console.cpp: live, 0 = per-draw shadow path

// sbones_array[256-22] float4: 234 rows of 16 bytes = 3,744 B, three rows a bone.
static constexpr u32 R5_SKIN_BLOCK_ROWS = 256 - 22;
static constexpr u32 R5_SKIN_BLOCK_BYTES = R5_SKIN_BLOCK_ROWS * 16;
static constexpr u32 R5_SKIN_MAX_BONES = R5_SKIN_BLOCK_ROWS / 3;

// Bits returned by vk_skin_bones_begin. A kind with neither bit takes the legacy
// shadow path (set_ca_rows), exactly as without this path.
enum : u32
{
	VKSKIN_CUR_HIT = 1,
	VKSKIN_CUR_FILL = 2,
	VKSKIN_PREV_HIT = 4,
	VKSKIN_PREV_FILL = 8,
};

// One palette's slice in the ring.
struct VK_SkinSlice
{
	Fvector4* rows = nullptr; // CPU view of the slice; valid until the frame ends
	VkBuffer buffer = VK_NULL_HANDLE;
	u32 offset = 0;
	u32 bones = 0;            // bones written so far
};

struct VK_SkinCacheEntry
{
	const void* parent = nullptr;
	u32 stamp = 0;            // frame + 1 of the frame that owns the entry; 0 = never used
	u32 ucalc_time = 0;       // key of `cur`
	u64 visimask = 0;         // key of `cur`
	VK_SkinSlice cur;
	VK_SkinSlice prev;
};

// What the next draw binds in place of `shadow`, the block's CPU shadow (identity).
struct VK_SkinBind
{
	const VK_ConstantBufferShadow* shadow = nullptr;
	VkBuffer buffer = VK_NULL_HANDLE;
	u32 offset = 0;
};

struct VK_SkinBonesState
{
	enum : u32
	{
		Slots = 512, // power of two
		Probes = 8,
	};
	VK_SkinCacheEntry table[Slots];
	VK_SkinBind pending[2]; // [0] current palette, [1] previous palette
};

inline VK_SkinBonesState& vk_skin_state()
{
	static VK_SkinBonesState s;
	return s;
}

// Forgets every entry and pending bind. The slices name ConstantRingVK's buffer, which a
// device teardown destroys; the frame stamp alone would keep them live if the ring were
// recreated inside the frame that wrote them.
inline void vk_skin_reset()
{
	VK_SkinBonesState& st = vk_skin_state();
	for (VK_SkinCacheEntry& e : st.table)
		e = VK_SkinCacheEntry();
	st.pending[0] = VK_SkinBind();
	st.pending[1] = VK_SkinBind();
}

// The shadow of the block that holds `C` when that block is a skin palette: a VS-stage
// block of exactly R5_SKIN_BLOCK_BYTES. Anything else (no cbuffer, a mod's other size,
// a prev array folded into $Globals) is the legacy path. `index` gets the block index.
inline const VK_ConstantBufferShadow* vk_skin_block_of(const R_constant_table* T, const R_constant* C, u32& index)
{
	if (!T || !C || 0 == (C->destination & RC_dest_vertex))
		return nullptr;
	index = (C->destination & RC_dest_vertex_cb_index_mask) >> RC_dest_vertex_cb_index_shift;
	for (const R_constant_table::vk_block_record& b : T->m_VKBlocks)
	{
		if ((b.key & (CB_BufferTypeMask | CB_BufferIndexMask)) == (CB_BufferVertexShader | index))
			return b.size == R5_SKIN_BLOCK_BYTES ? &b.shadow : nullptr;
	}
	return nullptr;
}

// The live entry for `parent` this frame, claiming a stale slot when it is new. Null
// when all probes are taken this frame.
inline VK_SkinCacheEntry* vk_skin_entry(VK_SkinBonesState& st, const void* parent, u32 stamp)
{
	const u64 hh = (u64(uintptr_t(parent)) >> 4) * 0x9E3779B97F4A7C15ull;
	const u32 h = u32(hh >> 55); // 9 bits
	VK_SkinCacheEntry* free_slot = nullptr;
	for (u32 k = 0; k < VK_SkinBonesState::Probes; ++k)
	{
		VK_SkinCacheEntry& e = st.table[(h + k) & (VK_SkinBonesState::Slots - 1)];
		if (e.stamp == stamp && e.parent == parent)
			return &e;
		if (!free_slot && e.stamp != stamp)
			free_slot = &e;
	}
	if (!free_slot)
		return nullptr;
	*free_slot = VK_SkinCacheEntry();
	free_slot->parent = parent;
	free_slot->stamp = stamp;
	return free_slot;
}

// True while rows written into `s` still reach the GPU: its buffer is the ring's primary or
// the spill buffer the next Flush() covers. A retired spill buffer is not.
inline bool vk_skin_slice_flushable(const VK_SkinSlice& s)
{
	return s.buffer == ConstantRingVK.buffer || s.buffer == ConstantRingVK.spill_buffer;
}

// Gives a palette its slice for `bone_count` bones. Returns 1 (HIT: already written, nothing
// to pack), 2 (FILL: pack bones [*from, bone_count) into *dst) or 0 (ring full: legacy).
inline u32 vk_skin_slice_fill(VK_SkinSlice& s, u32 bone_count, Fvector4** dst, u32* from)
{
	if (s.rows && s.bones >= bone_count)
		return 1;
	//	Draws already recorded keep the abandoned slice's buffer and offset in their own binds.
	if (s.rows && !vk_skin_slice_flushable(s))
		s = VK_SkinSlice();
	if (!s.rows)
	{
		VkBuffer buf = VK_NULL_HANDLE;
		u32 off = 0;
		void* p = ConstantRingVK.Alloc(R5_SKIN_BLOCK_BYTES, off, buf);
		if (!p)
			return 0;
		s.rows = static_cast<Fvector4*>(p);
		s.buffer = buf;
		s.offset = off;
		s.bones = 0;
	}
	*dst = s.rows;
	*from = s.bones;
	s.bones = bone_count;
	return 2;
}

// Called by CSkeletonX::_Render under its UCalc_Mutex, before the chunk loop of a skinned
// draw. `array` / `array_prev` are the palette constants of the bound table (array_prev null
// when the previous palette is not sent). Whatever the answer, a HIT or FILL leaves the
// palette pending for the draw that follows, so PrepareDrawVK binds the slice and never the
// shadow. Returns the VKSKIN_* bits; 0 means both kinds take the legacy path.
inline u32 vk_skin_bones_begin(const void* parent, u32 ucalc_time, u64 visimask, u32 bone_count,
    const R_constant_table* T, const R_constant* array, const R_constant* array_prev,
    Fvector4** cur_dst, u32* cur_from, Fvector4** prev_dst, u32* prev_from)
{
	VK_SkinBonesState& st = vk_skin_state();
	st.pending[0] = VK_SkinBind();
	st.pending[1] = VK_SkinBind();
	*cur_dst = *prev_dst = nullptr;
	*cur_from = *prev_from = 0;
	if (!r__vk_skin_bone_ubo || !r__vk_skin_bone_cache || bone_count == 0 || bone_count > R5_SKIN_MAX_BONES)
		return 0;

	u32 cur_index = 0, prev_index = 0;
	const VK_ConstantBufferShadow* cur_shadow = vk_skin_block_of(T, array, cur_index);
	const VK_ConstantBufferShadow* prev_shadow = vk_skin_block_of(T, array_prev, prev_index);
	if (prev_shadow && cur_shadow && prev_index == cur_index)
		prev_shadow = nullptr; // one block cannot hold both palettes
	if (!cur_shadow && !prev_shadow)
		return 0;

	const u32 stamp = Device.dwFrame + 1;
	VK_SkinCacheEntry* e = vk_skin_entry(st, parent, stamp);
	if (!e)
		return 0;

	u32 bits = 0;
	if (cur_shadow)
	{
		if (e->ucalc_time != ucalc_time || e->visimask != visimask)
		{
			e->ucalc_time = ucalc_time;
			e->visimask = visimask;
			e->cur = VK_SkinSlice();
		}
		const u32 r = vk_skin_slice_fill(e->cur, bone_count, cur_dst, cur_from);
		if (r)
		{
			bits |= (r == 1) ? VKSKIN_CUR_HIT : VKSKIN_CUR_FILL;
			st.pending[0] = VK_SkinBind{cur_shadow, e->cur.buffer, e->cur.offset};
		}
	}
	if (prev_shadow)
	{
		const u32 r = vk_skin_slice_fill(e->prev, bone_count, prev_dst, prev_from);
		if (r)
		{
			bits |= (r == 1) ? VKSKIN_PREV_HIT : VKSKIN_PREV_FILL;
			st.pending[1] = VK_SkinBind{prev_shadow, e->prev.buffer, e->prev.offset};
		}
	}
	//	Allocating the previous palette can retire the spill buffer that holds the current
	//	palette's fresh slice before its rows are written. Take a new slice, which lands in
	//	the spill buffer just made and has room: a spill buffer is created with headroom.
	if ((bits & VKSKIN_CUR_FILL) && !vk_skin_slice_flushable(e->cur))
	{
		bits &= ~u32(VKSKIN_CUR_FILL);
		st.pending[0] = VK_SkinBind();
		e->cur = VK_SkinSlice();
		if (vk_skin_slice_fill(e->cur, bone_count, cur_dst, cur_from))
		{
			bits |= VKSKIN_CUR_FILL;
			st.pending[0] = VK_SkinBind{cur_shadow, e->cur.buffer, e->cur.offset};
		}
	}
	return bits;
}

// The palette bound for the draw being recorded, when `shadow` is a palette block with a slice
// this draw. Null otherwise (the shadow path).
inline const VK_SkinBind* vk_skin_pending_for(const VK_ConstantBufferShadow* shadow)
{
	if (!shadow)
		return nullptr;
	VK_SkinBonesState& st = vk_skin_state();
	if (shadow == st.pending[0].shadow)
		return &st.pending[0];
	if (shadow == st.pending[1].shadow)
		return &st.pending[1];
	return nullptr;
}

// Ends the pending binds. PrepareDrawVK calls it on every return path, so a palette set for one
// skinned draw can never reach the next draw.
inline void vk_skin_clear_pending()
{
	VK_SkinBonesState& st = vk_skin_state();
	st.pending[0] = VK_SkinBind();
	st.pending[1] = VK_SkinBind();
}

#endif	//	USE_VK
