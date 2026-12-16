# FlexFOV three-step plan

15 December 2026 · working tree on `ef2b87c` (`FlexFOV.cpp` SHA-256 `FAF19B62…`)

Full review: [FlexFOV code review and three-step plan](https://claude.ai/artifact/GkfroSfK2asx9hm51p9kS9)

Do these in order. Each step ends with a gate you can check in game before the next one starts.

## Step 1: Prove resource disposal under queued rendering

This is the largest remaining risk. Each resize, quality change, rig switch or material reload retires up to six face targets, the staging target, glow buffers and static meshes. At 4096² each face holds about 64 MiB of colour plus 64 MiB of depth, before mip levels. If disposal never runs, video memory grows on every rebuild.

`DrainRetired` (`FlexFOV.cpp:1954`) calls `ExecuteQueued`, takes the material-system lock, and gives up while `GetRenderContext()->GetCallQueue()` is non-null. With `mat_queue_mode 2`, the main-thread context is normally the queued one. If `Lock()` does not swap in the hardware context, disposal is deferred forever, including at final unload. If it does swap it in, the destroy runs from the main thread while the render thread may still replay earlier frames. Then the 8-frame age is the only protection. `docs/flexfov-two-pass.md` already says this is unverified.

1. Add counters to the debug overlay: retired textures and materials, retired meshes, estimated retired bytes, and drain attempts versus successful drains. Today only `m_vRetired.size()` is shown; meshes and bytes are not.
2. Run 20 window resizes and 20 `ReloadMaterials` cycles with `mat_queue_mode 2` and then `0`. Record whether the counters return to zero and whether VRAM (from a GPU tool) returns to baseline.
3. If disposal never runs in queued mode, queue the release onto the render thread instead. Push a call through the context's `ICallQueue` so it runs after the queued frames that used the resource. Otherwise, add a known sync point: drain on level shutdown and on the material system's release/restore callbacks. Keep the 8-frame age as a backstop, not as the guarantee.
4. Count failed allocations per generation and back off exponentially. Today `EnsureFaces` retries every 0.4 s forever, and each retry can retire a partial set.

**Gate:** with queued rendering on, the retired counters reach 0 within 16 frames of each rebuild. Video memory stays flat over 40 rebuild cycles, with no crash.

**Status (15 Dec 2026): code done; in-game gate not yet run.**

- Debug overlay shows two new lines. `retired N tex, N mat, N mesh (~MiB color), oldest N f` lists what is still waiting. `drains ok / deferred / fallback of attempts`, `freed …`, `alloc fails faces/stage` show how disposal went.
- `DrainRetired` still prefers the locked, unqueued context. After 4 consecutive deferrals, or at final unload, it releases textures and materials at least 16 frames old on the main thread. That is the rule `CMaterials::Remove` already uses. Static meshes, about 0.3 MiB each, are destroyed only through a locked context. If that never succeeds, the overlay's mesh count shows it.
- `ServiceRetired` runs from the UI paint pass outside a map, so retired targets no longer wait for the next level.
- `EnsureFaces` and `EnsureStage` back off after failures: 0.4, 0.8, 1.6 … up to 8 s. The counters reset on success and on rebuild.
- Harness: new tests cover fallback after a deferral streak, meshes waiting for a locked drain, shutdown under a queue, byte estimates and the backoff curve. All suites pass.

Run the gate in game. Check that `ok` rises, or that `fallback` does when `deferred` climbs. Retired counts should return to 0 after resizes and `mat_queue_mode` switches, and VRAM should stay flat.

## Step 2: Make the composite honour what the player expects to see

These are confirmed in code and small to fix.

1. **Zoom.** `CaptureGlobe` always uses `CurrentFov()`, so a sniper scope (main view at 20°) is covered by a 140°+ composite. With *Skip main view* on, the zoomed scene is never drawn at all. While zoomed (`TF_COND_ZOOMED`, or the view fov below the lens's base fov), skip the composite and present the engine view, or drive the lens from `view.fov`. Either way, `DisplayFov` and W2S must follow the same choice.
2. **Aimbot FOV circle.** `Aimbot.cpp:94` converts aim FOV to pixels with the rectilinear `tan` formula and `G::FOV`, the capped engine fov. Under the composite the circle is the wrong size. While `Presenting()`, take the radius from `ForwardProject` of a ray at the aim angle. Audit any other direct `G::FOV` or `m_mWorldToProjection` users the same way.
3. **Wide-rig plan failure.** `UseWideRig` checks only 64 border samples. If an interior triangle is uncovered, `PrepareProjection` rejects the whole plan. Nothing then switches to the cube rig, so that setting shows the normal view permanently. On plan failure in the wide rig, remember the failing lens key and rebuild as cube.
4. **Fallback reasons.** Replace the single overlay line "resize, coverage or resource fallback" with one reason code per frame: debounce, plan rejected, allocation, coverage, mesh UV, stage incomplete, viewport mismatch, zoom or recovery. Show the active rig, the effective reach (`m_displayFov`) and the reason in the menu, not only in the debug overlay.
5. **Lens orientation check.** The planner rejects non-finite and short rays but not mirrored or folded ones. Add a cheap monotonicity check on the plan's centre row and column: `x` must increase with screen x, and `y` with screen y. Add the same check to the harness.

**Gate:** scoping in shows the normal zoomed view, and the FOV circle matches the warped image at 140°, 200° and 300°. The radial 360° setting either presents or shows a named reason.

**Status (15 Dec 2026): code done; in-game gate not yet run.**

- Zoom: `CVisuals::FOV` sets `m_bZoomed` from `TF_COND_ZOOMED`. `CaptureGlobe` then skips the composite (reason `zoomed`), so the engine's zoomed view, normal W2S and `DisplayFov` all apply.
- Aimbot circle: `CFlexFOV::AngleToScreenRadius` projects the aim angle through the lens while presenting. `Aimbot::Draw` keeps the old formula otherwise. No other code used `G::FOV` or `m_mWorldToProjection` directly.
- Wide-rig failure: a failed wide plan stores its lens key, and `ComputeRig` picks the cube for that key.
- Fallback reasons: `EFallback` records the first failing stage each frame. The menu's Flex FOV section and the debug overlay show `StatusText()`, which is the rig and reach, or the reason.
- Orientation: the planner rejects a lens whose view angle does not strictly increase along the centre row and column, with the step wrapped so the 360° seam stays valid. All 4,905 harness plans still pass.

## Step 3: Measure live cost, then make overlay projection closed-form

At the default 140° with the default 160–300° transition, the lens is a normalised blend of rectilinear and Panini. Each W2S call runs `ForwardProject`'s Gauss–Newton solve: up to 12 iterations of 5 lens evaluations, plus line-search retries. ESP, bounds and arrows call it hundreds of times a frame, and nobody has measured the live total.

1. Record a baseline with Auto vprof and the process tracker on matched camera paths: idle, turning, strafing and a pitch sweep. Record frame-time p50 and p99, camera renders per frame, W2S calls and time per frame, and composite and mesh-build time.
2. If W2S exceeds about 0.3 ms per frame, change which direction is iterative. The mesh needs screen-to-ray once per plan change (≤ 9,409 cached rays). Overlays need ray-to-screen hundreds of times a frame. Define the mixed tiers by blending the forward projections, so W2S becomes closed-form, and solve the inverse only while building the cached plan. This changes the image slightly, so compare screenshots. The lighter alternative is a small direction lookup table that seeds 1–2 Newton steps.
3. Only then pick the next capture-side lever from the vprof data. The likely candidates are dropping redundant scene-cvar writes in the cheap main pass, shrinking per-face size classes, or sharing view-independent scene preparation.

**Gate:** W2S keeps the 0.25 px round-trip limit, and its per-frame time drops by at least half at 140°. Each later perf change is accepted only on a measured p99 improvement.

**Status (15 Dec 2026): code done, offline gate met; live baseline not yet run.**

- Measurement: the debug overlay shows W2S time per frame, ns per call, the call count, and the seed-table state. The live baseline (item 1) still needs a game session.
- Solver: `ForwardProject` is split into `AnalyticSeed` and `RefineProjection`. The refinement reuses the line-search ray as the next iterate, uses forward differences, and stops at a 3e-6 rad residual. The lens is unchanged.
- Seed table (item 2's lighter option): `FlexProjection::InverseLut` is a 48×48 octahedral grid of screen positions. Each node is solved once per lens, by continuation from its solved neighbour, and the analytic seed is tried again where that fails. The table is built in slices: 8 frames after a plan change it starts, then 4 rows a frame. Until it is complete, W2S uses the analytic seed as before. A seeded solve counts only if it converges on screen; otherwise W2S falls back to the analytic path. Visibility therefore never depends on the table.
- Paired benchmark (MSVC /O2 AVX2, 4,096 points, best of 9), in ns per call for visible points:

| FOV, stereo | Original | Faster solver | With seed table |
|---|---:|---:|---:|
| 140°, 0 | 356 | 217 | 152 |
| 200°, 0 | 690 | 440 | 232 |
| 240°, 0 | 699 | 444 | 235 |
| 300°, 0.5 | 969 | 575 | 268 |

  That is a 57% cut at 140°, which meets the "half" gate. Off-screen points cost more with the table at 140° (500 → 650 ns over the whole sphere): a seed that misses goes to the analytic fallback. Most overlay calls are for on-screen targets. A full table build costs 1.4–3.8 ms, which is why it is spread over frames.
- Harness: 2,594,592 domain checks (with and without the table), 102,000 round trips (worst 0.0054 px), 4,905 plans. All pass. A seeded and a plain solve of the same visible direction agree within 0.25 px; in practice they differ by at most 0.004 px.
- Not done: the forward-blend lens (closed-form W2S). It changes the image and needs a screenshot comparison in game. Broyden updates were tried and rejected: they changed off-screen success on up to 108 of 4,096 samples.


## Code-only frame-rate changes

Done without in-game testing. Each preserves behaviour.

- Overlay solver and seed table, above: about 0.2 µs saved per W2S call at 140°, and about 0.45–0.7 µs from 200° up.
- Cheap-camera cvars (`r_eyes`, `r_lod`, `r_3dsky` and others) are set once before the first peripheral camera and restored once after the last, not around every camera. The front camera is always captured first and is the only full-quality one, so each pass sees the same values as before.
- While zoomed, Chams and Glow cull to the screen again (`WarpsNextView()`). Before, enabling the composite turned culling off even while it was bypassed, which drew off-screen models.
- `DrawViewmodel` caches its hook lookup instead of a string-map lookup every frame.

Candidates that need a visual check in game, roughly by expected gain:

1. **Camera count.** This is still the dominant cost. Turning cheap periphery on and raising the periphery interval to 2 trade edge freshness for whole scene renders.
2. **Mip generation.** Above 0.6 quality every camera write regenerates a full mip chain on the GPU. The front camera is magnified at moderate FOV, so it may not need mips. Check for edge aliasing.
3. **Second stage draw on the skip path.** The paint hook draws the staging target again after `TryReplaceScene` already drew it, and post-processing is skipped on that path anyway. Dropping it saves a full-screen draw and may restore engine screen fades. Check that nothing else draws between the two.
4. **Cheap-pass cvars.** `BeginCheapMainView` still writes 11 render cvars twice per frame although the scene is skipped. That is small, but it also changes global state during paint.
5. **W2S memo.** ESP and `IsOnScreen` may project the same points twice per frame. Measure the hit rate with the new per-call counters before adding a cache.
