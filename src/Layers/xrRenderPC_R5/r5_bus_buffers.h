// Shader bus buffer lanes on R5 (ShaderBus::set_buffer): the GPU copy of a `Buffer<float4>` /
// `Buffer<uint4>` lane a shader reads through `bus_<id>`, and the `RWBuffer<...>` a compute pass
// writes. Counterpart of dxRenderDeviceRender_bus.cpp's bus_buffers_update, bus_buffer_uav and
// bus_buffer_args on dev-mt.
//
// A lane's buffer is one VkBuffer (UNIFORM_TEXEL | TRANSFER_DST | TRANSFER_SRC, plus STORAGE_TEXEL
// when a compute pass of the owner writes it, INDIRECT when one dispatches from it) of buffer_bound 16 byte
// rows, device local through VMA, with texel views:
//   - a four wide view, R32G32B32A32_SFLOAT for a float lane, R32G32B32A32_UINT for a uint lane,
//     for Buffer<float4> / Buffer<uint4> and for RWBuffer<float4> / RWBuffer<uint4>;
//   - for a uint lane a compute pass writes also R32_UINT, four elements a row, for RWBuffer<uint>
//     (InterlockedAdd). A lane no pass writes has no storage usage and no storage view.
// A new buffer starts at zero bits (vkCmdFillBuffer). A lane no compute pass writes uploads its
// CPU rows whenever the lane's `changes` count moves. A buffer is freed (views first) when its
// spec changes and at reset and device teardown; the free retires to the frame timeline, so
// frames in flight never see a destroyed buffer.
//
// How a shader reaches it: the draw and dispatch binders (vkDraw.cpp) call the resolver this
// module registers with vk_set_texel_buffer_resolver for every declared Buffer<T> / RWBuffer<T>
// binding. The lane is found by the CTexture alias the blender bound at the binding's slot
// (`$user$busbuf_<id>` for a float lane, `$user$busbufu_<id>` for a uint lane, the names
// bus_alias builds and the DX11 renderers use) or, with no alias bound, by the declared HLSL name
// `bus_<id>`. The alias CTextures exist (created here with the buffer) but carry no surface.
//
// Synchronisation recorded here: a transfer-write to consumer barrier after every fill and
// upload, a consumer to transfer barrier before an upload into a buffer that already exists.
// The barriers around compute writes and indirect reads are recorded by the dispatch
// (vk_submit_dispatch / vk_submit_dispatch_indirect, vkDraw.cpp).
#pragma once

// True when the device has the texel buffer features the lanes need (UNIFORM_TEXEL_BUFFER on
// R32G32B32A32_SFLOAT and R32G32B32A32_UINT). False leaves every buffer lane unbuilt; the
// caller then must not call ShaderBus::enable_buffers().
bool r5_bus_buffers_supported();

// True when compute passes can write the lanes: STORAGE_TEXEL_BUFFER on both four wide formats and
// on R32_UINT, and atomics on R32_UINT (InterlockedAdd on a RWBuffer<uint>). False means a
// pass that writes a buffer lane is failed with a status reason (r5_bus_passes.cpp); enable_gpu_lanes
// does not depend on it.
bool r5_bus_buffers_gpu_supported();

// Once per frame from CRenderDeviceRenderR5::Begin(), after the frame slot is acquired and before
// r5_bus_targets_update (DX11 order: buffers, targets, passes): registers the resolver on first
// use, frees what the retirement timeline has passed, then creates, keeps, recreates or drops each
// buffer per the lane's buffer_bound / buffer_kind / buffer_gpu / buffer_args and records fills and
// uploads on the frame's command buffer with no rendering scope open (closing an open one).
void r5_bus_buffers_update();

// Retires every buffer and its views and forgets what they held, keeping the slots, so no GPU
// copy outlives a reset. The next r5_bus_buffers_update recreates them. Retired buffers are freed
// when the frame timeline passes them, or at once for a timeline of an earlier epoch (a full
// frame loop rebuild waits the device idle first).
void r5_bus_buffers_release();

// r5_bus_buffers_release and then frees everything now, forgets the slots and the alias textures
// and unregisters the resolver. Device teardown with the device idle and the resource manager
// still alive.
void r5_bus_buffers_destroy();

// The compute view of a buffer lane: true when the lane has a built buffer, with its row count.
// scalar asks for the one-uint-an-element view (a uint lane's RWBuffer<uint>), the same lookup as
// DX11's bus_buffer_uav (the view itself is bound by the dispatch binder, by name or alias).
bool r5_bus_buffer_uav(const shared_str& id, bool scalar, u32& rows);

// The buffer a compute pass of `owner` dispatches from: null until the lane holds the row, is not
// a uint lane, was not sized for args (buffer_args) or belongs to another owner. Pair with
// CBackend::ComputeIndirect(args, row * 16).
VkBuffer r5_bus_buffer_args(const shared_str& id, const shared_str& owner, u32 row);

// Moves on every create of the lane's buffer, 0 for a lane with no buffer. Compare it to restart
// a pass' pass_time counters (r5_bus_target_clears falls back to it for a buffer lane id).
u32 r5_bus_buffer_creates(const shared_str& id);

// The row count and kind (ShaderBus::kind_float / kind_uint) of a lane's built buffer, false for a
// lane with none or one not yet zeroed. For a readback (r5_bus_readback.h) to size its copy.
bool r5_bus_buffer_info(const shared_str& id, u32& rows, u8& kind);

// Records the copy of rows first .. first + count - 1 of a lane's buffer into the start of `dst`
// (TRANSFER_DST usage, count * 16 bytes) on `cmd`, ordered after every earlier compute and transfer
// write of the buffer and before any later use of it. False with nothing recorded when the lane has
// no ready buffer or the rows are not all inside it. No rendering scope may be open.
bool r5_bus_buffer_copy_rows(VkCommandBuffer cmd, const shared_str& id, u32 first, u32 count, VkBuffer dst);
