// vkDStreams.cpp : see vkDStreams.h.

#include "stdafx.h"
#include "vkDStreams.h"
#include "vkLog.h"
#include "../xrRender/ResourceManager.h"
#include "../xrRender/R_DStreams.h"
#include "../xrRender/dxRenderDeviceRender.h"
#include "vkDebugGate.h"

bool r5_throttled(u32& next, u32 period_ms); // r5_stubs.cpp

extern int rsDVB_Size;
extern int rsDIB_Size;

//	The shared dynamic streams, for the periodic and shutdown lines. Set by the
//	streams' Create, cleared by their Destroy; the one-frame-slot QuadIB never
//	registers.
static VK_DynBuffer* s_dyn_vb = nullptr;
static VK_DynBuffer* s_dyn_ib = nullptr;

static u32 dyn_kb(u32 bytes) { return (bytes + 1023) / 1024; }

BOOL VK_DynBuffer::Allocate(u32 slice_size)
{
	//	m_buffer.size (the memory-statistics field below) and FrameBase()'s
	//	slice_size * frame-index product both compute in u32; refuse here,
	//	before either ever runs, rather than let the total silently wrap.
	//	This is the only place the total size is decided, so every later
	//	u32 use of slice_size * m_frames - including FrameBase(), which has
	//	no cheap way to re-check on its own hot path - is safe once this
	//	passes.
	if (u64(slice_size) * m_frames > 0xFFFFFFFFu)
	{
		VkLog(ELogCategory::Memory, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK_DynBuffer[%s]: %u KB x %u frames overflows - refusing", m_name.c_str(), slice_size / 1024,
		    m_frames);
		m_buffer.handle = nullptr;
		m_alloc = VK_NULL_HANDLE;
		m_slice_size = 0;
		return FALSE;
	}

	VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	bci.size = VkDeviceSize(slice_size) * m_frames;
	bci.usage = m_index ? VK_BUFFER_USAGE_INDEX_BUFFER_BIT : VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;

	// Same allocation policy as VK_ConstantRing: VMA_MEMORY_USAGE_CPU_TO_GPU is
	// deprecated and only guarantees HOST_VISIBLE, which would let the GPU read
	// stale geometry with nothing in validation to say so.
	VmaAllocationCreateInfo aci{};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;

	VmaAllocationInfo ai;
	VkBuffer buffer = VK_NULL_HANDLE;
	if (vmaCreateBuffer(HWVK.vma_allocator, &bci, &aci, &buffer, &m_alloc, &ai) != VK_SUCCESS)
	{
		VkLog(ELogCategory::Memory, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK_DynBuffer[%s]: vmaCreateBuffer failed for %u KB", m_name.c_str(), u32(bci.size / 1024));
		m_buffer.handle = nullptr;
		m_alloc = VK_NULL_HANDLE;
		m_slice_size = 0;
		return FALSE;
	}
	m_buffer.handle = buffer;
	m_buffer.size = u32(bci.size);
	m_mapped = ai.pMappedData;
	m_slice_size = slice_size;

	VkMemoryPropertyFlags props = 0;
	vmaGetAllocationMemoryProperties(HWVK.vma_allocator, m_alloc, &props);
	m_coherent = (props & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) ? TRUE : FALSE;
	if (!m_coherent)
		VkLog(ELogCategory::Memory, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK_DynBuffer[%s]: heap is not HOST_COHERENT - Flush() now pays for an "
		    "explicit vmaFlushAllocation on every lock", m_name.c_str());

	VkLog(ELogCategory::Memory, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK_DynBuffer[%s]: %u KB per frame, %u frames", m_name.c_str(), slice_size / 1024, m_frames);
	return TRUE;
}

BOOL VK_DynBuffer::Create(u32 slice_size, BOOL index, LPCSTR debug_name, u32 frames)
{
	Destroy();

	m_name = debug_name ? debug_name : "dynamic";
	m_frames = frames ? frames : 1;
	m_index = index;

	return Allocate(slice_size);
}

void VK_DynBuffer::Destroy()
{
	if (m_buffer.handle)
	{
		// Callers reach here from reset_begin (device reset) and from teardown,
		// both of which have already idled the device. Destroying a buffer the
		// GPU is still reading is silent corruption, not a validation error.
		vmaDestroyBuffer(HWVK.vma_allocator, Handle(), m_alloc);
		m_buffer.handle = nullptr;
		m_buffer.size = 0;
		m_alloc = VK_NULL_HANDLE;
		m_mapped = nullptr;
		m_slice_size = 0;
		m_frames = 1;
	}
}

void VK_DynBuffer::FoldPeak(u32 position)
{
	//	The index stream counts indices; every figure here is bytes. The stream
	//	already refuses a byte position past u32.
	const u32 bytes = m_index ? position * 2u : position;
	frame_peak = bytes;
	if (bytes > window_peak)
		window_peak = bytes;
	if (bytes > frame_peak_max)
	{
		frame_peak_max = bytes;
		frame_peak_max_frame = Device.dwFrame;
	}
}

void VK_DynBuffer::NoteFrameHighWater(u32 position)
{
	FoldPeak(position);

	//	The vertex stream's frame-begin call comes first, so by the time the
	//	index stream's arrives both windows hold the frame that just ended.
	static u32 s_next_report = 0;
	if (this != s_dyn_ib || !s_dyn_vb || !RenderDebug::Enabled() || !r5_throttled(s_next_report, 1000))
		return;
	VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK dyn streams: VB peak %u KB window / %u KB total of %u KB, grows %u | IB peak %u KB window / %u KB total of %u KB, grows %u",
	    dyn_kb(s_dyn_vb->WindowPeak()), dyn_kb(s_dyn_vb->FramePeakMax()), dyn_kb(s_dyn_vb->SliceSize()), s_dyn_vb->Grows(),
	    dyn_kb(WindowPeak()), dyn_kb(FramePeakMax()), dyn_kb(SliceSize()), Grows());
	s_dyn_vb->ResetWindowPeak();
	ResetWindowPeak();
}

BOOL VK_DynBuffer::GrowNow(u32 used_prefix_bytes, u32 required_end_bytes)
{
	if (!m_buffer.handle)
		return FALSE;
	if (required_end_bytes <= m_slice_size)
		return TRUE;

	//	Host-visible memory, times every frame in flight, so this cannot grow
	//	without bound on its own initiative - doubling converges fast on a
	//	scene's real peak. required_end_bytes is what THIS call needs right
	//	now, though, and always wins over the ceiling: a lock about to fail
	const u32 ceiling = m_index ? 16u * 1024 * 1024 : 128u * 1024 * 1024;
	u32 want = m_slice_size;
	while (want < required_end_bytes)
	{
		//	Widen before narrowing back to `want`: want*2 as u32 can wrap,
		//	and a wrapped value would otherwise slip into the loop's own
		//	`want < required_end_bytes` test undetected.
		u64 doubled64 = u64(want) * 2u;
		if (doubled64 > 0xFFFFFFFFu)
		{
			want = required_end_bytes;
			break;
		}
		want = u32(doubled64);
	}
	if (want > ceiling)
		want = (required_end_bytes > ceiling) ? required_end_bytes : ceiling;

	//	Allocate() itself refuses (and logs) a want*m_frames that would
	//	overflow the u32 stats/FrameBase math - nothing further to check
	//	here before calling it.

	//	Command buffers already recorded name the old buffer, so it cannot be
	//	freed here. The static-buffer registry retires it against the frame
	//	timeline and frees it once the last frame using it has completed -
	//	the same handoff VK_ConstantRing::Grow uses.
	VkBuffer old_buffer = Handle();
	VmaAllocation old_alloc = m_alloc;
	void* old_mapped = m_mapped;
	const u32 old_base = FrameBase();
	const u32 old_slice = m_slice_size;
	const u32 old_total = m_buffer.size;

	if (!Allocate(want))
	{
		//	Allocate() clears the handle/alloc/slice fields on its own
		//	failure path - put the old, still-good state straight back so
		//	the caller keeps a working (if undersized) buffer instead of a
		//	dead one.
		m_buffer.handle = old_buffer;
		m_buffer.size = old_total;
		m_alloc = old_alloc;
		m_mapped = old_mapped;
		m_slice_size = old_slice;
		VkLog(ELogCategory::Memory, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK_DynBuffer[%s]: grow to %u KB failed - keeping %u KB", m_name.c_str(), want / 1024,
		    old_slice / 1024);
		return FALSE;
	}

	//	Copy forward only what THIS frame has written so far, from its old
	//	slice into the same offsets of the new one. The old mapping is
	//	write-combined (HOST_ACCESS_SEQUENTIAL_WRITE) memory, so this is an
	//	uncached read and slow, but it runs only on a mid-frame grow, which
	//	a sized-to-fit stream does not do in steady state. The OTHER
	//	frames-in-flight slices in the OLD buffer belong to command buffers
	//	already recorded against it, which is why it is retired below rather
	//	than freed outright - they keep reading it, untouched, until the GPU
	//	is done with them. Flush() adds the non-coherent flush when needed.
	if (used_prefix_bytes)
	{
		R_ASSERT(used_prefix_bytes <= old_slice);
		memcpy((u8*)m_mapped + FrameBase(), (u8*)old_mapped + old_base, used_prefix_bytes);
		Flush(0, used_prefix_bytes);
	}

	HWVK.RegisterStaticBuffer(old_buffer, old_alloc);
	HWVK.DestroyStaticBuffer(old_buffer);
	++grows;
	VkLog(ELogCategory::Memory, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
	    "VK_DynBuffer[%s]: grew %u KB -> %u KB per frame (immediate, %u byte prefix preserved)",
	    m_name.c_str(), old_slice / 1024, m_slice_size / 1024, used_prefix_bytes);
	return TRUE;
}

u32 VK_DynBuffer::FrameBase() const
{
	// frames == 1 collapses to 0, which is what a write-once buffer wants.
	// m_slice_size * m_frames never overflows u32 - Allocate() refuses any
	// slice_size that would make it - so m_slice_size * (an index <
	// m_frames) cannot either; no runtime check needed on this hot path.
	return m_slice_size * (FrameLoopVK.frame_index % m_frames);
}

void* VK_DynBuffer::MappedAt(u32 offset) const
{
	if (!m_mapped || offset >= m_slice_size)
		return nullptr;
	return (u8*)m_mapped + FrameBase() + offset;
}

void VK_DynBuffer::Flush(u32 offset, u32 size) const
{
	// Coherent memory: writes are visible to the GPU at submit with no
	// explicit flush - the common case on every desktop GPU this runs on.
	// m_coherent is probed once in Allocate(); when it comes back FALSE this
	// is the explicit flush.
	if (m_coherent || !m_alloc)
		return;
	vmaFlushAllocation(HWVK.vma_allocator, m_alloc, FrameBase() + offset, size);
}

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////

int rsDVB_Size = 4096; //512+1024; //what the fuck. it should be 4096
int rsDIB_Size = 512;

void _VertexStream::Create()
{
	//dxRenderDeviceRender::Instance().Resources->Evict		();
	DEV->Evict();

	//	The D3D capacity. A frame that needs more does not wrap (that would
	//	overwrite its own earliest geometry before the GPU reads it): Lock
	//	grows the slice in place via GrowNow and logs it, so this only sets
	//	how often that happens.
	mSize = rsDVB_Size * 1024;
	vk.Create(mSize, FALSE, "DVB");
	pVB = vk.Buffer();
	s_dyn_vb = &vk;

	R_ASSERT(pVB);

	mPosition = 0;
	mDiscardID = 0;

	Msg("* DVB created: %dK", mSize / 1024);
}

void _VertexStream::Destroy()
{
	//	Only a live stream has anything to report: the destructor's call after
	//	the device teardown finds the handle already gone.
	if (vk.Buffer())
	{
		vk.FoldPeak(mPosition);
		const u32 base = u32(rsDVB_Size) * 1024u;
		VkLog(ELogCategory::Memory, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
		    "VK dyn streams summary: VB peak %u KB of %u KB (D3D base %u KB, 1x %s), grows %u",
		    dyn_kb(vk.FramePeakMax()), dyn_kb(vk.SliceSize()), dyn_kb(base),
		    vk.FramePeakMax() <= base ? "fits" : "does not fit", vk.Grows());
	}
	s_dyn_vb = nullptr;
	vk.Destroy();
	pVB = NULL;
	_clear();
}

void* _VertexStream::Lock(u32 vl_Count, u32 Stride, u32& vOffset)
{
#ifdef DEBUG
	PGO					(Msg("PGO:VB_LOCK:%d",vl_Count));
	VERIFY				(0==dbg_lock);
	dbg_lock			++;
#endif
	//	Stride feeds a divide below (mPosition / Stride); vl_Count == 0 is
	//	a no-op request the D3D backends only catch via the dismissible
	//	assert further down. Checked before anything else so neither can
	//	reach that divide or arm vk_locked on a request that was never
	//	going to lock anything.
	if (0 == Stride || 0 == vl_Count)
		Debug.do_exit(make_string("VK dstream: DVB Lock called with vl_Count=%u, Stride=%u", vl_Count, Stride));

	//	Enforced in every build, not DEBUG-only: GrowNow below may move the
	//	backing buffer, which is only safe because there is never more than
	//	one outstanding pointer into this stream - a second Lock before the
	//	first's Unlock would let growth pull the buffer out from under a
	//	pointer the caller still holds. Debug.do_exit, not R_ASSERT2 or
	//	Debug.fatal - both of those can be dismissed and continue past.
	if (vk_locked)
		Debug.do_exit(make_string("VK dstream: DVB Lock called while already locked"));
	vk_locked = TRUE;

	//	Unmodified xrGame writes more vertices than it reserves (the wire
	//	crosshair reserves 8 and writes 10), which D3D hides in the slack of its
	//	stream. Here the slack is part of the reservation: the space check and
	//	growth below cover vl_Count + kOverrunSlack vertices, so the extra writes
	//	stay inside the slice, and Unlock accepts a Count up to that. Anything
	//	past it is a real overrun and still exits.
	constexpr u32 kOverrunSlack = 4;

	//	vl_Count*Stride below is unguarded for every backend (pre-existing);
	//	widen-check it here, BEFORE that narrow multiply runs, since it also
	//	feeds the immediate-growth arithmetic below.
	const u64 reserve_count = u64(vl_Count) + kOverrunSlack;
	if (reserve_count * u64(Stride) > 0xFFFFFFFFu)
		Debug.do_exit(make_string("VK dstream: DVB lock request overflows (vl_Count=%u, Stride=%u)", vl_Count, Stride));

	// Ensure there is enough space in the VB for this data
	u32 bytes_need = u32(reserve_count * u64(Stride));

	if (!vk_frame_start)
	{
		//	Whatever does not fit past mPosition - either this single
		//	request is bigger than the whole slice, or the append would run
		//	past the end of it - grows the slice right now instead of
		//	wrapping to 0 and corrupting what this frame already wrote.
		//	The actual append lands at the stride-gap position below
		//	(vl_mPosition*Stride, mirroring the shared formula further
		//	down), not at the raw mPosition - a changed Stride since the
		//	last Lock can make that gap nonzero, and sizing off mPosition
		//	alone would let this land past the grown slice's end.
		//	mPosition/Stride+1 stays in u64 throughout - narrowing it to u32
		//	first (as the shared formula further down does) can wrap on its
		//	own +1 when Stride is 1 and mPosition is near U32_MAX.
		u64 vl_mPosition_grow64 = u64(mPosition) / u64(Stride) + 1u;
		u64 required_end64 = vl_mPosition_grow64 * u64(Stride) + u64(bytes_need);
		if (required_end64 > 0xFFFFFFFFu)
			Debug.do_exit(make_string("VK dstream: DVB grow overflows (mPosition=%u, Stride=%u, bytes_need=%u)",
			    mPosition, Stride, bytes_need));
		u32 required_end = u32(required_end64);
		if (required_end > mSize)
		{
			//	The prefix to preserve is mPosition itself - real bytes
			//	already written - not the stride-gap-rounded position.
			if (!vk.GrowNow(mPosition, required_end))
				Debug.do_exit(make_string("VK dstream: DVB mid-frame grow failed for %u bytes", required_end));
			mSize = vk.SliceSize();
		}
	}
	else if (bytes_need > mSize)
	{
		//	Oversized FIRST lock of the frame: nothing to preserve (the
		//	frame has not written anything into this slice yet - the
		//	FLUSH-LOCK branch below starts it at offset 0 regardless of any
		//	stride gap), but the assert below must not fire before growth
		//	gets a chance.
		if (!vk.GrowNow(0, bytes_need))
			Debug.do_exit(make_string("VK dstream: DVB grow-on-oversized-lock failed for %u bytes", bytes_need));
		mSize = vk.SliceSize();
	}

	R_ASSERT2((bytes_need<=mSize) && vl_Count,
	          make_string("bytes_need = %d, mSize = %d, vl_Count = %d", bytes_need, mSize, vl_Count));

	// Vertex-local info
	u32 vl_mPosition = mPosition / Stride + 1;

	// Check if there is need to flush and perform lock
	BYTE* pData = 0;
	//	True frame start - not the D3D-derived wrap arithmetic below, which
	//	growth above has already made moot - decides FLUSH vs APPEND here.
	//	Mid-frame growth always keeps mPosition (retained on mid-frame
	//	growth); only a genuine new frame resets it.
	BOOL flush_lock = vk_frame_start;
	if (flush_lock)
	{
		// FLUSH-LOCK
		mPosition = 0;
		vOffset = 0;
		mDiscardID ++;

		vk_frame_start = FALSE;
		pData = (BYTE*)vk.MappedAt(0);
	}
	else
	{
		// APPEND-LOCK
		mPosition = vl_mPosition * Stride;
		vOffset = vl_mPosition;

		//	Both branches reduce to the same thing on a persistently mapped
		//	buffer: the write lands at mPosition bytes into this frame's slice.
		vk_frame_start = FALSE;
		pData = (BYTE*)vk.MappedAt(mPosition);
	}
	//	VERIFY below is dismissible - a null MappedAt() result must not
	//	fall through it and hand the caller an invalid writable pointer.
	if (!pData)
		Debug.do_exit(make_string("VK dstream: DVB Lock produced a null pointer (mSize=%u, mPosition=%u)", mSize,
		    mPosition));

	//	Recorded only on a successful Lock: Unlock's reservation check
	//	trusts these to reflect exactly what was granted just above, not
	//	what Unlock's caller later claims.
	vk_reserved_count = u32(reserve_count);
	vk_reserved_stride = Stride;
	VERIFY(pData);

	return LPVOID(pData);
}

void _VertexStream::Unlock(u32 Count, u32 Stride)
{
#ifdef DEBUG
	PGO					(Msg("PGO:VB_UNLOCK:%d",Count));
	VERIFY				(1==dbg_lock);
	dbg_lock			--;
#endif
	//	Debug.do_exit, not R_ASSERT2 or Debug.fatal - both of those can be
	//	dismissed and continue past. An unmatched Unlock is checked here,
	//	before mPosition mutates.
	if (!vk_locked)
		Debug.do_exit(make_string("VK dstream: DVB Unlock called without a matching Lock"));

	//	Legal Unlock reports Count <= what Lock reserved, zero included -
	//	never more, and never against a different Stride than the one
	//	Lock's pointer was mapped for: either would let cursor math or
	//	Flush() below reinterpret or run past bytes this Lock never
	//	granted.
	if (Count > vk_reserved_count || Stride != vk_reserved_stride)
		Debug.do_exit(make_string("VK dstream: DVB Unlock exceeds reservation (Count=%u, Stride=%u, reserved_count=%u, reserved_stride=%u)",
		    Count, Stride, vk_reserved_count, vk_reserved_stride));

	//	Checked once, widened, and reused below for both the mutation and
	//	the Flush() range - not re-derived from Count*Stride as a raw u32 a
	//	second and third time.
	u64 delta64 = u64(Count) * u64(Stride);
	if (u64(mPosition) + delta64 > 0xFFFFFFFFu)
		Debug.do_exit(make_string("VK dstream: DVB Unlock overflows (mPosition=%u, Count=%u, Stride=%u)",
		    mPosition, Count, Stride));
	u32 delta = u32(delta64);

	mPosition += delta;

	VERIFY(pVB);

	//	Nothing to unmap: the allocation stays mapped for its whole life.
	vk.Flush(mPosition - delta, delta);
	vk_locked = FALSE;
}

void _VertexStream::reset_begin()
{
	old_pVB = pVB;
	Destroy();
}

void _VertexStream::reset_end()
{
	Create();
	//old_pVB				= NULL;
}

_VertexStream::_VertexStream()
{
	_clear();
};

void _VertexStream::_clear()
{
	pVB = NULL;
	mSize = 0;
	mPosition = 0;
	mDiscardID = 0;
#ifdef DEBUG
	dbg_lock	= 0;
#endif
	vk_frame_start = TRUE;
	vk_locked = FALSE;
	vk_reserved_count = 0;
	vk_reserved_stride = 0;
}

//////////////////////////////////////////////////////////////////////////
void _IndexStream::Create()
{
	//dxRenderDeviceRender::Instance().Resources->Evict		();
	DEV->Evict();

	//	The D3D capacity; Lock grows the slice on demand, see the vertex stream.
	mSize = rsDIB_Size * 1024;
	vk.Create(mSize, TRUE, "DIB");
	pIB = vk.Buffer();
	s_dyn_ib = &vk;
	R_ASSERT(pIB);

	mPosition = 0;
	mDiscardID = 0;

	Msg("* DIB created: %dK", mSize / 1024);
}

void _IndexStream::Destroy()
{
	//	See _VertexStream::Destroy. mPosition is an index count here.
	if (vk.Buffer())
	{
		vk.FoldPeak(mPosition);
		const u32 base = u32(rsDIB_Size) * 1024u;
		VkLog(ELogCategory::Memory, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
		    "VK dyn streams summary: IB peak %u KB of %u KB (D3D base %u KB, 1x %s), grows %u",
		    dyn_kb(vk.FramePeakMax()), dyn_kb(vk.SliceSize()), dyn_kb(base),
		    vk.FramePeakMax() <= base ? "fits" : "does not fit", vk.Grows());
	}
	s_dyn_ib = nullptr;
	vk.Destroy();
	pIB = NULL;
	_clear();
}

u16* _IndexStream::Lock(u32 Count, u32& vOffset)
{
	PGO(Msg("PGO:IB_LOCK:%d",Count));
	//	Count == 0 is a no-op request the D3D backends only catch via the
	//	dismissible R_ASSERT further down - checked first so it cannot fall
	//	through that and return a pointer for a request that locks nothing.
	if (0 == Count)
		Debug.do_exit(make_string("VK dstream: DIB Lock called with Count=0"));

	//	Enforced in every build, not DEBUG-only: GrowNow below may move the
	//	backing buffer, which is only safe because there is never more than
	//	one outstanding pointer into this stream. Debug.do_exit, not
	//	R_ASSERT2 or Debug.fatal - both of those can be dismissed and
	//	continue past.
	if (vk_locked)
		Debug.do_exit(make_string("VK dstream: DIB Lock called while already locked"));
	vk_locked = TRUE;

	//	Count*2 below is unguarded for every backend (pre-existing); widen-
	//	check it here, BEFORE that narrow multiply runs, since it also feeds
	//	the immediate-growth arithmetic below.
	if (u64(Count) * 2u > 0xFFFFFFFFu)
		Debug.do_exit(make_string("VK dstream: DIB lock request overflows (Count=%u)", Count));
	vOffset = 0;
	BYTE* pLockedData = 0;

	u32 bytes_need = Count * 2; // safe: just checked widened above

	if (!vk_frame_start)
	{
		//	Whatever does not fit past mPosition - either this single
		//	request is bigger than the whole slice, or the append would run
		//	past the end of it - grows the slice right now instead of
		//	wrapping to 0 and corrupting what this frame already wrote.
		//	Index units: mPosition is an index count, mSize/required_end are
		//	bytes - the *2 is that conversion, same as the D3D branches
		//	below. Both the prefix and the total are widened and checked
		//	explicitly before either narrows back to u32, rather than
		//	inferring the prefix's safety from the total's check.
		u64 used_prefix64 = u64(mPosition) * 2u;
		if (used_prefix64 > 0xFFFFFFFFu)
			Debug.do_exit(make_string("VK dstream: DIB grow prefix overflows (mPosition=%u)", mPosition));
		u32 used_prefix = u32(used_prefix64);

		u64 required_end64 = used_prefix64 + u64(bytes_need);
		if (required_end64 > 0xFFFFFFFFu)
			Debug.do_exit(make_string("VK dstream: DIB grow overflows (mPosition=%u, Count=%u)", mPosition, Count));
		u32 required_end = u32(required_end64);
		if (required_end > mSize)
		{
			//	The prefix to preserve is used_prefix bytes - real indices
			//	already written.
			if (!vk.GrowNow(used_prefix, required_end))
				Debug.do_exit(make_string("VK dstream: DIB mid-frame grow failed for %u bytes", required_end));
			mSize = vk.SliceSize();
		}
	}
	else if (bytes_need > mSize)
	{
		//	Oversized FIRST lock of the frame: nothing to preserve (the
		//	FLUSH-LOCK branch below starts it at offset 0), but the assert
		//	below must not fire before growth gets a chance.
		if (!vk.GrowNow(0, bytes_need))
			Debug.do_exit(make_string("VK dstream: DIB grow-on-oversized-lock failed for %u bytes", bytes_need));
		mSize = vk.SliceSize();
	}

	// Ensure there is enough space in the VB for this data
	R_ASSERT((2*Count<=mSize) && Count);

	// If either user forced us to flush,
	// or there is not enough space for the index data,
	// then flush the buffer contents
	//	True frame start - not the D3D-derived wrap arithmetic below, which
	//	growth above has already made moot - decides FLUSH vs APPEND here.
	//	Mid-frame growth always keeps mPosition; only a genuine new frame
	//	resets it.
	BOOL flush_lock = vk_frame_start;
	if (flush_lock)
	{
		mPosition = 0; // clear position
		mDiscardID ++;
	}
	//	mPosition counts indices, not bytes - hence the *2, same as the D3D
	//	paths below.
	vk_frame_start = FALSE;
	pLockedData = (BYTE*)vk.MappedAt(mPosition * 2);
	//	VERIFY below is dismissible - a null MappedAt() result must not
	//	fall through it and hand the caller an invalid writable pointer.
	if (!pLockedData)
		Debug.do_exit(make_string("VK dstream: DIB Lock produced a null pointer (mSize=%u, mPosition=%u)", mSize,
		    mPosition));

	//	Recorded only on a successful Lock: Unlock's reservation check
	//	trusts this to reflect exactly what was granted just above.
	vk_reserved_count = Count;
	VERIFY(pLockedData);

	vOffset = mPosition;

	return LPWORD(pLockedData);
}

void _IndexStream::Unlock(u32 RealCount)
{
	PGO(Msg("PGO:IB_UNLOCK:%d",RealCount));
	//	Debug.do_exit, not R_ASSERT2 or Debug.fatal - both of those can be
	//	dismissed and continue past. An unmatched Unlock is checked here,
	//	before mPosition mutates.
	if (!vk_locked)
		Debug.do_exit(make_string("VK dstream: DIB Unlock called without a matching Lock"));

	//	Legal Unlock reports RealCount <= what Lock reserved, zero
	//	included - never more: that would let the mPosition mutation or
	//	Flush() below run past bytes this Lock never granted.
	if (RealCount > vk_reserved_count)
		Debug.do_exit(make_string("VK dstream: DIB Unlock exceeds reservation (RealCount=%u, reserved_count=%u)", RealCount, vk_reserved_count));

	//	Checked in bytes (the unit Flush() below actually uses), not index
	//	count: the *2 conversion can overflow u32 even when the index-count
	//	sum alone would not. Widened once and reused for both the mPosition
	//	mutation and the Flush() range, rather than re-derived as raw u32
	//	multiplies afterward.
	u64 old_position_bytes64 = u64(mPosition) * 2u;
	u64 delta_bytes64 = u64(RealCount) * 2u;
	if (old_position_bytes64 + delta_bytes64 > 0xFFFFFFFFu)
		Debug.do_exit(make_string("VK dstream: DIB Unlock overflows (mPosition=%u, RealCount=%u)", mPosition,
		    RealCount));
	u32 old_position_bytes = u32(old_position_bytes64);
	u32 delta_bytes = u32(delta_bytes64);
	mPosition += RealCount;
	VERIFY(pIB);
	vk.Flush(old_position_bytes, delta_bytes);
	vk_locked = FALSE;
}

void _IndexStream::reset_begin()
{
	old_pIB = pIB;
	Destroy();
}

void _IndexStream::reset_end()
{
	Create();
	//old_pIB				= NULL;
}
