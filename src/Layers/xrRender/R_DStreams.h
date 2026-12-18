#ifndef r_DStreamsH
#define r_DStreamsH
#pragma once

#if defined(USE_VK)
#include "../xrRenderVK/vkDStreams.h"
#endif

enum
{
	LOCKFLAGS_FLUSH = D3DLOCK_DISCARD,
	LOCKFLAGS_APPEND = D3DLOCK_NOOVERWRITE
};

class ECORE_API _VertexStream
{
private :
	ID3DVertexBuffer* pVB;
	u32 mSize; // size in bytes
	u32 mPosition; // position in bytes
	u32 mDiscardID; // ID of discard - usually for caching
public:
	ID3DVertexBuffer* old_pVB;
#if defined(USE_VK)
	//	Owns the allocation; pVB above is its VkBuffer, kept so every existing
	//	Buffer() caller reads the same member on both backends.
	VK_DynBuffer				vk;
	//	TRUE from vk_frame_begin() until this stream's first Lock of the new
	//	frame consumes it. The explicit flag - not mPosition==mSize - is what
	//	tells Lock whether a would-be wrap is a genuine new frame (reset to
	//	0) or mid-frame growth (grow in place, keep mPosition): a growth can
	//	leave mPosition equal to the new mSize by coincidence, and mistaking
	//	that for frame start would discard this frame's own geometry.
	BOOL						vk_frame_start;
	//	Enforced in every build, not DEBUG-only: GrowNow may move the
	//	backing buffer, which is only safe because there is never more than
	//	one outstanding pointer into this stream. See dbg_lock below for the
	//	D3D-only, debug-only sibling of this check.
	BOOL						vk_locked;
	//	Reservation recorded by Lock() and enforced by Unlock(): a
	//	matching Unlock may report Count <= this value (zero included)
	//	but never a larger Count, and must reuse the same Stride Lock
	//	handed the pointer out for - either would let cursor math or
	//	Flush() reinterpret or run past bytes this Lock never granted.
	u32							vk_reserved_count;
	u32							vk_reserved_stride;
#endif
#ifdef DEBUG
	u32							dbg_lock;
#endif
private:
	void _clear();
public:
	void Create();
	void Destroy();
	void reset_begin();
	void reset_end();

	IC ID3DVertexBuffer* Buffer() { return pVB; }
	IC u32 DiscardID() { return mDiscardID; }
	IC void Flush() { mPosition = mSize; }
#if defined(USE_VK)
	//	Frame-begin replacement for Flush(): mSize first (GrowNow already
	//	keeps this current; this just guards against drift), then mPosition
	//	resets directly to 0 - not through Flush(), which would park it at
	//	mSize and perpetuate the mPosition==mSize sentinel this flag
	//	replaces - then the frame-start flag arms for the next Lock.
	//	NoteFrameHighWater(mPosition) is FIRST: mPosition still reads how
	//	full last frame's slice got here - after it, that fact is gone
	//	(PERF-03a).
	IC void vk_frame_begin() { vk.NoteFrameHighWater(mPosition); mSize = vk.SliceSize(); mPosition = 0; vk_frame_start = TRUE; }
#endif

	void* Lock(u32 vl_Count, u32 Stride, u32& vOffset);
	void Unlock(u32 Count, u32 Stride);
	u32 GetSize() { return mSize; }

	_VertexStream();
	~_VertexStream() { Destroy(); };
};

class ECORE_API _IndexStream
{
private :
	ID3DIndexBuffer* pIB;
	u32 mSize; // real size (usually mCount, aligned on 512b boundary)
	u32 mPosition;
	u32 mDiscardID;
public:
	ID3DIndexBuffer* old_pIB;
#if defined(USE_VK)
	VK_DynBuffer				vk;
	//	See _VertexStream::vk_frame_start / vk_locked - same explicit
	//	frame-start flag and same production one-lock enforcement, mirrored
	//	here because _IndexStream has no dbg_lock sibling at all today.
	BOOL						vk_frame_start;
	BOOL						vk_locked;
	//	See _VertexStream::vk_reserved_count - same reservation recorded
	//	by Lock() and enforced by Unlock() (RealCount <= this value,
	//	zero included).
	u32							vk_reserved_count;
#endif
private:
	void _clear()
	{
		pIB = NULL;
		mSize = 0;
		mPosition = 0;
		mDiscardID = 0;
#if defined(USE_VK)
		vk_frame_start = TRUE;
		vk_locked = FALSE;
		vk_reserved_count = 0;
#endif
	}

public:
	void Create();
	void Destroy();
	void reset_begin();
	void reset_end();

	IC ID3DIndexBuffer* Buffer() { return pIB; }
	IC u32 DiscardID() { return mDiscardID; }
	void Flush() { mPosition = mSize; }
#if defined(USE_VK)
	//	See _VertexStream::vk_frame_begin.
	IC void vk_frame_begin() { vk.NoteFrameHighWater(mPosition); mSize = vk.SliceSize(); mPosition = 0; vk_frame_start = TRUE; }
#endif

	u16* Lock(u32 Count, u32& vOffset);
	void Unlock(u32 RealCount);

	_IndexStream() { _clear(); };
	~_IndexStream() { Destroy(); };
};
#endif
