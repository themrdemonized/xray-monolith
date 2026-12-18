// r5_screenshot.cpp - screenshots: the pre-grade frame mirror, the async latch,
// the queued requests and the JPEG/PNG/DDS/TGA writers behind CRender::Screenshot
// and TakeScreenshot. The mirror lifecycle entry points End()/reset/teardown
// call are declared in r5_stubs_internal.h.

#include "stdafx.h"
#include "r5_stubs.h"
#include "r5_stubs_internal.h"
#include "../../xrEngine/XR_IOConsole.h"
#include "../xrRenderVK/vkShaderCompiler.h"
#include "r5_create_shader.h"
#include "r5_corpus_shader.h"
#include "r5_rendertarget.h"
#include "r5_hdr10_screenshot.h" // r5_hdr10_encode_png16 / r5_hdr10_to_sdr_bgra - HDR10 screenshots
#include "r5_clamp.h" // r5_clamp_finite - NaN-safe quality/scale clamps
#include "r5_bus_buffers.h"
#include "r5_bus_readback.h"
#include "r5_bus_textures.h"
#include "r5_bus_targets.h"
#include "r5_bus_mask.h"
#include "r5_bus_passes.h"
#include "../xrRenderVK/vkShaderCache.h"
#include "../xrRenderVK/vkLog.h"
#include "../xrRenderVK/vkConstantTable.h"
#include "../xrRenderVK/vkVertexLayout.h"
#include "../xrRenderVK/vkConstantRing.h"
#include "../xrRenderVK/vkIndirectRing.h"
#include "../xrRenderVK/vkSamplerCache.h"
#include "../xrRenderVK/vkState.h"
#include "../xrRenderVK/vkPipeline.h"
#include "../xrRenderVK/vkTexture.h"
#include "../xrRenderVK/vkSH_Texture.h" // r5_texture_tasks_resume/_stop_and_wait
#include "../xrRenderVK/vkResidency.h" // r5_vk_residency_resume/_stop_and_wait/_tick
#include "../xrRenderVK/vkRenderTarget.h"
#include "../xrRenderVK/vkDraw.h"
#include "../xrRender/FVF.h"
// DEV: the one CResourceManager accessor the shared layer reaches through, so
// the standard-binder attach below consults the SAME per-renderer setup list
// CBlender_Compile::SetMapping walks.
#include "../xrRender/dxRenderDeviceRender.h"
#include "r5_debug_render.h"
#include "r5_output_grade.h"
#include "../xrRender/xrRender_console.h"
//	CDetailManager is a complete type here because the frame heartbeat reports
//	its live batch size and visible slot count.
#include "../xrRender/DetailManager.h"

#include "../../xrEngine/xr_ioc_cmd.h"

//////////////////////////////////////////////////////////////////////////
//	Screenshots.
//
//	R4's mechanism: every mode takes ONE surface - HW.pBaseRT's resource, the swapchain's buffer 0 - synchronously, at
//	whatever moment the caller invokes Screenshot()/TakeScreenshot()/ScreenshotAsyncEnd(): input dispatch (F12),
//	CMainMenu::OnFrame (gamesave thumbnail), a console command, or the MP screenshot manager. D3D allows that because a
//	backbuffer surface can be locked/copied from anywhere. A Vulkan swapchain image cannot: it may only be transferred from
//	inside a command buffer, and none of those call sites is inside one.
//
//	R5 keeps a device-local mirror of the latest submitted pre-grade frame (s_mirror_pregrade below), refreshed by
//	r5_screenshot_mirror_update_pregrade() in CRenderDeviceRenderR5::End() - but only on frames something wants it
//	(r5_screenshot_mirror_wanted(): an armed async latch, a queued screenshot, or the main menu's save-game thumbnail settle
//	window), so steady-state gameplay records no copy at all. Every public entry point (ScreenshotImpl, TakeScreenshot,
//	ScreenshotAsyncEnd) reads that mirror SYNCHRONOUSLY, at call time, through a standalone one-shot command buffer
//	(HWVK.upload_pool + the upload timeline semaphore, the same API the load-time uploads use): no parking, no frame-count
//	bookkeeping, no dependence on which point in the frame the caller runs at.
//
//	Reading the mirror rather than parking a capture to the current frame's End() keeps a screenshot on the frame the player is
//	looking at. CMainMenu::OnFrame requests a gamesave thumbnail, re-adds g_pGameLevel to seqRender for exactly one settle
//	frame, then on the NEXT OnFrame both calls Screenshot() AND removes the level again - all before this frame's own render
//	runs. A capture parked to that frame's End() would catch the level-less menu; R4 has no such hazard because its synchronous
//	pBaseRT read happens before the removal has had a frame to take effect. The mirror always holds the LAST PRESENTED frame -
//	the one still on screen the instant Screenshot() runs. While a screenshot wants the mirror, the GPU cost is one
//	device-local vkCmdCopyImage per frame, with no host readback and no map; host-visible staging is allocated only when a
//	screenshot is actually requested.
//
//	A synchronous entry point called while the mirror is NOT current (no frame was being mirrored - the F12 case, where nothing
//	can know a frame ahead) queues the request instead: the next End() records the copy, and once that frame is submitted the
//	queued request runs against it (r5_screenshot_service_pending). The captured frame is the one being presented when the key
//	was handled or the next one, never an older one. The save-game thumbnail does not take that path: its settle window is
//	visible to the renderer through the main menu's flag, so the mirror is already current when CMainMenu::OnFrame calls
//	Screenshot().
//
//	THE WRITERS. D3DX11SaveTextureToMemory has no Vulkan counterpart, and the engine has no renderer-independent image writer.
//	JPEG goes through CxImage (xrEngine already links it for xrGame's MP screenshots); PNG has no encoder in this tree (CxImage
//	ships with CXIMAGE_SUPPORT_PNG 0 in ximacfg.h, no libpng/zlib vendored). A PNG request must produce a real PNG rather than a
//	differently-named file, so r5_write_png below is a dependency-free encoder: 24-bit RGB, DEFLATE "stored" (uncompressed)
//	blocks per RFC 1951 in a minimal zlib stream per RFC 1950, framed as PNG chunks per RFC 2083 with hand-rolled
//	CRC-32/Adler-32. Any PNG decoder opens the result; it is larger than a real DEFLATE encoder's output, a fair trade on a
//	rare, latency-insensitive path against vendoring a compression dependency. TGA (xrRender's own TGAdesc) remains the fallback
//	for the non-jpg/non-png token value.
//////////////////////////////////////////////////////////////////////////

#include "../xrRender/tga.h"
#include "../../xrEngine/xrImage_Resampler.h"
#include "ximage.h"
//	ximadef.h defines min/max as macros, which then swallow every std::min and
//	std::max in the rest of this translation unit. The header is only needed for
//	the encoder call below, so retract them immediately.
#undef min
#undef max

extern u32 ps_r_screenshot_token;

//	R4's GAMESAVE_SIZE (r__screenshot.cpp). The load list scales it itself, so
//	the number only has to match what R4 wrote.
static constexpr u32 R5_GAMESAVE_SIZE = 128;
//	R4's SM_FOR_SEND_WIDTH/HEIGHT (r__screenshot.cpp) - the MP screenshot
//	manager's own RESULT_WIDTH expectation, matched here so a build old
//	enough to still exercise this dead-in-Anomaly path decodes what it gets.
static constexpr u32 R5_MPSEND_WIDTH = 640;
static constexpr u32 R5_MPSEND_HEIGHT = 480;

