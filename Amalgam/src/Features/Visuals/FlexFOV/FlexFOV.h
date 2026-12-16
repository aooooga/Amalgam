#pragma once
#include "../../../SDK/SDK.h"
#include "../../../SDK/Definitions/Misc/CViewSetup.h"

#include <vector>
#include "FlexProjection.h"
#include "FlexMesh.h"

class IMesh;

// Wide-angle FOV with a pre-capture projection plan, selective scene captures,
// and an indexed nonlinear composite. Overlay projection inverts the same warp.

class CFlexFOV
{
public:
	// View-aligned cube faces (oriented relative to the player's view each frame,
	// so FRONT is centered on the crosshair). Order matches the texture arrays.
	enum EFace
	{
		FACE_FRONT = 0,	// player's view direction
		FACE_BACK,		// directly behind
		FACE_LEFT,		// 90 deg to the left
		FACE_RIGHT,		// 90 deg to the right
		FACE_UP,		// 90 deg up
		FACE_DOWN,		// 90 deg down
		FACE_COUNT
	};

	// Mini-vprof buckets for the FlexFOVDebug overlay: the scene-stage hooks in
	// CViewRender_RenderView.cpp (world / translucent / 3d-skybox, located via
	// their VPROF strings) and the DrawModelExecute hook time themselves into
	// these, attributed to the render context they ran under. "Scene" is the
	// whole ViewDrawScene call, so scene - (world + translucent + sky3d) is the
	// unaccounted remainder; model draws happen *inside* the world / translucent
	// stages, so they're a breakdown of those, not additive.
	enum EProfStage
	{
		PROF_SCENE = 0,		// whole ViewDrawScene call
		PROF_WORLD,			// CSimpleWorldView::Draw (list building + world + opaques)
		PROF_TRANSLUCENT,	// CRendering3dView::DrawTranslucentRenderables
		PROF_SKY3D,			// 3d skybox view
		PROF_MODELS,		// IVModelRender::DrawModelExecute (subset of world/translucent)
		PROF_COUNT
	};
	// Why a frame showed the normal view instead of the composite. The first
	// failure in a frame wins; FinishView latches it for the overlay and menu.
	enum EFallback : unsigned char
	{
		FB_NONE = 0,
		FB_NOT_IN_GAME,	// no local player, materials not loaded
		FB_VIEW,		// not a supported main view (HUD-less, ortho, subrect...)
		FB_ZOOM,		// scoped: the engine's zoomed view is shown instead
		FB_DEBOUNCE,	// rig or target size changing; waiting for it to settle
		FB_PLAN,		// lens plan rejected (domain, coverage or orientation)
		FB_ALLOC,		// render targets could not be allocated
		FB_CAPTURE,		// a demanded camera has no valid capture
		FB_MESH,		// composite UVs fell outside a capture
		FB_STAGE,		// staging target missing or submission incomplete
		FB_VIEWPORT,	// main viewport does not match the staged image
		FB_PAINT,		// staged, but never presented this frame
		FB_COUNT
	};
	enum EProfCtx
	{
		CTX_MAIN = 0,	// the real main pass (full or scene-stripped)
		CTX_FACES,		// FlexFOV face captures
		CTX_AUX,		// camera window / rear view captures
		CTX_COUNT
	};

private:
	// Face RT slots. The cube rig uses all 6; the wide rig (two tall faces yawed
	// left/right, used for fov <= ~245 on widescreen) uses slots 0..1 only.
	ITexture* m_pFaceTextures[FACE_COUNT] = {};
	IMaterial* m_pFaceMaterials[FACE_COUNT] = {};

