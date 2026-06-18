# OpenXRay PR #1321 Implementation Plan

## Scope

This plan covers analyzing and porting [OpenXRay/xray-16#1321](https://github.com/OpenXRay/xray-16/pull/1321) into the Monolith codebase after the PR #1317 renderer-calculation work.

The PR was merged by upstream commit `8578565eb` from branch `feature/render_backed_reorg`. It is a backend ownership reorganization, not a new parallel rendering feature by itself. Its main value for us is preparing mutable backend/state-manager data to stop being process-global before later DX11 command-list work needs multiple backends or deferred contexts.

## Commit Series

| Commit | Upstream change |
| --- | --- |
| `2aef9235a` | Quad index buffer moved out of `CBackend` |
| `e587e499d` | Dynamic geometry streams moved out of `CBackend` |
| `78e38bcff` | `StateManager` is not global anymore |
| `cf66985ab` | `SSManager` is not global anymore |
| `5e5b6e5ee` | `SRVSManager` is not global anymore |
| `a7397c3d8` | DX11 state-object caches are not global anymore |

## What Upstream Actually Does

Upstream splits backend state into two categories:

- Renderer-owned device resources:
  - `QuadIB`
  - `old_QuadIB`
  - dynamic `Vertex` stream
  - dynamic `Index` stream
- Backend-owned mutable GPU state caches:
  - `StateManager`
  - `SSManager`
  - `SRVSManager`
  - `RSManager`
  - `DSSManager`
  - `BSManager`

The first category is moved from `CBackend` into upstream `D3DXRenderBase`. The second category is moved from file-scope globals into `CBackend` and accessed as `RCache.StateManager`, `RCache.SSManager`, and so on.

Upstream also moves state-cache destruction from `CHW::DestroyDevice()` to `CBackend::OnDeviceDestroy()`, so backend-owned state is released with the backend lifetime instead of the hardware wrapper lifetime.

## Do We Need It?

Yes, but not as a blind 1:1 port.

The important part for Monolith is removing global DX10/DX11 state managers and state-object caches. PR #1317 left CPU graph contexts separate from GPU command contexts, and this PR is one of the prerequisites for eventually giving each R4 deferred backend its own mutable state tracking. Global `StateManager`, `SSManager`, and `SRVSManager` would be unsafe once more than one backend records commands.

The stream and quad-IB move is less directly applicable as a literal port because this repo does not have upstream `D3DXRenderBase.h/.cpp`. We use `dxRenderDeviceRender` as the local render-device owner for these shared device resources.

## Local Architecture Notes

- Monolith has no `src/Layers/xrRender/D3DXRenderBase.h`, so upstream's target owner does not exist here.
- The state manager code is shared through `src/Layers/xrRenderDX10/StateManager/*` and is used by R3/DX10-style code and R4/DX11 code.
- `R_Backend.h` owns mutable backend state such as constants, bound textures, transforms, and render targets.
- `dxRenderDeviceRender` owns the shared dynamic geometry streams and quad index buffer, matching the upstream intent of keeping these device resources out of `CBackend`.
- `R_Backend_Runtime.cpp` and `dx10R_Backend_Runtime.h` still access file-scope `StateManager`, `SSManager`, and `SRVSManager`.
- `dx10State.cpp` and `dx10StateManager.cpp` still access file-scope `RSManager`, `DSSManager`, and `BSManager`.
- R4-specific render-target code has direct `StateManager` and `SSManager` references that must move to `RCache.*`.

## Required Adaptations

- Use the existing `CBackend` as the first ownership target for state managers and caches.
- Keep the state-manager classes named `dx10*` for now; renaming them is unrelated churn and not required for this PR.
- Guard manager members with `#if defined(USE_DX10) || defined(USE_DX11)` where they are used by both R3 and R4.
- Guard DX11-only calls, such as hull/domain/compute resource handling, with the existing `USE_DX11` blocks.
- Do not introduce deferred contexts or command lists in this PR.
- Do not force R1/DX9 through the new state-manager path.
- Use `dxRenderDeviceRender` as the local equivalent owner for upstream `D3DXRenderBase` resources (`Vertex`, `Index`, and `QuadIB`).

## Implementation Stages

### 1. Baseline Audit

Upstream commits: all

- Record all current global references:
  - `StateManager`
  - `SSManager`
  - `SRVSManager`
  - `RSManager`
  - `DSSManager`
  - `BSManager`
- Split references into:
  - backend runtime paths,
  - texture binding paths,
  - state creation/application paths,
  - render-target helper paths,
  - console/device option paths,
  - hardware destruction paths.
- Confirm whether R2, R3, and R4 project files compile the same state-manager sources.

Primary files:

- `src/Layers/xrRender/R_Backend.h`
- `src/Layers/xrRender/R_Backend.cpp`
- `src/Layers/xrRender/R_Backend_Runtime.cpp`
- `src/Layers/xrRenderDX10/dx10R_Backend_Runtime.h`
- `src/Layers/xrRenderDX10/StateManager/*`
- `src/Layers/xrRenderDX10/dx10SH_Texture.cpp`
- `src/Layers/xrRenderDX10/dx10HW.cpp`
- `src/Layers/xrRenderPC_R4/*`

### 2. Backend-Owned State Manager Instances

Upstream commits: `78e38bcff`, `cf66985ab`, `5e5b6e5ee`

- Add state-manager members to `CBackend`:
  - `dx10StateManager StateManager`
  - `dx10SamplerStateCache SSManager`
  - `dx10ShaderResourceStateCache SRVSManager`
- Include the required state-manager headers from `R_Backend.h` inside the DX10/DX11 guard.
- Remove file-scope global definitions from:
  - `dx10StateManager.cpp`
  - `dx10SamplerStateCache.cpp`
  - `dx10ShaderResourceStateCache.cpp`
- Remove matching `extern` declarations from their headers.
- Replace direct uses with `RCache.StateManager`, `RCache.SSManager`, and `RCache.SRVSManager`.

Important call sites:

- `dx10R_Backend_Runtime.h`
- `R_Backend_Runtime.cpp`
- `dx10State.cpp`
- `dx10SH_Texture.cpp`
- `xrRender_console.cpp`
- `dxRenderDeviceRender.cpp`
- `dxUIRender.cpp`
- R4 render-target files that call `StateManager.SetSampleMask`, `SetStencilRef`, and similar methods.

### 3. Backend-Owned State Object Caches

Upstream commit: `a7397c3d8`

- Add cache members to `CBackend`:
  - `dx10StateCache<ID3DRasterizerState, D3D_RASTERIZER_DESC> RSManager`
  - `dx10StateCache<ID3DDepthStencilState, D3D_DEPTH_STENCIL_DESC> DSSManager`
  - `dx10StateCache<ID3DBlendState, D3D_BLEND_DESC> BSManager`
- Remove file-scope global definitions from `dx10StateCache.cpp`.
- Remove matching `extern` declarations from `dx10StateCache.h`.
- Replace cache lookups with `RCache.RSManager`, `RCache.DSSManager`, and `RCache.BSManager`.

Primary files:

- `src/Layers/xrRenderDX10/StateManager/dx10State.cpp`
- `src/Layers/xrRenderDX10/StateManager/dx10StateManager.cpp`
- `src/Layers/xrRenderDX10/StateManager/dx10StateCache.cpp`
- `src/Layers/xrRenderDX10/StateManager/dx10StateCache.h`

### 4. Lifetime Move

Upstream commit: `a7397c3d8`

- Move state-manager cleanup from `CHW::DestroyDevice()` into `CBackend::OnDeviceDestroy()`.
- Keep hardware wrapper shutdown focused on swap chain/device ownership.
- Ensure backend destruction clears:
  - `StateManager.Reset()`
  - `RSManager.ClearStateArray()`
  - `DSSManager.ClearStateArray()`
  - `BSManager.ClearStateArray()`
  - `SSManager.ClearStateArray()`
  - `SRVSManager.ResetDeviceState()` if needed by local lifetime rules.
- Preserve existing `Invalidate()` behavior on device creation and frame begin.

Primary files:

- `src/Layers/xrRender/R_Backend.cpp`
- `src/Layers/xrRender/R_Backend_Runtime.cpp`
- `src/Layers/xrRenderDX10/dx10HW.cpp`

### 5. Quad IB and Dynamic Streams Move

Upstream commits: `2aef9235a`, `e587e499d`

Local owner: `dxRenderDeviceRender`, used as Monolith's equivalent of upstream `D3DXRenderBase` for shared render-device resources.

- Add renderer-owned fields to `dxRenderDeviceRender`:
  - `_VertexStream Vertex`
  - `_IndexStream Index`
  - `ID3DIndexBuffer* QuadIB`
  - `ID3DIndexBuffer* old_QuadIB`
- Move `CreateQuadIB()`, `RestoreQuadIBData()`, and stream create/destroy ownership out of `CBackend`.
- Keep `CBackend::OnDeviceCreate()` focused on debug draw initialization and cache invalidation.
- Keep `CBackend::OnDeviceDestroy()` focused on debug draw and backend-owned state-manager cleanup.
- Replace `RCache.Vertex`, `RCache.Index`, and `RCache.QuadIB` at geometry creation and lock sites with `dxRenderDeviceRender::Instance().*`.
- Update `ResourceManager_Reset.cpp` to reset and patch geometries against the `dxRenderDeviceRender` owner.
- Update `r_restore_quad_ib_data` to call `dxRenderDeviceRender::Instance().RestoreQuadIBData()`.

Status: implemented in this port.

### 6. Verification Checklist

Status: completed. The user confirmed the project compiles and the rendered image is stable.

- `rg` finds no unqualified global references to:
  - `StateManager`
  - `SSManager`
  - `SRVSManager`
  - `RSManager`
  - `DSSManager`
  - `BSManager`
- All intended uses are `RCache.*` or class-member declarations.
- R1/DX9 code remains unaffected.
- R3/R4 state application still resets on frame begin and device destroy.
- Texture binding still routes through `RCache.SRVSManager`.
- Console anisotropy and mip bias updates route through `RCache.SSManager`.
- R4 MSAA/sample-mask paths route through `RCache.StateManager`.
- No command-list or deferred-context functionality is introduced here.
- Renderer-layer active code contains no remaining `RCache.Vertex`, `RCache.Index`, `RCache.QuadIB`, or backend `CreateQuadIB`/`RestoreQuadIBData` ownership references. Legacy `xrEngine` helper sources still keep their existing `RCache.*` spelling so they do not include the concrete renderer device header from engine/game projects.

PR #1321 port status: complete.

## Risk Notes

- This PR changes ownership and lifetime of D3D state objects. The most likely failures are stale weak state pointers after device reset, missing resets after `ClearState()`, and forgotten unqualified globals in R4-specific files.
- `dx10State` stores weak references returned by the state caches. Cache clearing must happen only when all state objects are being invalidated or destroyed.
- If we later create multiple `CBackend` instances, immutable state-cache lookup and creation may still need synchronization or per-backend isolation. This PR only removes the file-scope singleton bottleneck.
- Dynamic stream locking still writes to shared buffers. This PR only moves ownership out of `CBackend`; it does not make stream allocation command-list safe by itself.
