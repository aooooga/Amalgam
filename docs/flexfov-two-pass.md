# FlexFOV performance follow-up

The current lens and mesh helpers live in `FlexProjection.h` and `FlexMesh.h`. The historical two-pass notes below describe the previous implementation.

## What changed

- Triangles keep their planned camera and indices. Only changed face bases regenerate UVs. A face whose planned bounds escape coverage must refresh before presentation. The planner declines uncovered triangles.
- Near 240° the two wide cameras trade some edge margin for vertical coverage. From 235° to 250° the cube fallback uses ±76° sides, retaining the other directions when needed. Polar faces serving at most 2% of the image can start at half dimensions and retain full size after growing.
- Panini compression is constrained to its monotone branch. The radial lens caps corner radius and magnification. The transition start and end are limited to 175° and 340°. The debug display shows effective horizontal reach. The numerical inverse starts on the visible branch.
- The composite is assembled in a separate full-resolution color target. A failed bind, missing bucket, or partial submission leaves it unpublished. With scene skipping enabled, the main scene hook submits the complete target before skipping scene work. HUD paint reapplies it after post-processing. A failed scene submission invalidates the stage for that view. The engine blit has no return status, so submission cannot confirm GPU execution.
- Reload retires resources using distinct render frames even while disabled. Eight frames batch cleanup. Cleanup requests queue execution, locks the material system and flushes an immediate context before destroying meshes and releasing dependencies. Missing or still-queued contexts defer disposal, including at shutdown where pending resources may remain allocated. Verify engine queue semantics, device reset, color fidelity and the extra target and blit costs in a live renderer.

## Verification on 2026-12-14

Run `python tools/tests/flexfov_math.py` in an x64 VS developer shell. The suite compiles the shared headers plus extracted production functions against engine stubs. It exercises 4,905 plans and tight meshes, 573,885 projection checks and the original 51,000 round trips. It also checks partial allocation, retirement on reload versus shutdown, polar growth, mesh chunking and scheduling. The original grid's maximum error was 0.001488 px at 1920 width.

| FOV | Previously demanded | Now demanded |
|---|---:|---:|
| 240° | 3 | 2 |
| 245° | 5 | 3 |
| 250° | 5 | 3 |

Counts are for 16:9, strength 1, default transition and stereo off. Staggering determines actual renders per frame.

In an isolated paired C++ benchmark on an i7-8700, visible-point projection took 997 → 370 ns at 140°, 1,614 → 718 ns at 200° and 1,612 → 694 ns at 240°. These are median times over 13 batches of 4,096 identical rays per implementation. Visible classifications agreed. Offscreen solver success changed on 132 and 152 of 4,096 sphere samples at 200° and 240° respectively. Check offscreen direction continuity in the renderer. No live FPS, memory or synchronization guarantee follows from these CPU tests.

## Runtime checklist

Compare matched camera paths and settings on the old and new builds. Record frame-time percentiles and actual capture counts during idle, turn, translation and pitch sweeps. Check viewmodel suppression, HUD availability, viewport transitions, zoom, 360° seams, partial bounds, material reload, repeated resize and device reset. Inspect the first frame after an interrupted presentation. Use current build IDs when comparing profiles.

---

# Flex-FOV implementation and follow-up

The changes preserve the pre-existing worktree edits and implement the review in two passes. No commit or deployment is performed.

## Pass one: correctness

- `PrepareProjection` runs before capture. It builds the shared ray grid, ideal face demand, screen-area estimates, and capture bounds independently of available targets. A size rebuild followed by wider FOV can therefore request previously uncaptured faces.
- Coverage checks transform the needed rectangle into each capture's frame even when its local frustum shape did not change. Testing the original rectangle corners avoids the extra conservatism of wrapping it in another symmetric pyramid.
- A successful capture is required before stamping a face valid. Missing demanded resources prevent replacement of the main scene. Allocation retries retain healthy targets and are throttled after failure.
- Overlay routing follows `m_bPaintedComposite`, reset at the start of rendering, instead of the enabled option. A normal-view fallback uses normal overlay projection.
- Mixed projections use a bounded ray-space inverse solve with line search, seeded by analytic projection. Pure modes retain analytic paths. Projection constants are cached across overlay calls. Non-finite planning rays cause normal-view fallback.
- Resize debounce tracks the requested dimensions, rig and mipmap mode. Changing the request restarts the debounce; captures are skipped while the normal view is presented.