namespace
{
//	The latest successfully submitted pre-grade frame. See the header
//	comment above for why every screenshot path reads a mirror at all.
//
//	Which instance each reader takes is fixed: the three call sites of
//	r5_screenshot_read_mirror use s_mirror_pregrade, or the async latch
//	frozen out of it. s_mirror_pregrade is refreshed by
//	r5_screenshot_mirror_update_pregrade(), which runs before
//	r5_output_grade_apply() in the same End(), so every reader receives
//	content captured ahead of the grade pass. Nothing captures the
//	swapchain after the grade.
struct R5_ScreenshotMirror
{
	VkImage image = VK_NULL_HANDLE;
	VmaAllocation alloc = VK_NULL_HANDLE;
	VkExtent2D extent{};
	VkFormat format = VK_FORMAT_UNDEFINED;
	bool valid = false; // false until a mirror-writing submit succeeds
	u64 sync_value = 0;         // FrameLoopVK.timeline value the mirror-writing submit signals
	u64 sync_epoch = 0;
	// Committed engine frame id, published only after successful submission.
	// The statistics collector's frame ordinal is a separate counter.
	u32 source_frame = 0;
	bool copy_recorded = false;
	//	Only commit promotes this frame number into the public mirror state.
	u32 pending_source_frame = 0;
};
R5_ScreenshotMirror s_mirror_pregrade;  // pre-grade: the instance every screenshot reader below takes
//	Async latch, matching R4's t_ss_async semantics: DoAsyncScreenshot()
//	copies pBaseRT into a dedicated texture on the VERY NEXT frame after
//	ScreenshotAsyncBegin(), frozen there regardless of how many frames later
//	ScreenshotAsyncEnd() actually reads it back. Reading s_mirror_pregrade
//	directly at End()-call time would instead let the captured content drift
//	arbitrarily far from Begin() whenever the MP caller does not invoke End()
//	promptly. r5_screenshot_mirror_latch_async() (below, called from End()
//	right after the pre-grade update) is what freezes this on the first
//	eligible frame.
R5_ScreenshotMirror s_mirror_async_latch;

//	Set/cleared only for the VERIFY re-entrancy contract R4's own
//	ScreenshotAsyncBegin/End pair enforces; ScreenshotAsyncEnd itself always
//	reads s_mirror_async_latch, not a resource this flag gates. See
//	CRender::ScreenshotAsyncBegin below for why R5 needs no frame-count
//	scheduling of its own beyond the one-shot latch pending flag.
bool s_async_pending = false;
//	Armed by ScreenshotAsyncBegin(), consumed by the first
//	r5_screenshot_mirror_latch_async() that runs afterward (End(), every
//	frame) - see s_mirror_async_latch's own comment above.
bool s_async_latch_pending = false;

//	TRUE when s_mirror_pregrade holds the most recently SUBMITTED frame: set
//	by r5_screenshot_mirror_commit() when that frame's End() recorded the
//	pre-grade copy, cleared when a frame was submitted without one. A frame
//	that never reached the GPU (minimized) leaves it untouched, because the
//	last presented frame is still the one on screen.
bool s_mirror_current = false;

//	A synchronous screenshot request that arrived while the mirror was not
//	current; replayed by r5_screenshot_service_pending() once an End() has
//	submitted a frame carrying the copy. Strings are copied: the caller's
//	buffers are gone by then.
struct R5_PendingShot
{
	bool take = false;              // TakeScreenshot(path, dimensions, encoding) rather than Screenshot(mode, name)
	bool has_name = false;
	IRender_interface::ScreenshotMode mode = IRender_interface::SM_NORMAL;
	string_path name{};
	Fvector2 dimensions{};
	IRender_interface::DxEncoding encoding = IRender_interface::eDXE_A8R8G8B8;
	u32 frames_waited = 0;
};
xr_vector<R5_PendingShot> s_pending_shots;

//	A mirror image replaced mid-frame (resize) may still be read by an
//	already-submitted copy, so it waits on the frame timeline instead of being
//	destroyed under it - same retire idiom as VK_RenderTargets::Destroy().
struct R5_RetiredMirror
{
	VkImage image = VK_NULL_HANDLE;
	VmaAllocation alloc = VK_NULL_HANDLE;
	u64 timeline_value = 0;
	u64 epoch = 0;
};
xr_vector<R5_RetiredMirror> s_retired_mirrors;

#pragma pack(push, 1)
//	Only the fields a writer sets; the loader's copy of this lives in
//	vkTexture.cpp and is file-local there.
struct R5_DDS_Header
{
	u32 magic, size, flags, height, width, pitch, depth, mips;
	u32 reserved1[11];
	u32 pf_size, pf_flags, pf_fourCC, pf_bits, pf_r, pf_g, pf_b, pf_a;
	u32 caps, caps2, caps3, caps4, reserved2;
};
#pragma pack(pop)

//	Shared by the gamesave thumbnail, the MP DDS and TakeScreenshot: an
//	uncompressed 32-bit A8R8G8B8 DDS header, R4's own GAMESAVE_SIZE layout
//	generalised to an arbitrary width/height.
void r5_dds_header_a8r8g8b8(R5_DDS_Header& hdr, u32 w, u32 h)
{
	hdr = {};
	hdr.magic = 0x20534444;             // 'DDS '
	hdr.size = 124;
	hdr.flags = 0x1 | 0x2 | 0x4 | 0x8 | 0x1000;  // CAPS|HEIGHT|WIDTH|PITCH|PIXELFORMAT
	hdr.height = h;
	hdr.width = w;
	hdr.pitch = w * 4;
	hdr.pf_size = 32;
	hdr.pf_flags = 0x40 | 0x1;          // DDPF_RGB | DDPF_ALPHAPIXELS
	hdr.pf_bits = 32;
	hdr.pf_r = 0x00FF0000;              // A8R8G8B8: BGRA in memory
	hdr.pf_g = 0x0000FF00;
	hdr.pf_b = 0x000000FF;
	hdr.pf_a = 0xFF000000;
	hdr.caps = 0x1000;                  // DDSCAPS_TEXTURE
}

//	Legacy-fourCC block-compressed DDS header (BC1/BC5) - vkTexture.cpp's
//	own DDS loader (r5_dxgi_to_vk/the ddspf.fourCC switch) already maps
//	'DXT1' -> VK_FORMAT_BC1_RGBA_UNORM_BLOCK and 'ATI2' -> BC5_UNORM_BLOCK,
//	so a file this writes round-trips through this engine's own reader.
void r5_dds_header_compressed(R5_DDS_Header& hdr, u32 w, u32 h, u32 fourCC, u32 block_bytes)
{
	hdr = {};
	hdr.magic = 0x20534444;             // 'DDS '
	hdr.size = 124;
	hdr.flags = 0x1 | 0x2 | 0x4 | 0x1000 | 0x80000;  // CAPS|HEIGHT|WIDTH|PIXELFORMAT|LINEARSIZE
	hdr.height = h;
	hdr.width = w;
	const u32 blocks_w = (w + 3) / 4, blocks_h = (h + 3) / 4;
	hdr.pitch = blocks_w * blocks_h * block_bytes;  // "pitch" field doubles as linear size here
	hdr.pf_size = 32;
	hdr.pf_flags = 0x4;                 // DDPF_FOURCC
	hdr.pf_fourCC = fourCC;
	hdr.caps = 0x1000;                  // DDSCAPS_TEXTURE
}

constexpr u32 r5_fourcc(char a, char b, char c, char d)
{
	return u32(u8(a)) | (u32(u8(b)) << 8) | (u32(u8(c)) << 16) | (u32(u8(d)) << 24);
}

IC u16 r5_bc1_pack565(u8 r, u8 g, u8 b)
{
	return u16(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

IC void r5_bc1_unpack565(u16 c, u8& r, u8& g, u8& b)
{
	r = u8(((c >> 11) & 0x1F) * 255 / 31);
	g = u8(((c >> 5) & 0x3F) * 255 / 63);
	b = u8((c & 0x1F) * 255 / 31);
}

//	Minimal "range fit" BC1 (DXT1) block encoder: per-channel min/max as the
//	two endpoints, nearest-of-4 index per texel. Not the highest-quality BC1
//	possible (no cluster fit / PCA axis search), but a real, spec-legal block
//	compressor, which is the floor the MP wire path demands: R4 hard-codes
//	BC1 there with no fallback. Every BC1 codebase since S3TC ships some
//	variant of this as its fast path, and screenshot encoding is a rare,
//	latency-insensitive call, so quality-per-cycle is not a concern here.
//	`bgra`/`stride`: pointer to the block's top-left texel and the source
//	row pitch in bytes (4-byte BGRA texels).
void r5_bc1_encode_block(const u8* bgra, u32 stride, u8 out[8])
{
	u8 minR = 255, minG = 255, minB = 255, maxR = 0, maxG = 0, maxB = 0;
	for (u32 y = 0; y < 4; ++y)
	{
		const u8* row = bgra + size_t(y) * stride;
		for (u32 x = 0; x < 4; ++x)
		{
			const u8 b = row[x * 4 + 0], g = row[x * 4 + 1], r = row[x * 4 + 2];
			minR = std::min(minR, r); maxR = std::max(maxR, r);
			minG = std::min(minG, g); maxG = std::max(maxG, g);
			minB = std::min(minB, b); maxB = std::max(maxB, b);
		}
	}

	u16 c0 = r5_bc1_pack565(maxR, maxG, maxB);
	u16 c1 = r5_bc1_pack565(minR, minG, minB);
	//	Opaque 4-colour mode needs c0 > c1 strictly (the decoder reads
	//	c0<=c1 as the 3-colour+transparent-black mode instead); a flat
	//	block packs c0==c1 - nudge c1 down by one 565 step so it stays
	//	opaque. c0>=c1 always holds otherwise: max/min are independent
	//	per-channel, so every 565 field of c0 is >= the matching field of
	//	c1, and that field-wise ordering carries through the packed value.
	if (c0 <= c1)
	{
		if (c1 > 0) --c1; else ++c0;
	}

	u8 pr[4], pg[4], pb[4];
	r5_bc1_unpack565(c0, pr[0], pg[0], pb[0]);
	r5_bc1_unpack565(c1, pr[1], pg[1], pb[1]);
	pr[2] = u8((2 * u32(pr[0]) + u32(pr[1])) / 3);
	pg[2] = u8((2 * u32(pg[0]) + u32(pg[1])) / 3);
	pb[2] = u8((2 * u32(pb[0]) + u32(pb[1])) / 3);
	pr[3] = u8((u32(pr[0]) + 2 * u32(pr[1])) / 3);
	pg[3] = u8((u32(pg[0]) + 2 * u32(pg[1])) / 3);
	pb[3] = u8((u32(pb[0]) + 2 * u32(pb[1])) / 3);

	u32 indices = 0;
	for (u32 y = 0; y < 4; ++y)
	{
		const u8* row = bgra + size_t(y) * stride;
		for (u32 x = 0; x < 4; ++x)
		{
			const int b = row[x * 4 + 0], g = row[x * 4 + 1], r = row[x * 4 + 2];
			u32 best = 0, bestDist = 0xFFFFFFFFu;
			for (u32 i = 0; i < 4; ++i)
			{
				const int dr = r - pr[i], dg = g - pg[i], db = b - pb[i];
				const u32 dist = u32(dr * dr + dg * dg + db * db);
				if (dist < bestDist) { bestDist = dist; best = i; }
			}
			indices |= best << (2 * (y * 4 + x));
		}
	}

	out[0] = u8(c0 & 0xFF); out[1] = u8(c0 >> 8);
	out[2] = u8(c1 & 0xFF); out[3] = u8(c1 >> 8);
	out[4] = u8(indices & 0xFF); out[5] = u8((indices >> 8) & 0xFF);
	out[6] = u8((indices >> 16) & 0xFF); out[7] = u8((indices >> 24) & 0xFF);
}

//	BC4 (single 8-bit channel, 8-value gradient mode) block encoder -
//	BC5's own building block. `comp_offset`: which byte of each 4-byte BGRA
//	texel to read (0=B, 1=G, 2=R).
void r5_bc4_encode_block(const u8* bgra, u32 stride, u32 comp_offset, u8 out[8])
{
	u8 lo = 255, hi = 0;
	for (u32 y = 0; y < 4; ++y)
	{
		const u8* row = bgra + size_t(y) * stride;
		for (u32 x = 0; x < 4; ++x)
		{
			const u8 v = row[x * 4 + comp_offset];
			lo = std::min(lo, v);
			hi = std::max(hi, v);
		}
	}
	//	8-value mode only (hi>lo); a perfectly flat block (hi==lo) nudges hi
	//	up by one so the mode stays 8-value instead of flipping to BC4's
	//	other (6-value + 0/255) interpolation mode.
	if (hi == lo)
	{
		if (hi < 255) ++hi; else --lo;
	}

	u8 pal[8];
	pal[0] = hi;
	pal[1] = lo;
	for (u32 i = 0; i < 6; ++i)
		pal[2 + i] = u8(((6 - i) * u32(hi) + (1 + i) * u32(lo)) / 7);

	u64 indices = 0;
	for (u32 y = 0; y < 4; ++y)
	{
		const u8* row = bgra + size_t(y) * stride;
		for (u32 x = 0; x < 4; ++x)
		{
			const u8 v = row[x * 4 + comp_offset];
			u32 best = 0, bestDist = 0xFFFFFFFFu;
			for (u32 i = 0; i < 8; ++i)
			{
				const int d = int(v) - int(pal[i]);
				const u32 dist = u32(d * d);
				if (dist < bestDist) { bestDist = dist; best = i; }
			}
			indices |= u64(best) << (3 * (y * 4 + x));
		}
	}

	out[0] = hi;
	out[1] = lo;
	for (u32 i = 0; i < 6; ++i)
		out[2 + i] = u8((indices >> (8 * i)) & 0xFF);
}

//	BC5 (ATI2): two independent BC4 blocks, R channel then G channel - R4's
//	own DXGI_FORMAT_BC5_UNORM destination for `eDXE_DXT5`. The enum's "DXT5"
//	name is a red herring: the DXGI format is BC5, a 2-channel format, so B
//	and A are genuinely dropped - that is R4's real conversion output for
//	this token, not a shortcut taken here.
void r5_bc5_encode_block(const u8* bgra, u32 stride, u8 out[16])
{
	r5_bc4_encode_block(bgra, stride, 2, out);      // R
	r5_bc4_encode_block(bgra, stride, 1, out + 8);  // G
}

//	Encodes a whole BGRA8 image to BC1 or BC5, block-aligned as every BC
//	format requires - a source row/column past the image edge repeats the
//	last valid row/column (the same "clamp" edge behaviour any hardware BC
//	encoder uses for a non-multiple-of-4 source).
void r5_bc_encode_image(xr_vector<u8>& out, const u32* bgra, u32 w, u32 h, bool bc5)
{
	const u32 blocks_w = (w + 3) / 4, blocks_h = (h + 3) / 4;
	const u32 block_bytes = bc5 ? 16u : 8u;
	out.resize(size_t(blocks_w) * blocks_h * block_bytes);

	u32 tile[16]; // one clamped 4x4 BGRA tile, tightly packed (stride 16 bytes)
	u8* out_ptr = out.data();
	for (u32 by = 0; by < blocks_h; ++by)
	{
		for (u32 bx = 0; bx < blocks_w; ++bx)
		{
			for (u32 y = 0; y < 4; ++y)
			{
				const u32 sy = std::min(by * 4 + y, h - 1);
				for (u32 x = 0; x < 4; ++x)
				{
					const u32 sx = std::min(bx * 4 + x, w - 1);
					tile[y * 4 + x] = bgra[size_t(sy) * w + sx];
				}
			}
			if (bc5)
				r5_bc5_encode_block((const u8*)tile, 16, out_ptr);
			else
				r5_bc1_encode_block((const u8*)tile, 16, out_ptr);
			out_ptr += block_bytes;
		}
	}
}

//	`retire`: the image may still be referenced by submitted GPU work (a
//	resize while the previous frame's copy is in flight), so it is parked on
//	the frame timeline instead of destroyed. Teardown passes FALSE - the
//	caller owns the device-idle guarantee there, as before.
void r5_screenshot_mirror_free_one(R5_ScreenshotMirror& m, bool retire = false)
{
	if (m.image)
	{
		if (retire)
		{
			//	timeline_next + 1: the value the CURRENTLY-open frame's own submit
			//	signals (timeline_next alone still names the previous frame).
			R5_RetiredMirror r;
			r.image = m.image;
			r.alloc = m.alloc;
			r.timeline_value = FrameLoopVK.timeline_next + 1;
			r.epoch = FrameLoopVK.timeline_epoch;
			s_retired_mirrors.push_back(r);
		}
		else
			vmaDestroyImage(HWVK.vma_allocator, m.image, m.alloc);
	}
	m.image = VK_NULL_HANDLE;
	m.alloc = VK_NULL_HANDLE;
	m.extent = {};
	m.format = VK_FORMAT_UNDEFINED;
	m.valid = false;
	m.source_frame = 0;
	m.sync_value = 0;
	m.sync_epoch = 0;
	m.copy_recorded = false;
	m.pending_source_frame = 0;
}

} // namespace

//	Frees retired mirror images whose retiring frame the timeline has passed.
//	`force`: the caller has already idled the device (teardown, reset drain).
//	An entry from an older timeline epoch is safe too: the timeline is only
//	replaced inside the reset bracket, after its vkDeviceWaitIdle.
void r5_screenshot_mirror_collect_retired(bool force)
{
	if (s_retired_mirrors.empty())
		return;
	u64 completed = 0;
	if (!force && FrameLoopVK.timeline)
		vkGetSemaphoreCounterValue(HWVK.device, FrameLoopVK.timeline, &completed);
	for (size_t i = 0; i < s_retired_mirrors.size();)
	{
		const R5_RetiredMirror& r = s_retired_mirrors[i];
		if (force || r.epoch != FrameLoopVK.timeline_epoch || r.timeline_value <= completed)
		{
			vmaDestroyImage(HWVK.vma_allocator, r.image, r.alloc);
			s_retired_mirrors[i] = s_retired_mirrors.back();
			s_retired_mirrors.pop_back();
		}
		else
			++i;
	}
}

//	Destroys both mirror images now. Callers have idled the device: the clean
//	swapchain-reset bracket, or teardown. The pending screenshot requests stay
//	queued; the next frame re-mirrors and serves them.
void r5_screenshot_mirror_release()
{
	r5_screenshot_mirror_free_one(s_mirror_pregrade);
	r5_screenshot_mirror_free_one(s_mirror_async_latch);
	r5_screenshot_mirror_collect_retired(true);
	s_mirror_current = false;
	//	An async screenshot that already latched its frame just lost that image,
	//	so latch again on the next frame or ScreenshotAsyncEnd finds nothing.
	if (s_async_pending)
		s_async_latch_pending = true;
}

//	Device teardown: releases the mirrors and drops the screenshot requests
//	that can no longer be served.
void r5_screenshot_mirror_free()
{
	r5_screenshot_mirror_release();
	s_pending_shots.clear();
}

namespace
{

//	Lazily (re)creates one mirror at the current swapchain extent/format.
//	Recreate-on-mismatch naturally absorbs a vid_restart/resize: the next
//	End() sees the extent changed and rebuilds.
bool r5_screenshot_mirror_ensure_one(R5_ScreenshotMirror& m, VkExtent2D ext, VkFormat fmt)
{
	if (!ext.width || !ext.height)
		return false;
	if (m.image && m.extent.width == ext.width && m.extent.height == ext.height && m.format == fmt)
		return true;

	r5_screenshot_mirror_free_one(m, true);

	VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = fmt;
	ici.extent = {ext.width, ext.height, 1};
	ici.mipLevels = 1;
	ici.arrayLayers = 1;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

	VmaAllocationCreateInfo aci{};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	//	Screen-sized and long-lived, the same call vkRenderTarget.cpp makes
	//	for every render target.
	aci.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
	//	Same VK_EXT_memory_priority tier as the main render targets; the
	//	default 0.0 would make this the first allocation the driver demotes.
	aci.priority = 1.0f;

	if (VK_SUCCESS != vmaCreateImage(HWVK.vma_allocator, &ici, &aci, &m.image, &m.alloc, nullptr))
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK screenshot: %ux%u mirror image refused", ext.width, ext.height);
		return false;
	}
	m.extent = ext;
	m.format = fmt;
	return true;
}

//	Copies `src` (the swapchain image, at whatever point in the command
//	stream the caller records this) into mirror `m`. Same scope/barrier shape
//	as CRender::RenderToTarget: close the scope (RenderScopeVK.End() is
//	idempotent - both EndFrame() and r5_output_grade_apply() close it again
//	regardless), move the swapchain image to TRANSFER_SRC, copy, then put it
//	back in COLOR_ATTACHMENT_OPTIMAL - the layout every subsequent stage in
//	End() (grade, then the present barrier) expects to find.
void r5_screenshot_mirror_update_one(R5_ScreenshotMirror& m, VkImage src)
{
	if (!r5_screenshot_mirror_ensure_one(m, HWVK.swapchain_extent, HWVK.swapchain_format))
		return;

	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	if (VK_NULL_HANDLE == cmd || VK_NULL_HANDLE == src)
		return;

	//	The frame's clear is deferred until the first scope open on the frame
	//	view: if nothing has drawn yet, open it now (taking the clear) so the
	//	image holds defined contents before it is copied. No-op otherwise.
	FrameLoopVK.OpenPendingFrameScope();
	RenderScopeVK.End(cmd);

	VkImageMemoryBarrier2 b[2] = {};
	b[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
	b[0].srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
	b[0].srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
	b[0].dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	b[0].dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
	b[0].oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	b[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	b[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b[0].image = src;
	b[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

	b[1] = b[0];
	b[1].srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	b[1].srcAccessMask = 0;
	b[1].dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
	b[1].oldLayout = m.valid ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
	//	First write lands on a freshly created UNDEFINED image; every later
	//	frame finds it in TRANSFER_SRC_OPTIMAL, left there by this same
	//	function's tail below.
	b[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	b[1].image = m.image;

	VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
	di.imageMemoryBarrierCount = 2;
	di.pImageMemoryBarriers = b;
	vkCmdPipelineBarrier2(cmd, &di);

	VkImageCopy region{};
	region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.extent = {HWVK.swapchain_extent.width, HWVK.swapchain_extent.height, 1};
	vkCmdCopyImage(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	               m.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

	b[0].srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	b[0].srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
	b[0].dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
	b[0].dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
	b[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	b[0].newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

	b[1].srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	b[1].srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
	b[1].dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	b[1].dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
	b[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	b[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	vkCmdPipelineBarrier2(cmd, &di);
	m.pending_source_frame = Device.dwFrame;
	m.copy_recorded = true;

	//	The copy above is only recorded here; commit publishes its frame
	//	metadata after EndFrame() confirms the submission.
}

//	TRUE when this frame's pre-grade copy has a reader: an armed async latch
//	(it copies out of the mirror in the same End()), a queued synchronous
//	request awaiting a mirror, or the main menu's save-game thumbnail settle
//	window. The last one is the flag CMainMenu::Screenshot() sets before it
//	re-adds the level for a settle frame and CMainMenu::OnFrame clears in the
//	same call that finally invokes Screenshot(); the renderer sees it as
//	"menu active but not skipping scene rendering" through IMainMenu, so the
//	frames that settle the thumbnail are mirrored and the mirror is current
//	when the synchronous call arrives.
bool r5_screenshot_mirror_wanted()
{
	if (s_async_latch_pending || !s_pending_shots.empty())
		return true;
	IMainMenu* menu = g_pGamePersistent ? g_pGamePersistent->m_pMainMenu : nullptr;
	return menu && menu->IsActive() && !menu->CanSkipSceneRendering();
}

//	TRUE when a synchronous reader can take s_mirror_pregrade right now and
//	get the frame that is on screen.
bool r5_screenshot_mirror_is_current()
{
	return s_mirror_current && s_mirror_pregrade.valid &&
		s_mirror_pregrade.sync_epoch == FrameLoopVK.timeline_epoch;
}

} // namespace

//	Pre-grade capture: called from End() BEFORE r5_output_grade_apply(), so
//	the copy this records is of THIS frame's active target as of that point -
//	see the mirror struct's own header comment for which instance each
//	screenshot path reads. ActiveColorImage() rather than a raw
//	HWVK.swapchain_images[image_index] read: on a presentation-suppressed
//	frame image_index was never advanced (BeginFrame skipped acquire
//	entirely), so that raw index would still name whatever swapchain image
//	the LAST presenting frame acquired - stale content, not this frame's -
//	while ActiveColorImage() resolves through the offscreen registry instead
//	and captures what this frame actually drew.
void r5_screenshot_mirror_update_pregrade()
{
	if (!FrameLoopVK.m_frame_valid)
		return;   // no frame this tick (minimized); mirror stays at its last valid content
	// Presentation suppressed (SVP / camera-latched): this frame's target is the
	// scope view, which must never become the screenshot source.
	if (FrameLoopVK.m_offscreen_active)
		return;
	if (!r5_screenshot_mirror_wanted())
		return;   // nobody will read this frame; skip the full-screen copy
	r5_screenshot_mirror_update_one(s_mirror_pregrade, FrameLoopVK.ActiveColorImage());
}

//	Freezes s_mirror_pregrade's CURRENT content into s_mirror_async_latch
//	the instant ScreenshotAsyncBegin() armed s_async_latch_pending -
//	R4's own t_ss_async semantics (see s_mirror_async_latch's own comment).
//	Must run AFTER r5_screenshot_mirror_update_pregrade() above in the same
//	End(): both source (s_mirror_pregrade) and destination sides record
//	their own TRANSFER_SRC_OPTIMAL <-> TRANSFER_DST_OPTIMAL dance, so the
//	pregrade mirror has to already be sitting in TRANSFER_SRC_OPTIMAL
//	(update_one's own tail layout) before this copies out of it.
void r5_screenshot_mirror_latch_async()
{
	if (!FrameLoopVK.m_frame_valid)
		return;   // no frame this tick (minimized, or BeginFrame failed) - frames[i].cmd is not in the recording state
	if (FrameLoopVK.m_offscreen_active)
		return;   // suppressed frame: the pregrade mirror was not refreshed, nothing to latch
	if (!s_async_latch_pending || !s_mirror_pregrade.copy_recorded)
		return;
	if (!r5_screenshot_mirror_ensure_one(s_mirror_async_latch, s_mirror_pregrade.extent, s_mirror_pregrade.format))
		return;

	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	if (VK_NULL_HANDLE == cmd)
		return;

	VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
	b.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	b.srcAccessMask = 0;
	b.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	b.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
	//	First write lands on a freshly created UNDEFINED image; every later
	//	latch finds it in TRANSFER_SRC_OPTIMAL, left there by this same
	//	function's tail below - same convention as r5_screenshot_mirror_
	//	update_one's own b[1].
	b.oldLayout = s_mirror_async_latch.valid ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
	b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = s_mirror_async_latch.image;
	b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
	di.imageMemoryBarrierCount = 1;
	di.pImageMemoryBarriers = &b;
	vkCmdPipelineBarrier2(cmd, &di);

	VkImageCopy region{};
	region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.extent = {s_mirror_pregrade.extent.width, s_mirror_pregrade.extent.height, 1};
	vkCmdCopyImage(cmd, s_mirror_pregrade.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	               s_mirror_async_latch.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

	b.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
	b.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	b.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
	b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	vkCmdPipelineBarrier2(cmd, &di);

	//	The stamp travels with the BYTES, so it is copied from the source
	//	mirror and never re-read from Device.dwFrame here: the pre-grade
	//	update that runs ahead of this one in the same End() can bail out
	//	(extent refusal, no recording command buffer) and leave its previous
	//	frame's content in place, and what this latch then freezes is that
	//	older frame. Stamping the current frame would name an image the latch
	//	does not hold.
	s_mirror_async_latch.pending_source_frame = s_mirror_pregrade.pending_source_frame;
	s_mirror_async_latch.copy_recorded = true;
}

//	Called from End(), AFTER FrameLoopVK.EndFrame() has actually submitted
//	the command buffer into which the pre-grade update and the async latch
//	recorded their copies. FrameLoopVK.timeline_next only reflects that
//	submit's signal value once EndFrame() has run, so this cannot be folded
//	into either of those functions.
//	Without this, sync_value stays 0 forever and r5_screenshot_read_mirror's
//	wait below is satisfied immediately by whatever the timeline already
//	reached - i.e. no wait at all, and a readback can race the mirror-
//	writing copy while it is still in flight.
void r5_screenshot_mirror_commit(BOOL submitted)
{
	const bool async_copy_submitted = submitted && s_mirror_async_latch.copy_recorded;
	if (submitted)
		s_mirror_current = s_mirror_pregrade.copy_recorded;

	if (submitted && s_mirror_pregrade.copy_recorded)
	{
		s_mirror_pregrade.source_frame = s_mirror_pregrade.pending_source_frame;
		s_mirror_pregrade.sync_value = FrameLoopVK.timeline_next;
		s_mirror_pregrade.sync_epoch = FrameLoopVK.timeline_epoch;
		s_mirror_pregrade.valid = true;
	}
	s_mirror_pregrade.copy_recorded = false;
	s_mirror_pregrade.pending_source_frame = 0;

	if (submitted && s_mirror_async_latch.copy_recorded)
	{
		s_mirror_async_latch.source_frame = s_mirror_async_latch.pending_source_frame;
		s_mirror_async_latch.sync_value = FrameLoopVK.timeline_next;
		s_mirror_async_latch.sync_epoch = FrameLoopVK.timeline_epoch;
		s_mirror_async_latch.valid = true;
	}
	s_mirror_async_latch.copy_recorded = false;
	s_mirror_async_latch.pending_source_frame = 0;

	if (async_copy_submitted)
		s_async_latch_pending = false;
}

//	Replays the synchronous requests queued while the mirror was not current.
//	Called from End() right after the commit above: if that frame carried the
//	pre-grade copy the mirror is current and every request runs against it
//	through the ordinary entry points. A request that sees no copy land within
//	a few submitted frames (extent refusal, no command buffer) is dropped
//	rather than keeping the copy armed forever.
void r5_screenshot_service_pending(BOOL submitted)
{
	if (s_pending_shots.empty())
		return;
	if (!r5_screenshot_mirror_is_current())
	{
		if (!submitted)
			return;
		constexpr u32 k_max_frames_waited = 8;
		for (size_t i = 0; i < s_pending_shots.size();)
		{
			if (++s_pending_shots[i].frames_waited > k_max_frames_waited)
			{
				VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "VK screenshot: no mirror copy landed within %u frames, request dropped", k_max_frames_waited);
				s_pending_shots.erase(s_pending_shots.begin() + i);
			}
			else
				++i;
		}
		return;
	}
	xr_vector<R5_PendingShot> shots;
	shots.swap(s_pending_shots);
	for (const R5_PendingShot& s : shots)
	{
		if (s.take)
			RImplementation.TakeScreenshot(s.name, s.dimensions, s.encoding);
		else
			RImplementation.Screenshot(s.mode, s.has_name ? s.name : nullptr);
	}
}

namespace
{

//	Synchronous, on-demand readback of the mirror into a normalised BGRA
//	buffer - the one operation every public entry point below shares. Uses
//	the same one-shot command buffer idiom as vkTexture.cpp's load-time
//	uploads (HWVK.upload_pool/upload_timeline batch; queue_guard is taken only
//	inside the batch submit), fully decoupled from the frame loop's own submission:
//	the mirror image is never touched by anything else, so this can run at
//	any point in the frame, matching R4's synchronous call-time semantics.
//
//	`hdr10` reports what `out` holds. FALSE: the normalised B,G,R,A bytes described below.
//	TRUE: the mirror is the HDR10 swapchain (A2B10G10R10_UNORM_PACK32 carrying ST.2084 codes), and
//	`out` is its raw packed u32 pixels, untouched (R bits 0..9, G 10..19, B 20..29, A 30..31) -
//	the input r5_hdr10_encode_png16 / r5_hdr10_to_sdr_bgra take.
bool r5_screenshot_read_mirror(R5_ScreenshotMirror& m, xr_vector<u8>& out, u32& w, u32& h, u32& src_frame,
    bool& hdr10)
{
	hdr10 = false;
	if (!m.valid || VK_NULL_HANDLE == m.image)
		return false;
	if (!FrameLoopVK.m_ready || m.sync_epoch != FrameLoopVK.timeline_epoch)
		return false;
	//	Taken here, beside the `valid` gate, rather than left for the caller
	//	to read off the mirror after the fact: what every caller reports has
	//	to be the frame of the bytes THIS call returns.
	src_frame = m.source_frame;

	//	Wait out the submit that last wrote the mirror. A signalled semaphore
	//	establishes the device-to-host (and device-to-device) visibility this
	//	needs; R4's D3DX screenshot calls are synchronous too.
	if (FrameLoopVK.timeline)
	{
		VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
		wi.semaphoreCount = 1;
		wi.pSemaphores = &FrameLoopVK.timeline;
		wi.pValues = &m.sync_value;
		VkResult wait_res;
		do
		{
			wait_res = vkWaitSemaphores(HWVK.device, &wi, UINT64_MAX);
		} while (VK_TIMEOUT == wait_res);
		if (VK_SUCCESS != wait_res)
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				"VK screenshot: mirror wait failed (%d), readback skipped", int(wait_res));
			return false;
		}
	}

	//	Every downstream consumer (BGRA normalize, PNG/JPG/TGA/DDS encode, MP
	//	wire format) assumes 4 bytes/pixel; the mirror inherits the swapchain
	//	format, which r5_select_swapchain_format pins to a known 4-byte pair on
	//	every branch EXCEPT the risky formats[0] last resort: the SDR 8888 pairs,
	//	or A2B10G10R10_UNORM_PACK32 when HDR10 was negotiated (also 4 bytes per
	//	pixel). A wide format from that last resort would overrun a w*h*4 staging
	//	buffer in the copy below. Refuse loudly instead; the pixels would be
	//	wrong-encoded anyway.
	const bool is_hdr10_fmt = VK_FORMAT_A2B10G10R10_UNORM_PACK32 == m.format;
	if (VK_FORMAT_B8G8R8A8_UNORM != m.format && VK_FORMAT_R8G8B8A8_UNORM != m.format &&
	    VK_FORMAT_B8G8R8A8_SRGB != m.format && VK_FORMAT_R8G8B8A8_SRGB != m.format && !is_hdr10_fmt)
	{
		static bool s_warned = false;
		if (!s_warned)
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK screenshot: mirror format %d is neither an 8888 pair nor A2B10G10R10, screenshots disabled",
			    int(m.format));
			s_warned = true;
		}
		return false;
	}

	w = m.extent.width;
	h = m.extent.height;
	const VkDeviceSize bytes = VkDeviceSize(w) * h * 4;

	VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	bci.size = bytes;
	bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	VmaAllocationCreateInfo aci{};
	aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
	aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
	VkBuffer staging = VK_NULL_HANDLE;
	VmaAllocation staging_alloc = VK_NULL_HANDLE;
	VmaAllocationInfo ai{};
	if (VK_SUCCESS != vmaCreateBuffer(HWVK.vma_allocator, &bci, &aci, &staging, &staging_alloc, &ai))
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK screenshot: %u B readback staging refused", u32(bytes));
		return false;
	}

	//	Allocate, record and submit are one span on the shared upload batch
	//	(the batch guard serializes recording; queue_guard is taken only inside
	//	SubmitUploadCmd's batch submit). The host wait for the readback runs
	//	after the span, on the upload timeline, so a screenshot never stalls
	//	the render thread's own submit/present behind a GPU wait. The command
	//	buffer is sync-submitted (not the async variant); it belongs to the
	//	batch, so FreeUploadCmd is a no-op kept for the API.
	VkCommandBuffer cmd = VK_NULL_HANDLE;
	u64 wait_value = 0;
	BOOL ok = FALSE;
	if (HWVK.AllocateUploadCmd(cmd))
	{
		VkBufferImageCopy region{};
		region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
		region.imageExtent = {w, h, 1};
		//	m.image sits in TRANSFER_SRC_OPTIMAL between frames (see
		//	r5_screenshot_mirror_update_one) - no barrier needed to read it.
		vkCmdCopyImageToBuffer(cmd, m.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging, 1, &region);

		ok = HWVK.SubmitUploadCmd(cmd, wait_value);
		if (!ok)
		{
			//	Never reached the GPU (end/submit refused): free it now.
			HWVK.FreeUploadCmd(cmd);
			cmd = VK_NULL_HANDLE;
		}
	}

	//	No lock held. FALSE leaves the copy's completion unproven (device
	//	lost); the staging buffer and command buffer are still released below,
	//	as the upload API's contract allows.
	if (ok)
		ok = HWVK.WaitUploadCmd(wait_value);
	if (VK_NULL_HANDLE != cmd)
		HWVK.FreeUploadCmd(cmd);

	if (!ok)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK screenshot: readback submit failed");
		vmaDestroyBuffer(HWVK.vma_allocator, staging, staging_alloc);
		return false;
	}

	vmaInvalidateAllocation(HWVK.vma_allocator, staging_alloc, 0, VK_WHOLE_SIZE);
	out.resize(size_t(bytes));
	memcpy(out.data(), ai.pMappedData, size_t(bytes));
	vmaDestroyBuffer(HWVK.vma_allocator, staging, staging_alloc);

	//	HDR10: hand the packed 10-bit pixels over as read. No byte swap applies -
	//	the A2B10G10R10 layout is what the HDR10 encoders consume.
	if (is_hdr10_fmt)
	{
		hdr10 = true;
		return true;
	}

	//	Everything downstream wants Windows byte order (B,G,R,A): TGA 24-bit
	//	reads p[0..2] as BGR, CxImage's/PNG's 24bpp storage want the same
	//	triple order (PNG's own writer below un-swaps to R,G,B), and the DDS
	//	writers use A8R8G8B8 masks. VK_FORMAT_B8G8R8A8_UNORM and
	//	VK_FORMAT_B8G8R8A8_SRGB are BOTH already byte-order B,G,R,A - SRGB
	//	only changes the colour-space interpretation, not the channel
	//	order - so neither needs a swap; only the two R8G8B8A8_* formats
	//	(RGBA byte order) do. This is R4's own "swap r and b" step, which
	//	its DXGI_FORMAT_R8G8B8A8 backbuffer always needs.
	if (VK_FORMAT_R8G8B8A8_UNORM == m.format || VK_FORMAT_R8G8B8A8_SRGB == m.format)
	{
		u32* px = (u32*)out.data();
		const size_t count = size_t(w) * h;
		for (size_t i = 0; i < count; ++i)
		{
			const u32 p = px[i];
			px[i] = (p & 0xFF00FF00u) | ((p & 0x00FF0000u) >> 16) | ((p & 0x000000FFu) << 16);
		}
	}
	return true;
}

//	JPEG through CxImage, which is the encoder xrGame's screenshot_manager
//	already uses. Only JPG is compiled in on this tree (ximacfg.h has PNG, BMP
//	and TGA at 0).
BOOL r5_write_jpg(IWriter& fs, const u8* bgra, u32 w, u32 h)
{
	//	CxImage's 24bpp storage is a Windows DIB triple - B,G,R - which is
	//	already the byte order of the readback; bFlipImage because a DIB is
	//	bottom-up and the copy is top-down.
	xr_vector<u8> bgr(size_t(w) * h * 3);
	for (size_t i = 0, n = size_t(w) * h; i < n; ++i)
	{
		bgr[i * 3 + 0] = bgra[i * 4 + 0];
		bgr[i * 3 + 1] = bgra[i * 4 + 1];
		bgr[i * 3 + 2] = bgra[i * 4 + 2];
	}

	CxImage img;
	if (!img.CreateFromArray(bgr.data(), w, h, 24, w * 3, true))
		return FALSE;
	img.SetJpegQuality(90);

	BYTE* encoded = nullptr;
	long encoded_size = 0;
	if (!img.Encode(encoded, encoded_size, CXIMAGE_FORMAT_JPG) || !encoded)
		return FALSE;
	fs.w(encoded, u32(encoded_size));
	img.FreeMemory(encoded);
	return TRUE;
}

//	Minimal, dependency-free PNG encoder - see the file header comment above
//	for why this exists instead of a CxImage/libpng path.
u32 r5_png_crc32(const u8* data, size_t len, u32 crc = 0xFFFFFFFFu)
{
	for (size_t i = 0; i < len; ++i)
	{
		crc ^= data[i];
		for (int b = 0; b < 8; ++b)
			crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
	}
	return crc;
}

u32 r5_png_adler32(const u8* data, size_t len)
{
	u32 a = 1, b = 0;
	for (size_t i = 0; i < len; ++i)
	{
		a = (a + data[i]) % 65521u;
		b = (b + a) % 65521u;
	}
	return (b << 16) | a;
}

void r5_png_put_u32be(xr_vector<u8>& out, u32 v)
{
	out.push_back(u8(v >> 24));
	out.push_back(u8(v >> 16));
	out.push_back(u8(v >> 8));
	out.push_back(u8(v));
}

void r5_png_chunk(xr_vector<u8>& out, const char type[4], const u8* data, u32 len)
{
	r5_png_put_u32be(out, len);
	const size_t crc_start = out.size();
	out.insert(out.end(), type, type + 4);
	if (len)
		out.insert(out.end(), data, data + len);
	const u32 crc = r5_png_crc32(out.data() + crc_start, out.size() - crc_start) ^ 0xFFFFFFFFu;
	r5_png_put_u32be(out, crc);
}

//	`bgra`: the mirror readback's normalised order (B,G,R,A per pixel). PNG
//	wants R,G,B; alpha is dropped, matching every other SM_NORMAL encoding
//	(JPG/TGA both write 24-bit RGB, never the backbuffer's leftover blend
//	alpha).
BOOL r5_write_png(IWriter& fs, const u8* bgra, u32 w, u32 h)
{
	xr_vector<u8> out;
	out.reserve(size_t(w) * h * 3 + 4096);
	static const u8 sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
	out.insert(out.end(), sig, sig + 8);

	u8 ihdr[13];
	ihdr[0] = u8(w >> 24); ihdr[1] = u8(w >> 16); ihdr[2] = u8(w >> 8); ihdr[3] = u8(w);
	ihdr[4] = u8(h >> 24); ihdr[5] = u8(h >> 16); ihdr[6] = u8(h >> 8); ihdr[7] = u8(h);
	ihdr[8] = 8;     // bit depth
	ihdr[9] = 2;     // color type: RGB
	ihdr[10] = 0;    // compression: deflate
	ihdr[11] = 0;    // filter: adaptive (per-scanline byte below is 0/None)
	ihdr[12] = 0;    // interlace: none
	r5_png_chunk(out, "IHDR", ihdr, sizeof(ihdr));

	//	Filtered, uncompressed pixel stream: one leading filter-type byte
	//	(0 = None) per scanline, then w*3 RGB bytes.
	xr_vector<u8> raw(size_t(h) * (1 + size_t(w) * 3));
	u8* dst = raw.data();
	for (u32 y = 0; y < h; ++y)
	{
		*dst++ = 0;   // filter: None
		const u8* row = bgra + size_t(y) * w * 4;
		for (u32 x = 0; x < w; ++x)
		{
			dst[0] = row[x * 4 + 2];   // R
			dst[1] = row[x * 4 + 1];   // G
			dst[2] = row[x * 4 + 0];   // B
			dst += 3;
		}
	}

	//	zlib stream: 2-byte header, one or more stored (uncompressed) DEFLATE
	//	blocks (BTYPE 00, max 65535 B each per RFC1951), Adler-32 trailer.
	xr_vector<u8> zlib_stream;
	zlib_stream.reserve(raw.size() + raw.size() / 65535 * 5 + 16);
	zlib_stream.push_back(0x78);
	zlib_stream.push_back(0x01);   // CMF/FLG: 32K window, no preset dict, fastest
	size_t off = 0;
	do
	{
		const size_t remain = raw.size() - off;
		const u16 block = u16(remain > 65535 ? 65535 : remain);
		const bool final_block = (off + block >= raw.size());
		const u16 nlen = u16(~block);
		zlib_stream.push_back(final_block ? 1 : 0);
		zlib_stream.push_back(u8(block));
		zlib_stream.push_back(u8(block >> 8));
		zlib_stream.push_back(u8(nlen));
		zlib_stream.push_back(u8(nlen >> 8));
		zlib_stream.insert(zlib_stream.end(), raw.data() + off, raw.data() + off + block);
		off += block;
	} while (off < raw.size());
	const u32 adler = r5_png_adler32(raw.data(), raw.size());
	r5_png_put_u32be(zlib_stream, adler);

	//	One IDAT chunk for the whole zlib stream - screenshots never get
	//	remotely close to the 2^31-1 B chunk-length limit, and R4's own D3DX
	//	PNG writer is one opaque call with no chunk splitting either.
	r5_png_chunk(out, "IDAT", zlib_stream.data(), u32(zlib_stream.size()));
	r5_png_chunk(out, "IEND", nullptr, 0);

	fs.w(out.data(), u32(out.size()));
	return TRUE;
}

//	HDR10 F12 screenshot, R4's HDR10SavePNG: the raw PQ codes as a 16-bit RGB PNG tagged with a
//	cICP chunk (BT.2020 / PQ / RGB / full range), written under $screenshots$. R4's name rule is
//	reproduced exactly: always ".png", whatever ps_r_screenshot_token says, because the file is
//	only meaningful as that PNG (a JPG or TGA of PQ codes would be wrong-looking, not just wide).
//	`a2b10g10r10` is the mirror readback with hdr10 TRUE.
BOOL r5_write_hdr10_png(const u32* a2b10g10r10, u32 w, u32 h, u32 src_frame)
{
	xr_vector<u8> png;
	if (!r5_hdr10_encode_png16(a2b10g10r10, w, h, png))
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK screenshot: HDR10 PNG encode failed (%ux%u)", w, h);
		return FALSE;
	}
	string64 t_stemp;
	string_path buf;
	xr_sprintf(buf, sizeof(buf), "ss_%s_%s_(%s).png", Core.UserName, timestamp(t_stemp),
	           g_pGameLevel ? g_pGameLevel->name().c_str() : "mainmenu");
	IWriter* fs = FS.w_open("$screenshots$", buf);
	if (!fs)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK screenshot: cannot open $screenshots$\\%s", buf);
		return FALSE;
	}
	fs->w(png.data(), u32(png.size()));
	FS.w_close(fs);
	VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
	    "VK screenshot: %s (%ux%u, HDR10 16-bit PQ), source frame %u", buf, w, h, src_frame);
	return TRUE;
}

//	HDR10 -> SDR for every output that is an 8-bit image: in place, packed A2B10G10R10 in, BGRA
//	(0xAARRGGBB, the order the A8R8G8B8 DDS / TGA / MP writers expect) out, at full size. The
//	later resize is the SDR path's own imf_Process. SDR white / peak come from the same shared
//	cvars R4's HDR10ToSDR reads (ps_r4_hdr10_ui_nits, ps_r4_hdr10_whitepoint_nits). R4 averages a
//	4x4 grid of taps while it downsizes; this converts first and lets imf_Process (lanczos3) do the
//	filtering, the same resampler the SDR thumbnail uses.
void r5_hdr10_mirror_to_sdr(xr_vector<u8>& pixels, u32 w, u32 h)
{
	u32* px = (u32*)pixels.data();
	r5_hdr10_to_sdr_bgra(px, w, h, px, ps_r4_hdr10_ui_nits, ps_r4_hdr10_whitepoint_nits);
}
} // namespace

void CRender::ScreenshotImpl(ScreenshotMode mode, LPCSTR name, CMemoryWriter* memory_writer)
{
	if (!r5_screenshot_mirror_is_current())
	{
		//	Not mirroring this frame: queue the request, End() records the copy.
		//	A caller-owned writer cannot outlive this call, so that form cannot
		//	be queued.
		if (memory_writer)
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK screenshot: no current frame for a memory screenshot (mode %d)", int(mode));
			return;
		}
		R5_PendingShot shot;
		shot.mode = mode;
		shot.has_name = name != nullptr;
		if (name)
			xr_strcpy(shot.name, sizeof(shot.name), name);
		s_pending_shots.push_back(shot);
		return;
	}