	bool m_bWideRig = false;        // rig the current textures were built for
	// Lens inputs that select a rig. A wide-rig plan that fails for a key is
	// remembered, and ComputeRig picks the cube for that key instead.
	struct LensKey
	{
		float fov = 0.f, aspect = 0.f, strength = 0.f, lo = 0.f, hi = 0.f;
		bool radial = false, vertical = false;
		bool operator==(const LensKey&) const = default;
	};
	LensKey m_tWideRejected = {};
	bool m_bWideRejected = false;
	LensKey CurrentLensKey(float flAspect) const;
	EFallback m_eFallback = FB_NONE, m_eLastFallback = FB_NONE;
	void Fallback(EFallback e) { if (m_eFallback == FB_NONE) m_eFallback = e; }
	bool m_bFrameReady = false, m_bRecovery = true;
	unsigned m_retireTick = 0;
	int m_lastRetireFrame = -1;
	float m_displayFov = 0.f;
	struct FrameTimes
	{
		float capture, composite, mesh, viewmodel, main, scene;
		bool cheap, skipped;
	} m_lastFrame{};
	bool m_bPlanStaggerFront = false;
	unsigned int m_uPlanGen = 0;
	std::vector<Vec3> m_vPlanRays;
	double m_flMismatchStart = -1.0;
	bool m_bPendingWide = false;
	int m_iPendingW = 0, m_iPendingH = 0;
	FlexProjection::FaceMesh m_mesh[FACE_COUNT];
	std::vector<int> m_vertexMap[FACE_COUNT];
	std::vector<unsigned char> m_mask;
	bool PrepareMesh();
	ITexture* m_stageTexture = nullptr;
	IMaterial* m_stageMaterial = nullptr;
	double m_nextStage = 0;
	bool m_staged = false;
	bool EnsureStage();
	bool PresentStage();
	int m_meshW = 0, m_meshH = 0;
	unsigned m_meshPlan = 0;
	double m_nextBake = 0.0;
	bool PrepareProjection(float flAspect);
	bool m_bPlanValid = false;
	FlexProjection::RayCtx m_tLens;
	// Seed table for overlay projection, rebuilt in slices once a plan has
	// stayed unchanged for LUT_SETTLE_FRAMES (vertical stereo replans while
	// pitching, and a table nobody keeps is wasted work).
	FlexProjection::InverseLut m_tLensLut;
	unsigned m_uLutGen = 0, m_uLutWait = 0;
	static constexpr unsigned LUT_SETTLE_FRAMES = 8;
	static constexpr int LUT_ROWS_PER_FRAME = 4;
	float m_flFaceShare[FACE_COUNT] = {}, m_flFaceCostMs[FACE_COUNT] = {};
	double m_flFaceCapTime[FACE_COUNT] = {};
	Vec3 m_vFaceCapOrigin[FACE_COUNT] = {};
	bool m_bMipmaps = false, m_bPendingMipmaps = false;
	double m_flNextAllocation = 0.0;
	bool EnsureFaces();

	// Mini-vprof accumulators; latched into the public m_*Frame snapshots once
	// per frame by SnapshotProfFrame.
	float m_flProfAccum[PROF_COUNT][CTX_COUNT] = {};
	int m_nProfModelsAccum[CTX_COUNT] = {};
	int m_nFaceModelsAccum[FACE_COUNT] = {}; // PROF_MODELS split per capture face
	int m_nW2SAccum = 0;                     // composite WorldToScreen calls
	float m_flW2SAccumMs = 0.f;              // their inclusive time (debug only)

	// Deferred RT destruction. The queued material system renders on a worker
	// thread 1-2 frames behind the main thread (the crash logs show it faulting
	// inside shaderapidx9 on a vstdlib pool thread), so a texture/material we
	// destroy mid-frame can still be referenced by queued draw commands. On a
	// rig/size rebuild the old faces are therefore RETIRED (kept alive, just
	// unhooked) and only actually destroyed once they are several render frames
	// old and the locked render context is no longer queued.
	struct RetiredFace
	{
		IMaterial* m_pMaterial;
		ITexture* m_pTexture;
		unsigned int m_uFrame;
		size_t m_uBytes = 0; // estimated colour bytes of m_pTexture
	};
	std::vector<RetiredFace> m_vRetired;
	unsigned int m_uCaptureFrame = 0;

	// Stable faces stay on the GPU even when a different camera needs
	// rotation compensation. Invalidate on topology, viewport or UV change.
	IMesh* m_pCompMesh[FACE_COUNT] = {};
	unsigned m_stableFrames[FACE_COUNT] = {};
	static constexpr unsigned int COMP_BAKE_STABLE_FRAMES = 3;