## Pass two: performance and resource handling

- Composite vertices are shared within each face. Static and dynamic meshes use separate vertex/index counts. Dynamic chunks remap shared indices and respect both device limits; faces fitting a single lock bypass staging entirely.
- Targets are created lazily for demanded faces. Missing peripheral targets are retried without rebuilding healthy targets.
- Optional captures are ranked by elapsed time, estimated screen area, and an exponential moving average of measured CPU submission cost. Existing frame interval/count settings remain applicable.
- `Peripheral budget (ms)` defaults to zero (no time limit). When staggering is enabled, it limits estimated optional peripheral work. Mandatory refreshes consume this allowance but may exceed it. Disabling staggering refreshes every demanded face.
- Missing coverage, invalid captures, captures at least 100 ms old, or camera travel of at least 32 world units require refreshes. These are conservative heuristics, not depth-aware translation reprojection. Frame-age limits still apply.
- Glow allocation occurs once before face rendering rather than inside each face. Its targets/materials receive unique generation names, allocation failures are checked, and retirement goes through the same list as face resources.

## Deferred work

| Item | Reason and prerequisite |
|---|---|
| GPU reprojection shader | Needs an engine-compatible shader/material implementation, device reset handling and live validation of render-state ownership. Indexed CPU meshes provide an incremental improvement without introducing that integration. |
| Shared engine scene preparation | Each capture still invokes `RenderView`. Safely sharing bone work, visibility inputs and entity preparation requires identifying view-independent engine work; per-view culling and translucent sorting must remain distinct. Existing feature caches should be measured before adding another layer. |
| Completion-based retirement | The SDK wrapper forward-declares `ICallQueue`; no verified completion callback/fence contract is available here. The existing eight-capture-frame retirement heuristic remains and must not be treated as a proof of queue completion. Shared glow retirement mitigates immediate teardown but does not solve this remaining lifetime risk. |
| Resource pooling and independent face sizes | Reuse should follow verified completion tracking. Per-face sizes also require changing capture, debug, and glow consumers of the shared face dimensions and validating filtering/seams. Lazy allocation is implemented now. |
| Inverse-projection acceleration | The bounded mixed-mode solve adds CPU work compared with the incorrect coordinate blend. If live W2S profiling makes this significant, build an inverse lookup/analytic derivative path with the round-trip suite as its accuracy gate. |

## Validation

`python tools/tests/flexfov_math.py` runs in a Visual Studio x64 developer prompt. The harness extracts the production algorithms and uses small engine/config stubs; it does not duplicate the projection or scheduling implementation.

- 51,000 round trips: strength 1, FOV 90/110/140/160/200/240/280/320, five stereo blend values, three aspect ratios, and a screen grid. Maximum observed coordinate error: **0.005207 pixels at 1920 width**, below the 0.25-pixel gate.
- Regression for single-face demand, simulated resize, then wider same-rig demand; unchanged plans retain their generation.
- Simulated peripheral allocation failure, throttled retry, retention of a healthy front target, and lazy allocation.
- Rotation-only coverage escape, wall-time/movement refresh requirements, mandatory budget overrides, and disabled staggering.
- Indexed triangle reconstruction for 64/96 grids with small and large independent vertex/index limits, including a three-vertex/three-index chunk.
- NuGet restore and ReleaseAVX2 compilation.

These checks do not validate injected renderer behavior, queue lifetimes, raster interpolation error, or runtime FPS. Test in game before treating the DLL as performance-validated: sweep FOV/quality, cross rig boundaries, toggle stereo/tight captures, turn rapidly with long peripheral intervals, move/teleport, resize the window, reload materials, and compare ESP alignment and seams. Profile stationary and turning cases separately, including W2S cost and 1% lows.