	xr_vector<u8> bgra;
	u32 w = 0, h = 0, src_frame = 0;
	bool hdr10 = false;
	if (!r5_screenshot_read_mirror(s_mirror_pregrade, bgra, w, h, src_frame, hdr10))
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK screenshot: no frame captured yet (mode %d)", int(mode));
		return;
	}
	if (hdr10)
	{
		//	R4's split (r__screenshot.cpp, HDR10 back buffer): F12 keeps the raw PQ codes as a
		//	16-bit PNG; every other mode wants an 8-bit image and gets the SDR conversion. R4
		//	writes nothing for level-map/cubemap/MP modes under HDR10; here they take the same
		//	SDR conversion, which costs nothing and leaves them working.
		if (IRender_interface::SM_NORMAL == mode)
		{
			r5_write_hdr10_png((const u32*)bgra.data(), w, h, src_frame);
			return;
		}
		r5_hdr10_mirror_to_sdr(bgra, w, h);
	}
	u8* px8 = bgra.data();
	u32* px = (u32*)px8;

	switch (mode)
	{
	case IRender_interface::SM_NORMAL:
		{
			//	R4's name, verbatim. The extension tracks the token the same
			//	way, with a real PNG encoder for token 1 (see the file header
			//	comment).
			const u32 token = ps_r_screenshot_token;
			LPCSTR ext = (0 == token) ? "jpg" : (1 == token) ? "png" : "tga";

			string64 t_stemp;
			string_path buf;
			xr_sprintf(buf, sizeof(buf), "ss_%s_%s_(%s).%s", Core.UserName, timestamp(t_stemp),
			           g_pGameLevel ? g_pGameLevel->name().c_str() : "mainmenu", ext);

			IWriter* fs = FS.w_open("$screenshots$", buf);
			if (!fs)
			{
				VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "VK screenshot: cannot open $screenshots$\\%s", buf);
				break;
			}
			BOOL ok = FALSE;
			if (0 == token)
			{
				ok = r5_write_jpg(*fs, px8, w, h);
				if (!ok)
					VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
					    "VK screenshot: JPEG encode failed, writing TGA bytes into '%s'", buf);
			}
			else if (1 == token)
			{
				ok = r5_write_png(*fs, px8, w, h);
				if (!ok)
					VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
					    "VK screenshot: PNG encode failed, writing TGA bytes into '%s'", buf);
			}
			if (!ok)
			{
				TGAdesc p;
				p.format = IMG_24B;
				p.scanlenght = w * 4;
				p.width = w;
				p.height = h;
				p.data = px;
				p.maketga(*fs);
			}
			FS.w_close(fs);
			VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
			    "VK screenshot: %s (%ux%u), source frame %u", buf, w, h, src_frame);
		}
		break;

	case IRender_interface::SM_FOR_GAMESAVE:
		{
			//	R4 hands D3DX a 128x128 BC1 destination and lets it resize; the
			//	same downscale here is imf_Process, which is what R4 uses for the
			//	level-map mode. The result goes out uncompressed - the load list
			//	reads it either way.
			xr_vector<u32> thumb(R5_GAMESAVE_SIZE * R5_GAMESAVE_SIZE);
			imf_Process(thumb.data(), R5_GAMESAVE_SIZE, R5_GAMESAVE_SIZE, px, w, h, imf_lanczos3);
			//	The alpha of a presented swapchain image is whatever the last
			//	blend left; a thumbnail sampled with it would key out. Opaque.
			for (u32& p : thumb)
				p |= 0xFF000000u;

			R5_DDS_Header hdr;
			r5_dds_header_a8r8g8b8(hdr, R5_GAMESAVE_SIZE, R5_GAMESAVE_SIZE);

			//	Absolute path from the caller (autosave_manager.cpp already ran
			//	FS.update_path), so w_open takes it unqualified - as R4 does.
			IWriter* fs = FS.w_open(name);
			if (!fs)
			{
				VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "VK screenshot: cannot open '%s' for the save thumbnail", name);
				break;
			}
			fs->w(&hdr, sizeof(hdr));
			fs->w(thumb.data(), u32(thumb.size() * 4));
			FS.w_close(fs);
			VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
			    "VK screenshot: save thumbnail '%s', source frame %u", name, src_frame);
		}
		break;

	case IRender_interface::SM_FOR_LEVELMAP:
	case IRender_interface::SM_FOR_CUBEMAP:
		{
			//	R4's shape exactly: a SQUARE height x height lanczos resample of
			//	the whole frame, written as a 24-bit TGA under "$screenshots$".
			string_path buf;
			strconcat(sizeof(buf), buf, name, ".tga");
			IWriter* fs = FS.w_open("$screenshots$", buf);
			if (!fs)
			{
				VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "VK screenshot: cannot open $screenshots$\\%s", buf);
				break;
			}
			xr_vector<u32> square(size_t(h) * h);
			imf_Process(square.data(), h, h, px, w, h, imf_lanczos3);

			TGAdesc p;
			p.format = IMG_24B;
			p.scanlenght = h * 4;
			p.width = h;
			p.height = h;
			p.data = square.data();
			p.maketga(*fs);
			FS.w_close(fs);
			//	Names the written file in the log; DedicatedOnly, as a separate
			//	record, while the records above stay where R4-comparable readers
			//	expect.
			VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK screenshot: %s (%ux%u), source frame %u", buf, h, h, src_frame);
		}
		break;

	case IRender_interface::SM_FOR_MPSENDING:
		{
			//	MP-only path (xrGame's screenshot_manager, never exercised by
			//	Anomaly single-player); the caller picks file or memory
			//	destination the same way R4's one case-block does. R4
			//	block-compresses to BC1; this path writes the same uncompressed
			//	A8R8G8B8 DDS shape the gamesave thumbnail uses, just at R4's
			//	SM_FOR_SEND dimensions.
			xr_vector<u32> thumb(size_t(R5_MPSEND_WIDTH) * R5_MPSEND_HEIGHT);
			imf_Process(thumb.data(), R5_MPSEND_WIDTH, R5_MPSEND_HEIGHT, px, w, h, imf_lanczos3);
			for (u32& p : thumb)
				p |= 0xFF000000u;

			R5_DDS_Header hdr;
			r5_dds_header_a8r8g8b8(hdr, R5_MPSEND_WIDTH, R5_MPSEND_HEIGHT);

			if (memory_writer)
			{
				memory_writer->w(&hdr, sizeof(hdr));
				memory_writer->w(thumb.data(), u32(thumb.size() * 4));
				VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
				    "VK screenshot: MP screenshot -> memory (%ux%u), source frame %u",
				    R5_MPSEND_WIDTH, R5_MPSEND_HEIGHT, src_frame);
				break;
			}
			if (!name)
				break;
			IWriter* fs = FS.w_open(name);
			if (!fs)
			{
				VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "VK screenshot: cannot open '%s' for the MP screenshot", name);
				break;
			}
			fs->w(&hdr, sizeof(hdr));
			fs->w(thumb.data(), u32(thumb.size() * 4));
			FS.w_close(fs);
			VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
			    "VK screenshot: MP screenshot '%s', source frame %u", name, src_frame);
		}
		break;

	default:
		break;
	}
}