	// Like RetiredFace: the queued render thread can still replay draw commands
	// referencing a static mesh for a couple frames after it went stale, so
	// retired meshes wait out the same safety margin before DestroyStaticMesh.
	struct RetiredMesh
	{
		IMesh* m_pMesh;
		unsigned int m_uFrame;
	};
	std::vector<RetiredMesh> m_vRetiredMeshes;

	// Moves the retained composite meshes onto the retired list and marks the
	// retained generation stale (geometry changed or is going away).
	void RetireCompMeshes(int face = -1);

	// Moves the current face materials/textures onto the retired list (no
	// destruction) so Initialize can build the replacement set.
	void RetireFaces();
	// Destroys retired entries older than the safety margin (all of them when
	// bAll, for the real DLL unload).
	void DrainRetired(bool bAll);
	// Counts distinct render frames for retirement ages. Safe to call more
	// than once per frame.
	void AdvanceRetireTick();

	// Consecutive allocation failures, for exponential retry backoff.
	unsigned m_allocFailures = 0, m_stageFailures = 0;

	bool RenderFace(void* rcx, const CViewSetup& pViewSetup, int iFace, const Vec3& vAngles, float flFovX, float flAspect);

	// Target square face resolution for the current quality slider (screen height
	// * fidelity compensation * quality). Rebuilt when this changes.
	int DesiredFaceSize();

	// Decides the rig (wide vs cube) and face RT dims for the current fov,
	// aspect and quality. Used identically by Initialize / CaptureGlobe /
	// ShouldReplaceView so they always agree.
	void ComputeRig(bool& bWide, int& iW, int& iH);

public:
	// Plans and captures required faces before the original main-view render.
	void CaptureGlobe(void* rcx, const CViewSetup& pViewSetup);

	// True when the composite is active and fully able to render this frame, so
	// the CViewRender_RenderView hook can run the normal main-view render as a
	// cheap pass (the composite covers every pixel anyway).
	bool ShouldReplaceView();
	bool Presenting() const { return m_bFrameReady && m_bPaintedComposite && !m_bDrawing; }
	void BeginView(const CViewSetup& view, int flags);
	void FinishView();
	float DisplayFov(float ordinary) const { return m_bPaintedComposite ? m_displayFov : ordinary; }

	// Arm only the main scene. Leave all render gates intact until the
	// scene hook has submitted a complete replacement to the viewport.
	void StageComposite();
	bool m_replacePending = false;
	bool TryReplaceScene(const CViewSetup& view);
	void BeginCheapMainView();
	void EndCheapMainView();

	// Blits the 6 captured faces as debug thumbnails over the current screen.
	// Called from IEngineVGui_Paint.
	void DrawDebug();

	// Indexed nonlinear composite using the current capture plan.
	// Called from IEngineVGui_Paint.
	void DrawComposite();

	// Draws the viewmodels on top of the composite at their native (unwarped)
	// projection, since the capture faces don't contain them (a 130 deg face
	// would warp them badly) and the composite paints over the main pass's.
	// Called from IEngineVGui_Paint right after DrawComposite.
	void DrawViewmodel();

	// Forward flex-FOV projection: maps a world position to its pixel position in
	// the reprojected composite (the exact inverse of DrawComposite's ScreenToRay).
	// Used by SDK::W2S after the composite has actually painted so ESP / overlays land on top
	// of the warped view and track enemies revealed outside the normal 90 cone.
	// Returns true when the point falls within the on-screen [-1,1] clip bounds.
	// bAlways fills vScreen with a best-effort direction even when off-screen.
	bool WorldToScreen(const Vec3& vWorld, Vec3& vScreen, bool bAlways = false, bool forBounds = false);

	// Pixel distance from screen centre of a ray flAngleDeg off the view axis,
	// measured horizontally through the warp. False when not presenting or the
	// angle is outside the lens, so callers keep their rectilinear formula.
	bool AngleToScreenRadius(float flAngleDeg, float& flRadius);

