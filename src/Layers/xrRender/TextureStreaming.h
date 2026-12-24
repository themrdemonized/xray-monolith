#pragma once

// Demand-driven mip streaming for level textures. DX11 only. Each level texture's wanted lod
// for the current view is computed from demand, and the level class and the arrival act on
// it. Everything here does nothing while r__tex_res_level is off.
//
// The level stream table has one entry per static leaf visual (sphere, texel density, the
// limits past which the renderer does not draw it, and the textures each of its shader
// elements draws with). A worker computes demand from distance for every entry; the
// render traversal only stamps the entries it draws, which tells visible demand from
// demand behind the camera or occluded. Dynamic objects record their demand on sampled
// frames, straight from r_dsgraph_insert_dynamic.

#if defined(USE_DX11)

#include "xrRender_console.h"

class dxRender_Visual;
class CTexture;
struct ShaderElement;
class IReader;

// Whether the stream table is built and fed
IC bool res_stream_on()
{
	return ps_r__tex_res_level != 0;
}
// res_update_tagging(): the level class may have changed
void res_stream_on_changed();

// The stamps of the table's entries (frame each was last drawn by the main view or the
// scope viewport); null while there is no table
extern std::atomic<u32>* g_res_stream_stamps;

// r_dsgraph_insert_static, main view only: the visual with this table entry
// (dxRender_Visual::stream_instance) was drawn this frame
IC void res_stream_stamp(u32 instance)
{
	if (instance != u32(-1) && g_res_stream_stamps && res_stream_on())
		g_res_stream_stamps[instance].store(Device.dwFrame, std::memory_order_relaxed);
}

// r_dsgraph_insert_dynamic, main view only: records the demand of a dynamic visual for
// the level textures its element draws with. Acts on sample frames only.
extern bool g_res_stream_sample_frame;
void res_stream_record_dynamic_impl(dxRender_Visual* V, ShaderElement* sh, float distSQ, const Fmatrix* xform);
IC void res_stream_record_dynamic(dxRender_Visual* V, ShaderElement* sh, float distSQ, const Fmatrix* xform)
{
	if (g_res_stream_sample_frame)
		res_stream_record_dynamic_impl(V, sh, distSQ, xform);
}

// Model load (Fvisual::Load): for an OGF model with its own vertices and indices, stores
// its density (world metres per base UV unit) on the visual.
void res_stream_model_density(dxRender_Visual* V, IReader* data);

// CRender::level_Load, at its end: builds the table if the level class is on (otherwise
// the first level frame with it on does)
void res_stream_level_load();
// CRender::level_Unload, before the visuals are destroyed: waits for the worker and drops
// the table
void res_stream_level_unload();
// Render thread, every level frame, before the main traversal
void res_stream_frame();

// Waits for a running worker pass, so a reader sees finished state
void res_stream_wait();

// The level pressure pass (render thread):
// - the level tier: whether T is a level-class texture sitting finer than it needs
//   (finer than wanted - margin, or above the class floor with no demand), not pinned or
//   swapping; if so the lod to demote it to and the bytes that frees;
// - the global level bias on wanted (0-2), raised while pressure stays above the target
//   once every tier is spent, lowered when the bytes the lower bias would promote fit
//   under the target minus r__tex_stream_bias_headroom. Settled: a merge has run since it
//   last changed (so its excess is visible) and it has dwelt r__tex_stream_bias_dwell
//   frames.
bool res_stream_level_excess(CTexture* T, u8& target, u32& saving);
int res_stream_level_bias();
bool res_stream_level_bias_settled();
void res_stream_level_bias_set(int bias);
// The bytes the level class would add if wanted were computed with this bias
u64 res_stream_level_growth(int bias);

// The arrival (r__tex_res_level_arrival):
// - IGame_Level::Load (ResourcesLevelLoadStart): opens the deferral window, which the
//   table build closes;
// - _CreateTexture, any thread: true if T is a level texture created in the window, left
//   unqueued (res_level_deferred) for the table build and the arrival pass;
// - _DeleteTexture and the merge to legacy: T leaves the deferral.
void res_stream_level_load_start();
bool res_stream_defer_create(CTexture* T);
void res_stream_forget_deferred(CTexture* T);

// The shared residency settle. Done when the loads it tracks have finished, nothing waits
// at tlp_now or tlp_soon and (for a script's) no swap is queued or waiting, or at its time
// cap. The level load's begins with the arrival pass and tracks its loads; while it runs
// the loading screen holds (CRenderDevice::End, render thread). A script's (fast travel):
// res_settle_begin (cap timeout_ms, 0: r__tex_stream_settle_ms), then poll res_settled from
// any thread.
bool res_settle_hold();
void res_settle_begin(LPCSTR reason, u32 timeout_ms);
bool res_settled();
// res_frame(), every Device.Begin (loading screen frames included): checks the settle
// and feeds the next wave of its loads
void res_settle_tick();

#endif // USE_DX11