void CRender::Screenshot(ScreenshotMode mode, LPCSTR name)
{
	ScreenshotImpl(mode, name, nullptr);
}

void CRender::Screenshot(ScreenshotMode mode, CMemoryWriter& memory_writer)
{
	ScreenshotImpl(mode, nullptr, &memory_writer);
}

//	Lua level.take_screenshot -> CRender::TakeScreenshot. R4's own body (the
//	USE_DX10/DX11 arm) resizes the current frame to the caller's requested
//	dimensions and saves a DDS to $game_textures$.
//
//	Encoding contract, re-derived exactly: R4 clamps `encoding` into
//	[eDXE_A8R8G8B8, eDXE_DXT5] BEFORE the switch, and eDXE_BC7 (=3) is
//	OUTSIDE that range (eDXE_DXT5=2), so a BC7 request silently downgrades to
//	eDXE_DXT5/BC5 before the switch ever runs; the switch's own
//	`case eDXE_BC7:` block is dead code in every real R4 build. Matched
//	verbatim below, not "fixed": R4's actual mechanism is the contract,
//	bug-for-bug. R4's own DXGI_FORMAT_BC5_UNORM destination for eDXE_DXT5
//	means R and G only - B/A are genuinely dropped (see r5_bc5_encode_block's
//	own comment).
void CRender::TakeScreenshot(LPCSTR path, Fvector2 dimensions, DxEncoding encoding)
{
	if (!r5_screenshot_mirror_is_current())
	{
		//	Not mirroring this frame: queue the request, End() records the copy.
		R5_PendingShot shot;
		shot.take = true;
		shot.has_name = true;
		xr_strcpy(shot.name, sizeof(shot.name), path);
		shot.dimensions = dimensions;
		shot.encoding = encoding;
		s_pending_shots.push_back(shot);
		return;
	}

	xr_vector<u8> bgra;
	u32 sw = 0, sh = 0, src_frame = 0;
	bool hdr10 = false;
	if (!r5_screenshot_read_mirror(s_mirror_pregrade, bgra, sw, sh, src_frame, hdr10))
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK screenshot: TakeScreenshot('%s') - no frame captured yet", path);
		return;
	}
	//	R4 (DX11): HDR10ToSDR(src, 0) - the whole frame to an 8-bit image, then the ordinary
	//	resize/encode below.
	if (hdr10)
		r5_hdr10_mirror_to_sdr(bgra, sw, sh);

	string_path fname;
	if (0 == strext(path))
		strconcat(sizeof(fname), fname, path, ".dds");
	else
		xr_strcpy(fname, sizeof(fname), path);
	FS.update_path(fname, "$game_textures$", fname);

	int width = int(dimensions.x), height = int(dimensions.y);
	clamp(width, 0, int(sw));
	clamp(height, 0, int(sh));
	if (width <= 0 || height <= 0)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK screenshot: TakeScreenshot('%s') - degenerate %dx%d request", path, width, height);
		return;
	}

	DxEncoding clamped = encoding;
	if (clamped < eDXE_A8R8G8B8) clamped = eDXE_A8R8G8B8;
	if (clamped > eDXE_DXT5) clamped = eDXE_DXT5;  // R4's own clamp - BC7 unreachable, see header comment

	xr_vector<u32> resized(size_t(width) * height);
	imf_Process(resized.data(), u32(width), u32(height), (u32*)bgra.data(), sw, sh, imf_lanczos3);
	for (u32& p : resized)
		p |= 0xFF000000u;

	R5_DDS_Header hdr;
	IWriter* fs = FS.w_open(fname);
	if (!fs)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK screenshot: cannot open '%s' for TakeScreenshot", fname);
		return;
	}

	if (eDXE_A8R8G8B8 == clamped)
	{
		r5_dds_header_a8r8g8b8(hdr, u32(width), u32(height));
		fs->w(&hdr, sizeof(hdr));
		fs->w(resized.data(), u32(resized.size() * 4));
	}
	else
	{
		const bool bc5 = (eDXE_DXT5 == clamped);
		r5_dds_header_compressed(hdr, u32(width), u32(height), bc5 ? r5_fourcc('A', 'T', 'I', '2')
		                                                            : r5_fourcc('D', 'X', 'T', '1'),
		                         bc5 ? 16u : 8u);
		xr_vector<u8> compressed;
		r5_bc_encode_image(compressed, resized.data(), u32(width), u32(height), bc5);
		fs->w(&hdr, sizeof(hdr));
		fs->w(compressed.data(), u32(compressed.size()));
	}
	FS.w_close(fs);
	VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
	    "VK screenshot: TakeScreenshot '%s' (%dx%d, encoding %d), source frame %u", fname, width,
	    height, int(clamped), src_frame);
}