	// One-line state for the menu: rig, reach, or why the normal view is shown.
	std::string StatusText() const;
	// Set each frame by CVisuals::FOV: zoomed views bypass the composite.
	bool m_bZoomed = false;
	// Whether the next view will be captured through the cameras, so entity
	// collection must not cull against the (narrow) engine view.
	bool WarpsNextView() const { return m_bComposite && !m_bZoomed; }

	void Initialize();
	void Unload(bool finalShutdown);
	void RetireResource(IMaterial* material, ITexture* texture);
	// Drains due retired resources outside a rendered view (menu, loading).
	void ServiceRetired();

	// Disposal telemetry for the debug overlay. A drain is "deferred" when the
	// material system still exposes a queued context after Lock(); after
	// RETIRE_FALLBACK_STREAK consecutive deferrals (or at final shutdown),
	// textures and materials at least RETIRE_FALLBACK_AGE frames old are
	// released on the main thread, the same rule CMaterials uses. Static meshes
	// are only destroyed through a locked, unqueued context.
	struct RetireStats
	{
		unsigned attempts = 0, drained = 0, deferred = 0, fallback = 0, streak = 0;
		unsigned destroyedMeshes = 0, releasedTextures = 0, releasedMaterials = 0;
	} m_retireStats;
	static constexpr unsigned RETIRE_SAFE_AGE = 8;
	static constexpr unsigned RETIRE_FALLBACK_AGE = 16;
	static constexpr unsigned RETIRE_FALLBACK_STREAK = 4;

	// True while we are re-rendering the scene into a face RT. Glow and chams
	// render into the capture. Auxiliary cameras are separate passes.
	bool m_bDrawing = false;

	// True while capturing a non-front cube face with FlexFOVCheapPeriphery on.
	// The DrawModelExecute hook skips cosmetics and distance-culls small
	// entities during these passes, and CaptureGlobe strips per-model detail
	// cvars (eyes/flex/jiggle/LOD) around them.
	bool m_bCheapFace = false;

	bool m_bEligibleView = false;
	int m_targetW[FACE_COUNT] = {}, m_targetH[FACE_COUNT] = {};
	int m_iFaceW = 0, m_iFaceH = 0; // face RT resolution (cube: square, W == H)

	// Frustum of the face currently being captured (valid while m_bDrawing):
	// the face camera's world basis and its symmetric half-tangents, i.e. the
	// exact shape FaceCanSee culls entities against.
	//
	// This used to be a single half-diagonal cone. A cone circumscribing a
	// rectangular frustum is a poor fit for the shapes tight faces produces: a
	// 64x124 deg side face's cone admits 77% more solid angle than the frustum
	// itself, and every entity it wrongly admits costs the chams / glow face
	// passes 2+ model draws each. The per-axis reciprocals below turn the plane
	// test into 3 dots and 2 compares - cheaper than the cone was, since that
	// needed a length, a divide and two square roots per call.
	Vec3 m_vCaptureFwd = {}, m_vCaptureRight = {}, m_vCaptureUp = {};
	float m_flCaptureTanX = 0.f, m_flCaptureTanY = 0.f;
	// 1/sqrt(1+tan^2) per axis: scales the raw plane dot into a true world
	// distance, so the caller's extent is a radius in units.
	float m_flCaptureInvX = 1.f, m_flCaptureInvY = 1.f;

	// True when DrawComposite actually repainted the screen this paint, so
	// DrawViewmodel knows the viewmodels need re-drawing on top.
	bool m_bPaintedComposite = false;

	// Main-view setup latched at the top of the CViewRender_RenderView hook
	// (current frame, since the HUD paint that redraws the viewmodel runs inside
	// that same RenderView call), used to re-render viewmodels after the
	// composite. Deliberately fresher than the composite's face captures: the
	// viewmodel is screen-anchored, so a frame-old setup makes it jitter.
	CViewSetup m_tViewSetup = {};
	bool m_bViewSetupValid = false;

	// True while the cheap (scene-stripped) main-view pass is running, so chams /
	// glow / screen effects can skip work the composite would paint over anyway.
	bool m_bReplacingView = false;

