# OpenXRay PR #1317 Phase 11 Progress

## Status

Phase 11, **Menu Rendering Separation**, is implemented in the current
working tree.

Upstream reference:

- PR: `OpenXRay/xray-16#1317`
- `4284a1b10` (`Separate menu rendering function`)

## Upstream Scope

The upstream commit separates main-menu rendering from world calculation. It
does not add waits or cleanup for level unload, device reset, renderer
destruction, or the first frame after reset.

The implementation plan was corrected accordingly. Lifecycle barriers are not
part of Phase 11.

## Renderer Interface

`IRender_interface` now exposes `RenderMenu()`. R1, R2, R3, and R4 implement
that entry point.

`CMainMenu::OnRender()` now calls `RenderMenu()` directly and no longer calls
world `Calculate()` or `Render()`.

Save-game screenshot handling remains unchanged: the menu returns before
`RenderMenu()` while `flGameSaveScreenshot` is active.

## Deferred Renderers

R2, R3, and R4 expose their existing dedicated menu renderer through
`RenderMenu()`.

The old fallback inside world `Render()` also calls `RenderMenu()`. This fixes
an unresolved `render_menu()` reference left by the isolated upstream commit
while preserving its intended behavior.

World combine passes no longer call `OnRenderPPUI_PP()`. Menu PP-UI distortion
is submitted only by `RenderMenu()`.

## R1 Adaptation

R1 did not have a dedicated menu helper, so its render target was split along
the same boundaries as upstream:

- `End()` handles only world distortion and world post-processing.
- `phase_distortion()` only binds and clears the distortion target.
- `phase_combine()` performs the final post-process combination.
- `RenderMenu()` renders main PP-UI, menu distortion PP-UI, and the final
  combination without traversing the world.

Monolith's separate static, dynamic, and HUD distortion queues are rendered
and cleared by the world `End()` path.

## Local Behavior Preserved

ReShade remains integrated through `CMainMenu::OnRenderPPUI_main()`.
The redundant direct ReShade call in `CMainMenu::OnRender()` was removed so
the dedicated menu path invokes it once.

Dialogs, fonts, and debug window rectangles still render after `RenderMenu()`
when menu post-processing is disabled. When it is enabled, they remain inside
the PP-UI main pass.

## Verification

- Every `IRender_interface` implementation defines `RenderMenu()`.
- Main-menu rendering no longer starts world calculation.
- PP-UI distortion has one renderer-owned submission path.
- No lifecycle synchronization was added beyond existing calculation discard
  behavior.
- Compilation was intentionally not performed.