//	MP async screenshot pair (xrGame's screenshot_manager). R4 flips
//	m_bMakeAsyncSS and lets the NEXT frame's DoAsyncScreenshot() copy the
//	backbuffer into a dedicated t_ss_async texture, frozen there until
//	ScreenshotAsyncEnd reads it back. Begin() here arms s_async_latch_pending
//	instead of reading the live pre-grade mirror directly:
//	r5_screenshot_mirror_latch_async() (called from End(), every frame)
//	freezes s_mirror_pregrade's content into s_mirror_async_latch on the
//	FIRST eligible frame after this call, which is what matches R4's
//	one-frame-later semantics regardless of how many frames later
//	ScreenshotAsyncEnd() actually reads it back. Reading the live mirror at
//	End()-call time instead would let the captured content drift arbitrarily
//	far from Begin().
void CRender::ScreenshotAsyncBegin()
{
	VERIFY(!s_async_pending);
	s_async_pending = true;
	s_async_latch_pending = true;
}

void CRender::ScreenshotAsyncEnd(CMemoryWriter& memory_writer)
{
	VERIFY(s_async_pending);

	xr_vector<u8> bgra;
	u32 w = 0, h = 0, src_frame = 0;
	bool hdr10 = false;
	if (s_async_latch_pending)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK screenshot: ScreenshotAsyncEnd - no frame latched yet");
		return;
	}
	s_async_pending = false;
	if (!r5_screenshot_read_mirror(s_mirror_async_latch, bgra, w, h, src_frame, hdr10))
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK screenshot: ScreenshotAsyncEnd - no frame latched yet");
		return;
	}
	//	The wire format is 8-bit pixels the MP caller decodes itself, so an HDR10 frame goes
	//	out as its SDR conversion (R4 leaves ScreenshotAsyncEnd unguarded and ships whatever
	//	10-bit pixels the copy holds).
	if (hdr10)
		r5_hdr10_mirror_to_sdr(bgra, w, h);
	//	R4's wire format exactly (r__screenshot.cpp): width, height, then raw
	//	32-bit pixels with alpha killed - no container format, the MP caller
	//	decodes the header itself.
	u32* px = (u32*)bgra.data();
	for (size_t i = 0, n = size_t(w) * h; i < n; ++i)
		px[i] |= 0xFF000000u;
	memory_writer.w(&w, sizeof(w));
	memory_writer.w(&h, sizeof(h));
	memory_writer.w(bgra.data(), w * h * 4);
	//	The latched frame is the whole point of this pair: without it a wire
	//	screenshot cannot be told apart from the one the caller expected, and
	//	the latch can legitimately hold a frame older than the Begin() call.
	VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK screenshot: ScreenshotAsyncEnd -> memory (%ux%u), source frame %u", w, h, src_frame);
}