	// Canonical demand computed BEFORE capture, independent of target availability.
	bool m_bFaceNeeded[FACE_COUNT] = { true, true, true, true, true, true };

	// Per-face capture snapshot: the world-space view basis the face was last
	// rendered with, plus its capture frame. With staggering (FlexFOVStagger)
	// peripheral faces refresh by age, coverage and cost instead of every frame; DrawComposite
	// rotates its sampling rays from the current view frame into each face's
	// capture frame, which is exact for camera rotation (no parallax), so stale
	// faces stay world-aligned and only translation/animation lag. Invalid until
	// the face is first captured after a rebuild - the composite must not sample
	// an RT that was never written.
	Vec3 m_vFaceCapFwd[FACE_COUNT] = {};
	Vec3 m_vFaceCapRight[FACE_COUNT] = {};
	Vec3 m_vFaceCapUp[FACE_COUNT] = {};
	unsigned int m_uFaceCapFrame[FACE_COUNT] = {};
	bool m_bFaceCapValid[FACE_COUNT] = {};

	// Tight face frusta: instead of always rendering the full oversized face
	// (130 x 130/145), each capture is narrowed to just the region the composite
	// mesh actually samples off that face (plus a safety margin), re-aiming the
	// face camera at that region's center. The engine then frustum-culls the
	// rest of the world/entities out of the pass - the scene passes are
	// CPU-bound on that work, so this is a direct perf win whenever a face is
	// only partially sampled (side faces at moderate fov, up/down strips, the
	// single wide face below 120 fov, ...).
	//
	// The frustum a face's texture was CAPTURED with, latched alongside the
	// capture basis above: camera basis in the capture view frame's ray space
	// (x = right, y = up, z = -forward) and symmetric half-tangents. All of the
	// composite's containment / assignment / UV math runs against these (not
	// the canonical full faces), so tightened captures keep seams and UVs exact.
	struct FaceFrustum
	{
		Vec3 m_vFwd = {}, m_vRight = {}, m_vUp = {};
		float m_flTanX = 0.f, m_flTanY = 0.f;
	};
	FaceFrustum m_tFaceCapFrustum[FACE_COUNT] = {};
	// Current plan's padded, quantized capture bounds on canonical faces.
	// Computed from ideal triangle assignment before choosing any captures.
	float m_flWantX0[FACE_COUNT] = {}, m_flWantX1[FACE_COUNT] = {};
	float m_flWantY0[FACE_COUNT] = {}, m_flWantY1[FACE_COUNT] = {};
	bool m_bWantValid[FACE_COUNT] = {};
	// The same bounds BEFORE the margin and quantization above - the region the
	// mesh genuinely samples. The margin exists to absorb view rotation and
	// small rect moves between refreshes, so "does this face still need an
	// off-schedule recapture" has to be asked about what is actually sampled,
	// not about the padded rect (which cannot survive any rotation at all,
	// since both sides carry the same padding).
	float m_flNeedX0[FACE_COUNT] = {}, m_flNeedX1[FACE_COUNT] = {};
	float m_flNeedY0[FACE_COUNT] = {}, m_flNeedY1[FACE_COUNT] = {};
	// Forces the pre-capture plan to rebuild even when projection inputs match.
	bool m_bWantDirty = true;

	// Main-thread cost of the last frame's passes, for the FlexFOVDebug overlay
	// (the scene passes are CPU-bound on submission, so main-thread ms is the
	// number that matters). Per-face entries are 0 when the face was skipped.
	float m_flFaceMs[FACE_COUNT] = {};
	float m_flCaptureMs = 0.f;
	float m_flCompositeMs = 0.f;
	int m_nFacesCaptured = 0;

	// Extra overlay instrumentation. m_iCaptureFace names the face currently
	// being rendered (valid while m_bDrawing) so the DrawModelExecute samples
	// can be attributed per face - that's what shows whether stagger / cheap
	// periphery actually removed model draws, and which face is entity-heavy.
	int m_iCaptureFace = -1;
	int m_nFaceModelsFrame[FACE_COUNT] = {}; // model draws per face last frame
	int m_nW2SFrame = 0;         // composite WorldToScreen calls last frame
	float m_flW2SFrameMs = 0.f;  // and their time (debug overlay only)

	// Composite mesh stats: triangles per face bucket, dynamic-mesh chunks
	// drawn, the bucket-rebuild share of the composite cost this frame, and a
	// rebuild counter DrawDebug drains into a rebuilds/sec rate (per-frame
	// rebuilds while staggered are expected; per-frame rebuilds while standing
	// still mean a param is oscillating and the cache never hits).
	int m_nCompTris[FACE_COUNT] = {};
	int m_nCompChunks = 0;
	float m_flMeshBuildMs = 0.f;
	int m_nMeshRebuilds = 0;

	// Accumulate flMs (and a draw count for PROF_MODELS) into the bucket for
	// the currently active render context. Only records while FlexFOVDebug is
	// on - callers gate on that before timing.
	void AddStageMs(int iStage, float flMs, int nCount = 0);
	// Latches the accumulators into the m_*Frame snapshots and clears them.
	// Called once per frame at the top of the CViewRender_RenderView hook, so a
	// snapshot covers exactly one frame: main pass + captures + aux views.
	void SnapshotProfFrame();
	float m_flProfFrame[PROF_COUNT][CTX_COUNT] = {};
	int m_nProfModelsFrame[CTX_COUNT] = {};

	// Timings written by the CViewRender_RenderView / ViewDrawScene hooks:
	// the whole main-pass CALL_ORIGINAL (cheap or full), whether it ran as the
	// scene-stripped replacement, whether the ViewDrawScene hook cut the scene
	// out of it (vs the cvar-only fallback when the signature is missing), the
	// scene (ViewDrawScene) share of a non-replaced main pass, and the
	// post-composite viewmodel redraw.
	float m_flMainPassMs = 0.f;
	bool m_bMainPassCheap = false;
	bool m_bSceneSkipped = false;
	float m_flSceneMs = 0.f;
	float m_flViewmodelMs = 0.f;

	// Whether the face currently being captured (m_bDrawing) can possibly see a
	// point, with slack for the entity's own extent. Shared angular cull for the
	// per-face chams / glow model passes.
	bool FaceCanSee(const Vec3& vOrigin, float flExtent = 100.f);

	// Whether the wide-FOV pipeline is active this frame (needs the globe
	// captured). Set by CVisuals::FOV from the debug/composite toggles for now.
	bool m_bActive = false;

	// Draw the mesh composite (M-ladder) instead of / on top of the tiles.
	bool m_bComposite = false;

	// Per-frame snapshot of the exact projection inputs used to build the
	// composite this frame. WorldToScreen must read the identical values so ESP /
	// overlays stay pixel-aligned with the warp. Eye/angles are latched in
	// CaptureGlobe (from the real view setup); projection inputs in PrepareProjection.
	Vec3 m_vEyeOrigin = {};
	Vec3 m_vViewAngles = {};
	// View basis derived from m_vViewAngles, cached once per frame in CaptureGlobe
	// so WorldToScreen (called hundreds+ times/frame) skips the per-call trig.
	Vec3 m_vViewFwd = { 0, 0, 1 };
	Vec3 m_vViewRight = { 1, 0, 0 };
	Vec3 m_vViewUp = { 0, 0, 1 };
	float m_flFovX = 140.f;
	float m_flAspect = 16.f / 9.f;
	float m_flStrength = 1.f;
	// 0 = base (rectilinear/Panini/Mercator tiers), 1 = pure radial projection
	// (stereographic at strength 1). The full-stereographic toggle pins 1; the
	// vertical-stereographic toggle blends with pitch, scaled by the fov-tier
	// envelope so it fades out as Mercator takes over at high fov.
	float m_flStereoBlend = 0.f;
	// Panini->Mercator transition band (FlexFOVTransition slider), snapshotted
	// alongside the rest so WorldToScreen matches the mesh warp exactly.
	float m_flTierLo = 160.f, m_flTierHi = 300.f;
};

ADD_FEATURE(CFlexFOV, FlexFOV);
