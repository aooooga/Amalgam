#include "FlexFOV.h"

#include "../Materials/Materials.h"
#include "../../Spectate/Spectate.h"
#include "../Glow/Glow.h"
#include "../CameraWindow/CameraWindow.h"
#include "../RearView/RearView.h"
#include "../../../SDK/Definitions/Main/IMesh.h"

#include <cmath>
#include <algorithm>
#include <format>
#include <vector>

// Face fov. Originally 95 (just enough overlap to hide seams); widened to 130
// because the frame cost is CPU-bound on the NUMBER of scene passes, not their
// resolution (lowering face resolution to 0.35x changed nothing in testing).
// At 130 the front face alone contains everything up to ~115 total fov (ONE
// scene pass), and front+left+right cover ~250 fov (three passes) - the
// composite's triangle assignment prefers the fewest faces and CaptureGlobe
// skips unsampled ones. The wider frustum costs center resolution, which
// DesiredFaceSize compensates by scaling the face RTs up (GPU fill is free per
// the same test). Stitching invariant: d = 0.5/tan(FLEXFOV_FACE_FOV/2)
// everywhere, no UV clamp - fully parametric in this constant.
static constexpr float FLEXFOV_FACE_FOV = 130.f;

// Reference fidelity: a 95deg face at size == screen height (the original
// tuning, confirmed sharp). DesiredFaceSize keeps center pixels-per-radian
// equal to that reference for any FLEXFOV_FACE_FOV.
static constexpr float FLEXFOV_REF_FACE_FOV = 95.f;

// Wide rig: two 130(h) x 145(v) faces yawed +-WideYawDeg around the view up
// axis (a single centered face when the yaw is 0, i.e. fov <= 120). Two passes
// instead of the cube's three in the 130-245 range; the extra vertical fov is
// what lets one face row cover the screen corners that forced the cube's
// up/down faces at high fov.
static constexpr float FLEXFOV_WIDE_FOV_V = 145.f;

using namespace FlexProjection;

// Tight face frusta (see FaceFrustum in the header). MARGIN is added around
// the sampled region on every side before capturing: it's what keeps a stale
// (staggered) face's content valid while the camera rotates between refreshes
// - fresh captures already share the current eye and view. 8 deg covers ~300 deg/s flicks over the couple-frame windows the
// stagger schedule allows. QUANT snaps the rect's sides outward to a coarse
// angular grid so the capture frustum is stable frame-to-frame (a jittering
// frustum would force a recapture + mesh rebuild every frame).
static constexpr float FLEXFOV_TIGHT_MARGIN_DEG = 8.f;
static constexpr float FLEXFOV_TIGHT_QUANT_DEG = 4.f;

static float CurrentFov()
{
	float flFovX = Vars::Visuals::UI::FieldOfView.Value;
	if (!std::isfinite(flFovX) || flFovX <= 0.f)
		flFovX = 140.f;
	return std::clamp(flFovX, 90.f, 360.f);
}

// Reserve five degrees at the outer edge. At the end of the wide
// range, trade up to two degrees for better top/bottom seam coverage.
static float WideYawDeg(float flFovX)
{
	const float reserve = std::clamp((flFovX - 232.f) * 0.25f, 0.f, 2.f);
	return std::max(0.f, flFovX * 0.5f - 60.f - reserve);
}

static void TransitionBand(float& flLo, float& flHi)
{
	flLo = std::clamp(Vars::Visuals::UI::FlexFOVTransition.Value.Min, 90.f, 175.f);
	flHi = std::clamp(Vars::Visuals::UI::FlexFOVTransition.Value.Max, flLo, 340.f);
}

// Radial-projection blend factor for the current frame: 1 with the full-
// stereographic toggle (pure radial, tiers bypassed), otherwise (vertical-
// stereographic toggle) a smoothstep of |pitch|/90 scaled by the fov-tier
// envelope - Panini/Mercator hold when looking at the horizon, the radial
// projection takes over toward straight up/down, and the whole effect fades
// out as Mercator takes over at high fov (the original flex-fov hybrid
// behavior, which never reaches pure stereographic above the transition
// start) - else 0.
static float CurrentStereoBlend(float flPitchDeg, float flFovX)
{
	if (Vars::Visuals::UI::FlexFOVStereographic.Value)
		return 1.f;
	if (!Vars::Visuals::UI::FlexFOVVertStereo.Value)
		return 0.f;
	float flLo, flHi;
	TransitionBand(flLo, flHi);
	const float t = std::clamp(std::fabs(flPitchDeg) / 90.f, 0.f, 1.f);
	return t * t * (3.f - 2.f * t) * HybridWeight(flFovX, flLo, flHi);
}

// Worst-case blend the current toggles can reach at this fov, for rig selection:
// the rig must stay stable while the player pitches (a rig switch tears down /
// rebuilds the RTs), so it is picked for the extreme of the enabled mode, not
// the frame value.
static float MaxStereoBlend(float flFovX)
{
	if (Vars::Visuals::UI::FlexFOVStereographic.Value)
		return 1.f;
	if (!Vars::Visuals::UI::FlexFOVVertStereo.Value)
		return 0.f;
	float flLo, flHi;
	TransitionBand(flLo, flHi);
	return HybridWeight(flFovX, flLo, flHi);
}

// The wide rig covers up to 2*(yaw+65) = 260 horizontally (capped 245 for
// margin), but the screen corners also need vertical room: at a face's edge
// its vertical reach shrinks to atan(tan(72.5)*cos(65)) ~ 57.5deg of latitude,
// and the corner latitude of a Mercator view is atan(sinh((fov/2 rad)/aspect)).
// That works out to roughly fov <= aspect*141deg (16:9 -> ~250). Narrower
// aspects (4:3) fall back to the cube rig earlier.
//
// The transition band and the stereo toggles both reshape where the border rays
// actually land, so past the coarse gate the whole screen border is walked
// through the real inverse projection. The blended ray is affine in the stereo
// blend and a face frustum is a convex cone, so checking the blend endpoints
// (0 and the worst case the mode can reach at this fov) covers every pitch.
// This keeps the cheaper 2-face rig for as long as it actually works instead of
// pessimistically jumping to the cube.
static bool UseWideRig(float flFovX, float flAspect)
{
	if (flFovX > std::min(245.f, flAspect * 141.f))
		return false;

	float flLo, flHi;
	TransitionBand(flLo, flHi);
	const float flStrength = std::clamp(Vars::Visuals::UI::FlexFOVStrength.Value, 0.f, 2.f);
	const float flMaxStereo = MaxStereoBlend(flFovX);
	const bool radialOnly = Vars::Visuals::UI::FlexFOVStereographic.Value;
	static bool wasRadialOnly = false;

	// Cache the border walk until a lens or aspect input changes.
	static bool s_bResult = false;
	static float s_flFov = -1.f, s_flAspect = -1.f, s_flStrength = -1.f;
	static float s_flLo = -1.f, s_flHi = -1.f, s_flMaxStereo = -1.f;
	if (flFovX == s_flFov && flAspect == s_flAspect && flStrength == s_flStrength
		&& flLo == s_flLo && flHi == s_flHi && flMaxStereo == s_flMaxStereo && radialOnly == wasRadialOnly)
		return s_bResult;
	s_flFov = flFovX; s_flAspect = flAspect; s_flStrength = flStrength;
	s_flLo = flLo; s_flHi = flHi; s_flMaxStereo = flMaxStereo; wasRadialOnly = radialOnly;
	s_bResult = false;

	const float flYaw = WideYawDeg(flFovX) * FLEXFOV_DEG2RAD;
	const float s = std::sin(flYaw), c = std::cos(flYaw);
	// Same containment test DrawComposite uses, slightly tighter margin (0.97 vs
	// 0.99) to leave room for boundary triangles.
	const float flLimW = std::tan(FLEXFOV_FACE_FOV * 0.5f * FLEXFOV_DEG2RAD) * 0.97f;
	const float flLimH = std::tan(FLEXFOV_WIDE_FOV_V * 0.5f * FLEXFOV_DEG2RAD) * 0.97f;

	auto Contained = [&](const Vec3& r)
	{
		for (int f = 0; f < 2; f++)
		{
			const float sgn = f == 0 ? 1.f : -1.f;
			const Vec3 vBack(-sgn * s, 0.f, c);
			const Vec3 vRight(c, 0.f, sgn * s);
			const float lz = Dot3(r, vBack);
			if (lz < -0.05f
				&& std::fabs(Dot3(r, vRight)) <= -lz * flLimW
				&& std::fabs(r.y) <= -lz * flLimH)
				return true;
		}
		return false;
	};

	const auto base = MakeRayCtx(flFovX, flStrength, 0.f, flLo, flHi, flAspect);
	const auto peak = MakeRayCtx(flFovX, flStrength, std::ceil(flMaxStereo * 64.f) / 64.f, flLo, flHi, flAspect);
	const int nSamples = 64; // walk the [-1,1]^2 screen border
	for (int i = 0; i < nSamples; i++)
	{
		const float t = 8.f * i / nSamples; // perimeter param, [0,8)
		float cx, cy;
		if (t < 2.f)      { cx = t - 1.f;  cy = 1.f; }        // top edge
		else if (t < 4.f) { cx = 1.f;      cy = 3.f - t; }    // right edge
		else if (t < 6.f) { cx = 5.f - t;  cy = -1.f; }       // bottom edge
		else              { cx = -1.f;     cy = t - 7.f; }    // left edge

		if (!radialOnly && !Contained(ScreenToRay(cx, cy / flAspect, base)))
			return false;
		if (flMaxStereo > 0.f
			&& !Contained(ScreenToRay(cx, cy / flAspect, peak)))
			return false;
	}
	s_bResult = true;
	return true;
}

// Cube-face bases in view-local ray coords (x = right, y = up, forward = -z).
// Order: FRONT,BACK,LEFT,RIGHT,UP,DOWN. Fwd = look direction; Right/Up complete
// the face camera basis.
static const Vec3 s_FaceFwd[6]   = { {0,0,-1}, {0,0,1},  {-1,0,0}, {1,0,0},  {0,1,0},  {0,-1,0} };
static const Vec3 s_FaceRight[6] = { {1,0,0},  {-1,0,0}, {0,0,-1}, {0,0,1},  {1,0,0},  {1,0,0}  };
static const Vec3 s_FaceUp[6]    = { {0,1,0},  {0,1,0},  {0,1,0},  {0,1,0},  {0,0,1},  {0,0,-1} };

// Canonical (full-fov) face-camera bases for a rig, in view-local ray space
// (x = right, y = up, z = -forward), plus the full per-axis half-fov in
// radians. Shared by the composite's wanted-rect pass and CaptureGlobe so both
// sides agree on what "the whole face" means. Returns the rig's face count.
static int CanonicalRigBases(bool bWide, float flFovX, Vec3 vFwd[], Vec3 vRight[], Vec3 vUp[], float& flHalfW, float& flHalfH)
{
	flHalfW = FLEXFOV_FACE_FOV * 0.5f * FLEXFOV_DEG2RAD;
	flHalfH = flHalfW;
	if (bWide)
	{
		flHalfH = FLEXFOV_WIDE_FOV_V * 0.5f * FLEXFOV_DEG2RAD;
		const float flYaw = WideYawDeg(flFovX);
		const int nFaces = flYaw > 0.f ? 2 : 1;
		const float s = std::sin(flYaw * FLEXFOV_DEG2RAD);
		const float c = std::cos(flYaw * FLEXFOV_DEG2RAD);
		for (int f = 0; f < nFaces; f++)
		{
			const float sgn = f == 0 ? 1.f : -1.f; // face 0 right, face 1 left
			vFwd[f]   = Vec3(sgn * s, 0.f, -c);
			vRight[f] = Vec3(c, 0.f, sgn * s);
			vUp[f]    = Vec3(0.f, 1.f, 0.f);
		}
		return nFaces;
	}
	for (int f = 0; f < CFlexFOV::FACE_COUNT; f++)
	{
		vFwd[f] = s_FaceFwd[f];
		vRight[f] = s_FaceRight[f];
		vUp[f] = s_FaceUp[f];
	}
	// The usual 90-degree sides waste two entire passes on corner slivers
	// around the wide/cube transition. Keep the front and pull the sides in.
	// Up/down/back are still available if the actual lens requires them.
	if (flFovX >= 235.f && flFovX <= 250.f)
	{
		const float angle = 76.f * FLEXFOV_DEG2RAD;
		const float a = std::sin(angle), b = std::cos(angle);
		for (int f : { CFlexFOV::FACE_LEFT, CFlexFOV::FACE_RIGHT })
		{
			const float x = f == CFlexFOV::FACE_LEFT ? -a : a;
			vFwd[f] = Vec3(x, 0.f, -b);
			vRight[f] = Vec3(b, 0.f, x);
		}
	}
	return CFlexFOV::FACE_COUNT;
}

// Symmetric capture frustum covering a tangent-space rect on a canonical face:
// re-aim the face camera through the rect's angular center, then take the
// smallest symmetric half-tangents containing the rect's corners in the new
// frame (central projection maps the rect to a convex quad there, so the
// corners are the extremes). A full-face rect reproduces the canonical camera
// and half-tangents exactly.
static CFlexFOV::FaceFrustum FrustumFromRect(const Vec3& vFwd, const Vec3& vRight, const Vec3& vUp,
	float x0, float x1, float y0, float y1)
{
	CFlexFOV::FaceFrustum tOut;
	const float cx = std::tan((std::atan(x0) + std::atan(x1)) * 0.5f);
	const float cy = std::tan((std::atan(y0) + std::atan(y1)) * 0.5f);
	tOut.m_vFwd = (vFwd + vRight * cx + vUp * cy).Normalized();
	tOut.m_vRight = (vRight - tOut.m_vFwd * Dot3(vRight, tOut.m_vFwd)).Normalized();
	tOut.m_vUp = tOut.m_vRight.Cross(tOut.m_vFwd);

	const float xs[2] = { x0, x1 }, ys[2] = { y0, y1 };
	for (int i = 0; i < 2; i++)
	{
		for (int j = 0; j < 2; j++)
		{
			const Vec3 d = vFwd + vRight * xs[i] + vUp * ys[j];
			const float w = std::max(Dot3(d, tOut.m_vFwd), 1e-3f);
			tOut.m_flTanX = std::max(tOut.m_flTanX, std::fabs(Dot3(d, tOut.m_vRight)) / w);
			tOut.m_flTanY = std::max(tOut.m_flTanY, std::fabs(Dot3(d, tOut.m_vUp)) / w);
		}
	}
	return tOut;
}

// Small pure helpers are exercised by tools/tests/flexfov_math.py.
static bool RayCovered(const Vec3& ray, const Vec3& fwd, const Vec3& right, const Vec3& up, float tanX, float tanY)
{
	const float z = Dot3(ray, fwd);
	return z > 0.f && std::fabs(Dot3(ray, right)) <= z * tanX * 0.99f
		&& std::fabs(Dot3(ray, up)) <= z * tanY * 0.99f;
}

static bool MustRefresh(bool valid, bool escaped, unsigned int age, unsigned int maxAge, double ageMs, float travelSqr)
{
	// Frame age retains the user's interval semantics; wall time and movement
	// prevent long stalls, teleports and low-FPS motion from reusing ancient views.
	return !valid || escaped || age > maxAge || ageMs >= 100.0 || travelSqr >= 32.f * 32.f;
}

// Retry delay after n consecutive allocation failures: 0.4 s doubling to 8 s.
static double RetryDelay(unsigned failures)
{
	return std::min(0.4 * double(1u << std::min(failures > 0 ? failures - 1u : 0u, 5u)), 8.0);
}

struct RefreshCandidate
{
	bool needed = false, forced = false;
	unsigned int age = 0;
	double ageMs = 0.0;
	float share = 0.f, costMs = 1.f;
};

static void SchedulePeripheral(const RefreshCandidate* faces, int count, int budget, unsigned int interval,
	float budgetMs, bool* capture)
{
	int remaining = budget;
	float spent = 0.f;
	for (int i = 1; i < count; ++i)
	{
		capture[i] = faces[i].needed && (budget <= 0 || faces[i].forced);
		if (capture[i]) { --remaining; spent += faces[i].costMs; }
	}
	// Required coverage is never suppressed by either optional-work budget.
	while (remaining-- > 0)
	{
		int best = -1;
		double bestScore = -1.0;
		for (int i = 1; i < count; ++i)
		{
			const auto& f = faces[i];
			if (!f.needed || capture[i] || f.age < interval) continue;
			if (budgetMs > 0.f && spent + f.costMs > budgetMs) continue;
			const double score = std::max(f.ageMs, 0.001) * std::max(f.share, 0.01f) / std::max(f.costMs, 0.05f);
			if (score > bestScore) { bestScore = score; best = i; }
		}
		if (best < 0) break;
		capture[best] = true;
		spent += faces[best].costMs;
	}
}

static const char* s_szFaceNames[CFlexFOV::FACE_COUNT] =
{
	"FlexFOV_Front", "FlexFOV_Back", "FlexFOV_Left", "FlexFOV_Right", "FlexFOV_Up", "FlexFOV_Down"
};

// Build a QAngle (with roll) from a face's forward/left/up basis vectors.
// Column layout matches Math::AngleMatrix: [forward | left | up].
static Vec3 AnglesFromBasis(const Vec3& vForward, const Vec3& vLeft, const Vec3& vUp)
{
	matrix3x4 m;
	m[0][0] = vForward.x; m[1][0] = vForward.y; m[2][0] = vForward.z;
	m[0][1] = vLeft.x;    m[1][1] = vLeft.y;    m[2][1] = vLeft.z;
	m[0][2] = vUp.x;      m[1][2] = vUp.y;      m[2][2] = vUp.z;
	m[0][3] = m[1][3] = m[2][3] = 0.f;
	return Math::MatrixAngles(m);
}

// Renders the scene into a single face render target. fov is horizontal; the
// engine derives the vertical fov from the aspect (tan(v/2) = tan(h/2)/aspect).
// The frustum is the caller's (possibly tightened) one; the RT stays full size
// regardless - a narrower frustum in the same RT just means denser texels,
// and per the resolution testing GPU fill is free (the cost is CPU per pass).
bool CFlexFOV::RenderFace(void* rcx, const CViewSetup& pViewSetup, int iFace, const Vec3& vAngles, float flFovX, float flAspect)
{
	ITexture* pTexture = m_pFaceTextures[iFace];
	if (!pTexture || !m_pFaceMaterials[iFace])
		return false;

	CViewSetup tViewSetup = pViewSetup;
	tViewSetup.x = 0;
	tViewSetup.y = 0;
	tViewSetup.width = tViewSetup.m_nUnscaledWidth = m_targetW[iFace];
	tViewSetup.height = tViewSetup.m_nUnscaledHeight = m_targetH[iFace];
	tViewSetup.m_nUnscaledX = tViewSetup.m_nUnscaledY = 0;
	tViewSetup.m_flAspectRatio = flAspect;
	tViewSetup.fov = flFovX;
	tViewSetup.angles = vAngles;
	// origin left as the player's eye (pViewSetup.origin)
	// No bloom/tonemap chain per face: it's a downsample+blur+tonemap pass on
	// every capture for a subtle effect the warp washes out anyway (the
	// DoEnginePostProcessing hook skips the engine post pass during captures
	// too; this flag drops the CViewRender-side setup for it).
	tViewSetup.m_bDoBloomAndToneMapping = false;

	auto pRenderContext = I::MaterialSystem->GetRenderContext();
	if (!pRenderContext)
		return false;
	pRenderContext->PushRenderTargetAndViewport();
	pRenderContext->SetRenderTarget(pTexture);

	static auto CViewRender_RenderView = U::Hooks.m_mHooks["CViewRender_RenderView"];
	CViewRender_RenderView->Call<void>(rcx, tViewSetup, VIEW_CLEAR_COLOR | VIEW_CLEAR_DEPTH, RENDERVIEW_UNSPECIFIED);

	pRenderContext->PopRenderTargetAndViewport();
	pRenderContext->Release();
	return true;
}

// Only replace the main view after every demanded face captured successfully; otherwise the caller must still
// render the normal view or the frame would be left blank. The GetLocal check
// mirrors the Paint-hook gate: if it fails there, DrawComposite never runs and a
// scene-stripped main pass would leave a stale frame under the HUD.
bool CFlexFOV::ShouldReplaceView()
{
	if (!m_staged || !m_bComposite || !m_bFrameReady || !m_bEligibleView || m_bRecovery
		|| !Vars::Visuals::UI::FlexFOVSkipMainView.Value
		|| !m_pFaceTextures[FACE_FRONT] || !m_pFaceMaterials[FACE_FRONT]
		|| !I::EngineClient->IsInGame()
		|| !H::Entities.GetLocal())
		return false;

	return true;
}

// Scene-draw cvars zeroed for the cheap main pass. All are plain render gates
// (some FCVAR_CHEAT, which direct SetValue bypasses); missing ones are skipped.
static const char* s_szSceneCvars[] =
{
	"r_drawworld", "r_drawentities", "r_drawstaticprops",
	"r_drawopaquerenderables", "r_drawtranslucentrenderables", "r_drawtranslucentworld",
	"r_drawviewmodel", "r_skybox", "r_3dsky", "r_drawparticles", "r_shadows",
};
static constexpr int SCENE_CVAR_COUNT = sizeof(s_szSceneCvars) / sizeof(s_szSceneCvars[0]);
static int s_iSavedSceneCvars[SCENE_CVAR_COUNT] = {};

// FindVar hashes the name on every call and this list is walked twice per frame.
// Resolve once - FindVar itself already caches the pointer (nullptr included) for
// the process lifetime, so holding it here is the same lookup, minus the hashing.
static ConVar* SceneCvar(int i)
{
	static ConVar* s_pSceneCvars[SCENE_CVAR_COUNT] = {};
	static bool s_bResolved = false;
	if (!s_bResolved)
	{
		for (int n = 0; n < SCENE_CVAR_COUNT; n++)
			s_pSceneCvars[n] = H::ConVars.FindVar(s_szSceneCvars[n]);
		s_bResolved = true;
	}
	return s_pSceneCvars[i];
}

void CFlexFOV::BeginView(const CViewSetup& view, int flags)
{
	m_replacePending = m_staged = m_bFrameReady = m_bPaintedComposite = false;
	m_eFallback = FB_NONE;
	AdvanceRetireTick();
	m_bEligibleView = (flags & RENDERVIEW_DRAWHUD) && !view.m_bOrtho
		&& !view.m_bOffCenter && !view.m_bViewToProjectionOverride && view.m_eStereoEye == STEREO_EYE_MONO
		&& !view.m_bRenderToSubrectOfLargerScreen && view.x == 0 && view.y == 0;
	m_tViewSetup = view;
	m_bViewSetupValid = (flags & RENDERVIEW_DRAWVIEWMODEL) != 0;
	if (m_bComposite && m_bViewSetupValid)
	{
		static auto vm = H::ConVars.FindVar("r_drawviewmodel");
		static auto ent = H::ConVars.FindVar("r_drawentities");
		m_bViewSetupValid = (!vm || vm->GetInt()) && (!ent || ent->GetInt())
			&& (!F::Spectate.HasTarget() || I::EngineClient->IsHLTV());
	}
	m_flCaptureMs = m_flMeshBuildMs = m_flViewmodelMs = m_flCompositeMs = 0.f;
	m_nFacesCaptured = m_nCompChunks = 0;
	for (auto& cost : m_flFaceMs) cost = 0.f;
}

void CFlexFOV::FinishView()
{
	// Name the first stage that kept the composite off screen this frame.
	if (m_bComposite && !m_bPaintedComposite)
		Fallback(!m_bFrameReady ? FB_CAPTURE : m_staged ? FB_PAINT : FB_STAGE);
	m_eLastFallback = m_bComposite && !m_bPaintedComposite ? m_eFallback : FB_NONE;
	m_replacePending = m_staged = false;
	// After a lost paint, keep the full scene until we see a complete paint again.
	if (m_bComposite) m_bRecovery = !m_bPaintedComposite;
	m_lastFrame = { m_flCaptureMs, m_flCompositeMs, m_flMeshBuildMs, m_flViewmodelMs,
		m_flMainPassMs, m_flSceneMs, m_bMainPassCheap, m_bSceneSkipped };
	m_bFrameReady = false;
}

void CFlexFOV::BeginCheapMainView()
{
	m_bReplacingView = true;
	for (int i = 0; i < SCENE_CVAR_COUNT; i++)
	{
		if (auto pVar = SceneCvar(i))
		{
			s_iSavedSceneCvars[i] = pVar->GetInt();
			if (s_iSavedSceneCvars[i]) pVar->SetValue(0);
		}
	}
}

void CFlexFOV::EndCheapMainView()
{
	for (int i = 0; i < SCENE_CVAR_COUNT; i++)
	{
		if (auto pVar = SceneCvar(i); pVar && s_iSavedSceneCvars[i])
			pVar->SetValue(s_iSavedSceneCvars[i]);
	}
	m_bReplacingView = false;
}

void CFlexFOV::AddStageMs(int iStage, float flMs, int nCount)
{
	int iCtx = CTX_MAIN;
	if (m_bDrawing)
		iCtx = CTX_FACES;
	else if (F::CameraWindow.m_bDrawing || F::RearView.m_bCapturing)
		iCtx = CTX_AUX;

	m_flProfAccum[iStage][iCtx] += flMs;
	if (iStage == PROF_MODELS)
	{
		m_nProfModelsAccum[iCtx] += nCount;
		if (iCtx == CTX_FACES && m_iCaptureFace >= 0 && m_iCaptureFace < FACE_COUNT)
			m_nFaceModelsAccum[m_iCaptureFace] += nCount;
	}
}

void CFlexFOV::SnapshotProfFrame()
{
	memcpy(m_flProfFrame, m_flProfAccum, sizeof(m_flProfFrame));
	memcpy(m_nProfModelsFrame, m_nProfModelsAccum, sizeof(m_nProfModelsFrame));
	memset(m_flProfAccum, 0, sizeof(m_flProfAccum));
	memset(m_nProfModelsAccum, 0, sizeof(m_nProfModelsAccum));
	memcpy(m_nFaceModelsFrame, m_nFaceModelsAccum, sizeof(m_nFaceModelsFrame));
	memset(m_nFaceModelsAccum, 0, sizeof(m_nFaceModelsAccum));
	m_nW2SFrame = m_nW2SAccum;
	m_nW2SAccum = 0;
	m_flW2SFrameMs = m_flW2SAccumMs;
	m_flW2SAccumMs = 0.f;
}

CFlexFOV::LensKey CFlexFOV::CurrentLensKey(float flAspect) const
{
	LensKey key;
	key.fov = CurrentFov();
	key.aspect = flAspect;
	key.strength = Vars::Visuals::UI::FlexFOVStrength.Value;
	TransitionBand(key.lo, key.hi);
	key.radial = Vars::Visuals::UI::FlexFOVStereographic.Value;
	key.vertical = Vars::Visuals::UI::FlexFOVVertStereo.Value;
	return key;
}

std::string CFlexFOV::StatusText() const
{
	static const char* s_szReasons[FB_COUNT] =
	{
		"", "not in game", "unsupported view", "zoomed", "resizing", "lens plan rejected",
		"render targets unavailable", "camera capture missing", "mesh outside capture",
		"composite incomplete", "viewport mismatch", "not presented",
	};
	if (!m_bComposite)
		return "Off";
	if (m_eLastFallback != FB_NONE)
		return std::format("Normal view: {}", s_szReasons[m_eLastFallback]);
	return std::format("{} rig, {:.0f} deg reach{}", m_bWideRig ? "Wide" : "Cube", m_displayFov,
		m_bWideRejected ? " (wide rig rejected for one lens)" : "");
}

bool CFlexFOV::AngleToScreenRadius(float flAngleDeg, float& flRadius)
{
	if (!Presenting() || !std::isfinite(flAngleDeg) || flAngleDeg <= 0.f)
		return false;
	const float a = flAngleDeg * FLEXFOV_DEG2RAD;
	float sx = 0.f, sy = 0.f;
	// Forward-positive frame: x = right, z = forward.
	if (!ForwardProject(Vec3(std::sin(a), 0.f, std::cos(a)), m_tLens, sx, sy, &m_tLensLut) || !std::isfinite(sx))
		return false;
	flRadius = std::fabs(sx) * 0.5f * H::Draw.m_nScreenW;
	return true;
}

bool CFlexFOV::PrepareProjection(float flAspect)
{
	const float flFovX = CurrentFov();
	const float flStrength = std::clamp(Vars::Visuals::UI::FlexFOVStrength.Value, 0.f, 2.f);
	const float flStereo = std::round(CurrentStereoBlend(m_vViewAngles.x, flFovX) * 64.f) / 64.f;
	float flLo, flHi;
	TransitionBand(flLo, flHi);
	const bool bStaggerFront = Vars::Visuals::UI::FlexFOVStaggerFront.Value;
	if (!std::isfinite(flAspect) || flAspect < 0.25f || !std::isfinite(flStrength)
		|| !std::isfinite(flStereo) || !std::isfinite(flLo) || !std::isfinite(flHi))
		return false;
	if (!m_bWantDirty && flFovX == m_flFovX && flStrength == m_flStrength
		&& flStereo == m_flStereoBlend && flAspect == m_flAspect
		&& flLo == m_flTierLo && flHi == m_flTierHi && bStaggerFront == m_bPlanStaggerFront)
		return m_bPlanValid;
	m_bPlanValid = false;
	m_bWantDirty = false;
	m_flFovX = flFovX; m_flStrength = flStrength; m_flStereoBlend = flStereo;
	m_flAspect = flAspect; m_flTierLo = flLo; m_flTierHi = flHi;
	m_bPlanStaggerFront = bStaggerFront;
	Vec3 vCanFwd[FACE_COUNT], vCanRight[FACE_COUNT], vCanUp[FACE_COUNT];
	float flHalfW, flHalfH;
	const int nFaces = CanonicalRigBases(m_bWideRig, flFovX, vCanFwd, vCanRight, vCanUp, flHalfW, flHalfH);
	int iPriority[FACE_COUNT] = { FACE_FRONT, FACE_LEFT, FACE_RIGHT, FACE_UP, FACE_DOWN, FACE_BACK };
	if (m_bWideRig)
		for (int f = 0; f < nFaces; ++f) iPriority[f] = f;
	const float flFullTanX = std::tan(flHalfW), flFullTanY = std::tan(flHalfH);
	const int nGrid = flFovX > 250.f ? 96 : 64;
	const int nSide = nGrid + 1;
	// Per-vertex rays and clip positions. Param-keyed only (never depend on
	// the capture bases), so they survive the per-frame bucket rebuilds
	// staggering causes while the camera turns.
	for (float& share : m_flFaceShare) share = 0.f;
	auto& vRays = m_vPlanRays;
	{
		// Resolve every fov/strength/stereo-only projection scale once, then
		// reuse across all nSide^2 vertices (was a fistful of transcendentals
		// per vertex).
		m_tLens = MakeRayCtx(flFovX, flStrength, flStereo, flLo, flHi, flAspect);
		// The old table belongs to the old lens; start over (built later).
		m_tLensLut.Begin(m_tLens);
		vRays.resize(nSide * nSide);
		const float flInvAspect = 1.f / flAspect;
		for (int j = 0; j < nSide; j++)
		{
			const float cy = (-1.f + 2.f * j / nGrid) * flInvAspect;
			for (int i = 0; i < nSide; i++)
			{
				const float cx = -1.f + 2.f * i / nGrid;
				vRays[j * nSide + i] = ScreenToRay(cx, cy, m_tLens);
				const Vec3& r = vRays[j * nSide + i];
				if (!std::isfinite(r.x) || !std::isfinite(r.y) || !std::isfinite(r.z) || Dot3(r, r) < 0.99f) return false;
			}
		}
		// Finite rays can still be mirrored or folded. Along the centre row
		// and column the view angle must strictly increase with the screen
		// coordinate; wrapping the step keeps a 360 degree seam valid.
		const auto Increasing = [&](int first, int stride, bool vertical)
		{
			constexpr float flTurn = 2.f * 3.14159265f;
			float flPrev = 0.f;
			for (int k = 0; k < nSide; ++k)
			{
				const Vec3& r = vRays[first + k * stride];
				const float a = std::atan2(vertical ? r.y : r.x, -r.z);
				if (k && !(std::remainder(a - flPrev, flTurn) > 0.f))
					return false;
				flPrev = a;
			}
			return true;
		};
		if (!Increasing(nGrid / 2 * nSide, 1, false) || !Increasing(nGrid / 2, nSide, true))
			return false;
	}

	// Assign the current projection to canonical faces before capture. This
	// demand exists even if a target is missing, and also supplies coverage
	// bounds when tight captures are disabled.

	{
		for (int f = 0; f < FACE_COUNT; ++f)
		{
			m_mesh[f].Reset();
			if (f < nFaces) m_vertexMap[f].assign(vRays.size(), -1);
		}
		auto& vIdealMask = m_mask;
		vIdealMask.assign(vRays.size(), 0);
		for (int f = 0; f < nFaces; f++)
		{
			const unsigned char uBit = 1 << f;
			for (size_t n = 0; n < vRays.size(); n++)
			{
				const Vec3& r = vRays[n];
				const float lz = -Dot3(r, vCanFwd[f]);
				if (lz < -0.05f
					&& std::fabs(Dot3(r, vCanRight[f])) <= -lz * flFullTanX * 0.99f
					&& std::fabs(Dot3(r, vCanUp[f])) <= -lz * flFullTanY * 0.99f)
					vIdealMask[n] |= uBit;
			}
		}

		float flX0[FACE_COUNT], flX1[FACE_COUNT], flY0[FACE_COUNT], flY1[FACE_COUNT];
		for (int f = 0; f < FACE_COUNT; f++)
		{
			flX0[f] = flY0[f] = 1e30f;
			flX1[f] = flY1[f] = -1e30f;
		}
		const auto AccumVert = [&](int iFace, int idx)
		{
			const Vec3& r = vRays[idx];
			const float z = Dot3(r, vCanFwd[iFace]);
			const float tx = Dot3(r, vCanRight[iFace]) / z;
			const float ty = Dot3(r, vCanUp[iFace]) / z;
			m_mesh[iFace].Add(idx, nGrid, m_vertexMap[iFace]);
			flX0[iFace] = std::min(flX0[iFace], tx); flX1[iFace] = std::max(flX1[iFace], tx);
			flY0[iFace] = std::min(flY0[iFace], ty); flY1[iFace] = std::max(flY1[iFace], ty);
		};
		const auto AccumTri = [&](int a, int b, int c)
		{
			const unsigned char uMask = vIdealMask[a] & vIdealMask[b] & vIdealMask[c];
			int iFace = -1;
			for (int p = 0; p < nFaces && iFace < 0; p++)
			{
				const int f = iPriority[p];
				if (uMask & (1 << f))
					iFace = f;
			}
			// Never fabricate ownership for a triangle outside every face.
			if (iFace < 0) return false;
			m_flFaceShare[iFace] += 1.f / (2.f * nGrid * nGrid);
			AccumVert(iFace, a); AccumVert(iFace, b); AccumVert(iFace, c);
			return true;
		};
		for (int j = 0; j < nGrid; j++)
		{
			for (int i = 0; i < nGrid; i++)
			{
				const int v00 = j * nSide + i;
				if (!AccumTri(v00, v00 + nSide, v00 + nSide + 1)
					|| !AccumTri(v00, v00 + nSide + 1, v00 + 1)) return false;
			}
		}

		// Margin + outward quantization per side, in angle space, clamped to
		// the full face. Margin keeps a stale (staggered) face's content valid
		// while the camera rotates between refreshes; quantization keeps the
		// frustum stable so tiny mesh jitter doesn't force recaptures.
		const auto Widen = [](float flLoTan, float flHiTan, float flHalfDeg, float flMarginDeg, float& flOut0, float& flOut1)
		{
			float a0 = std::atan(flLoTan) / FLEXFOV_DEG2RAD - flMarginDeg;
			float a1 = std::atan(flHiTan) / FLEXFOV_DEG2RAD + flMarginDeg;
			a0 = std::floor(a0 / FLEXFOV_TIGHT_QUANT_DEG) * FLEXFOV_TIGHT_QUANT_DEG;
			a1 = std::ceil(a1 / FLEXFOV_TIGHT_QUANT_DEG) * FLEXFOV_TIGHT_QUANT_DEG;
			flOut0 = std::tan(std::max(a0, -flHalfDeg) * FLEXFOV_DEG2RAD);
			flOut1 = std::tan(std::min(a1, flHalfDeg) * FLEXFOV_DEG2RAD);
		};
		// A primary face refreshed every frame needs only quantization slack.
		const float flKeyMarginDeg = bStaggerFront ? FLEXFOV_TIGHT_MARGIN_DEG : FLEXFOV_TIGHT_QUANT_DEG;
		const float flHalfDegW = flHalfW / FLEXFOV_DEG2RAD;
		const float flHalfDegH = flHalfH / FLEXFOV_DEG2RAD;
		for (int f = 0; f < FACE_COUNT; f++)
		{
			m_bWantValid[f] = f < nFaces && flX1[f] >= flX0[f];
			if (!m_bWantValid[f])
				continue;
			const float flMarginDeg = f == 0 ? flKeyMarginDeg : FLEXFOV_TIGHT_MARGIN_DEG;
			Widen(flX0[f], flX1[f], flHalfDegW, flMarginDeg, m_flWantX0[f], m_flWantX1[f]);
			Widen(flY0[f], flY1[f], flHalfDegH, flMarginDeg, m_flWantY0[f], m_flWantY1[f]);
			// Keep the raw bounds too: CaptureGlobe asks whether the region
			// actually sampled still fits inside what a face already holds,
			// and the margin above is exactly the slack that question is
			// meant to spend.
			m_flNeedX0[f] = flX0[f]; m_flNeedX1[f] = flX1[f];
			m_flNeedY0[f] = flY0[f]; m_flNeedY1[f] = flY1[f];
		}
	}
	// Demand is independent of available textures and of the last drawn buckets.
	for (int f = 0; f < FACE_COUNT; ++f)
		m_bFaceNeeded[f] = m_bWantValid[f];
	m_bFaceNeeded[0] = true;
	const Vec3 edge = ScreenToRay(1.f, 0.f, m_tLens);
	m_displayFov = 2.f * std::atan2(std::fabs(edge.x), -edge.z) / FLEXFOV_DEG2RAD;
	++m_uPlanGen;
	m_bPlanValid = true;
	return true;
}

void CFlexFOV::CaptureGlobe(void* rcx, const CViewSetup& pViewSetup)
{
	m_bFrameReady = false;
	m_bPaintedComposite = false;
	if (m_bDrawing) return;
	if (!m_vRetired.empty() || !m_vRetiredMeshes.empty())
		DrainRetired(false);
	if (!m_bActive)
		return;
	if (!F::Materials.m_bLoaded || !I::EngineClient->IsInGame() || !H::Entities.GetLocal())
		return Fallback(FB_NOT_IN_GAME);
	if (!m_bEligibleView)
		return Fallback(FB_VIEW);
	// A scope narrows the engine view far below the lens; show it unwarped.
	if (m_bZoomed && m_bComposite)
		return Fallback(FB_ZOOM);
	++m_uCaptureFrame;

	// If the fov crossed the rig boundary or the quality slider changed the face
	// size, rebuild the RTs before capturing. Debounced: while the user drags a
	// slider the desired rig can change every frame, and tearing down / creating
	// render targets mid-frame repeatedly is what caused the random crashes on
	// fov changes - so only rebuild after the mismatch has been stable for a
	// moment (the composite falls back to the normal view meanwhile).
	bool bWide; int iW, iH;
	ComputeRig(bWide, iW, iH);
	const bool bMipmaps = std::clamp(Vars::Visuals::UI::FlexFOVQuality.Value, 0.2f, 1.f) > 0.6f;
	const bool bMismatch = bWide != m_bWideRig || iW != m_iFaceW || iH != m_iFaceH || bMipmaps != m_bMipmaps;
	const double flNow = SDK::PlatFloatTime();
	if (!bMismatch)
		m_flMismatchStart = -1.0;
	else
	{
		if (m_flMismatchStart < 0.0 || bWide != m_bPendingWide || iW != m_iPendingW || iH != m_iPendingH || bMipmaps != m_bPendingMipmaps)
		{
			m_flMismatchStart = flNow;
			m_bPendingWide = bWide; m_iPendingW = iW; m_iPendingH = iH; m_bPendingMipmaps = bMipmaps;
		}
		if (flNow - m_flMismatchStart < 0.4)
			return Fallback(FB_DEBOUNCE); // Present the normal view; do not capture a rig we cannot display.
		RetireCompMeshes();
		RetireFaces();
		Initialize();
		m_flMismatchStart = -1.0;
	}

	// Latch the exact eye/angles this composite frame is built from so the forward
	// projection (WorldToScreen) reprojects overlays with the same view basis, and
	// cache the basis vectors so WorldToScreen doesn't redo AngleVectors per call.
	m_vEyeOrigin = pViewSetup.origin;
	m_vViewAngles = pViewSetup.angles;
	Math::AngleVectors(m_vViewAngles, &m_vViewFwd, &m_vViewRight, &m_vViewUp);
	int iScreenW = 0, iScreenH = 0;
	I::MaterialSystem->GetBackBufferDimensions(iScreenW, iScreenH);
	if (iScreenW <= 0 || iScreenH <= 0)
		return Fallback(FB_PLAN);
	if (!PrepareProjection(float(iScreenW) / iScreenH))
	{
		// UseWideRig only samples the border. If the full wide plan fails,
		// remember this lens and let ComputeRig switch to the cube.
		if (m_bWideRig)
		{
			m_tWideRejected = CurrentLensKey(float(iScreenW) / iScreenH);
			m_bWideRejected = true;
		}
		return Fallback(FB_PLAN);
	}
	// Overlay seed table: wait for the plan to settle, then a few rows a frame.
	if (m_uLutGen != m_uPlanGen)
	{
		m_uLutGen = m_uPlanGen;
		m_uLutWait = LUT_SETTLE_FRAMES;
	}
	if (m_uLutWait)
		--m_uLutWait;
	else
		m_tLensLut.Step(LUT_ROWS_PER_FRAME);
	if (!EnsureFaces())
		return Fallback(FB_ALLOC);


	// (m_tViewSetup for DrawViewmodel is latched at the TOP of the RenderView
	// hook, from the same setup passed in here - both are this frame's.)

	// Canonical rig bases and, per face, the frustum this capture should use:
	// derived from the composite's wanted rect when tight faces apply, the full
	// oversized face otherwise (bootstrap, debug-only tiles, toggle off).
	Vec3 vCanFwd[FACE_COUNT], vCanRight[FACE_COUNT], vCanUp[FACE_COUNT];
	float flHalfW, flHalfH;
	const int nFaces = CanonicalRigBases(m_bWideRig, CurrentFov(), vCanFwd, vCanRight, vCanUp, flHalfW, flHalfH);

	const bool bTight = m_bComposite && Vars::Visuals::UI::FlexFOVTightFaces.Value;
	// With the composite off the debug tiles are the only consumer and want every
	// face live; with it on, only the faces the mesh samples are ever candidates -
	// so the per-face frustum work below can skip the rest outright.
	const bool bAllFaces = !m_bComposite;
	FaceFrustum tWant[FACE_COUNT];
	bool bFrusEscaped[FACE_COUNT] = {};
	// Rotate a ray from the CURRENT view frame into the frame face f was captured
	// in (the fold DrawComposite uses for stale faces). Ray space is x = right,
	// y = up, z = -forward, so the round trip is world-ify then project onto the
	// capture basis. Needed because a face's frustum is stored view-locally: with
	// the view rotated since the capture, comparing the two view-local frusta
	// directly compares different world regions.
	const auto ToCaptureFrame = [&](int f, const Vec3& r)
	{
		const Vec3 vWorld = m_vViewRight * r.x + m_vViewUp * r.y - m_vViewFwd * r.z;
		return Vec3(vWorld.Dot(m_vFaceCapRight[f]), vWorld.Dot(m_vFaceCapUp[f]), -vWorld.Dot(m_vFaceCapFwd[f]));
	};
	for (int i = 0; i < nFaces; i++)
	{
		if (!bAllFaces && !m_bFaceNeeded[i])
			continue;
		if (bTight && m_bWantValid[i])
			tWant[i] = FrustumFromRect(vCanFwd[i], vCanRight[i], vCanUp[i],
				m_flWantX0[i], m_flWantX1[i], m_flWantY0[i], m_flWantY1[i]);
		else
		{
			tWant[i].m_vFwd = vCanFwd[i]; tWant[i].m_vRight = vCanRight[i]; tWant[i].m_vUp = vCanUp[i];
			tWant[i].m_flTanX = std::tan(flHalfW);
			tWant[i].m_flTanY = std::tan(flHalfH);
		}
		if (!m_bFaceCapValid[i] || (i == FACE_FRONT && !m_bPlanStaggerFront))
			continue;
		// Coverage depends on camera rotation even when the local frustum is identical.
		bFrusEscaped[i] = false;
		if (m_bWantValid[i])
		{
			const auto& cap = m_tFaceCapFrustum[i];
			for (int corner = 0; corner < 4; ++corner)
			{
				const Vec3 ray = vCanFwd[i]
					+ vCanRight[i] * ((corner & 1) ? m_flNeedX1[i] : m_flNeedX0[i])
					+ vCanUp[i] * ((corner & 2) ? m_flNeedY1[i] : m_flNeedY0[i]);
				const Vec3 r = ToCaptureFrame(i, ray);
				bFrusEscaped[i] |= !RayCovered(r, cap.m_vFwd, cap.m_vRight, cap.m_vUp, cap.m_flTanX, cap.m_flTanY);
			}
		}

	}

	// Plan mandatory refreshes first; optional work is ranked by age, visible
	// screen share and measured submission cost. The millisecond budget is an
	// estimate (CPU timings), not a GPU deadline.
	const int iBudget = bAllFaces ? 0 : std::clamp(Vars::Visuals::UI::FlexFOVStagger.Value, 0, 5);
	const unsigned int uInterval = unsigned(std::clamp(Vars::Visuals::UI::FlexFOVPeripheryInterval.Value, 1, 8));
	const unsigned int uMaxAge = std::max(8u, uInterval * 2u);
	RefreshCandidate candidates[FACE_COUNT];
	bool bCapture[FACE_COUNT] = {};
	for (int i = 0; i < nFaces; ++i)
	{
		auto& c = candidates[i];
		c.needed = bAllFaces || m_bFaceNeeded[i];
		c.age = m_uCaptureFrame - m_uFaceCapFrame[i];
		c.ageMs = (flNow - m_flFaceCapTime[i]) * 1000.0;
		c.share = m_flFaceShare[i];
		c.costMs = m_flFaceCostMs[i] > 0.f ? m_flFaceCostMs[i] : 1.f;
		const Vec3 delta = m_vEyeOrigin - m_vFaceCapOrigin[i];
		c.forced = MustRefresh(m_bFaceCapValid[i], bFrusEscaped[i], c.age, uMaxAge, c.ageMs, Dot3(delta, delta));
	}
	bCapture[0] = candidates[0].needed;
	if (iBudget > 0 && Vars::Visuals::UI::FlexFOVStaggerFront.Value
		&& !candidates[0].forced && candidates[0].age < 2)
		bCapture[0] = false;
	SchedulePeripheral(candidates, nFaces, iBudget, uInterval,
		std::max(0.f, Vars::Visuals::UI::FlexFOVCaptureBudget.Value), bCapture);

	if (std::none_of(bCapture, bCapture + nFaces, [](bool draw) { return draw; }))
	{
		// Even a fully reused frame still needs current-view UVs.
		m_bFrameReady = m_bComposite && PrepareMesh();
		if (m_bComposite && !m_bFrameReady)
			Fallback(FB_MESH);
		return;
	}
	if (F::Glow.NeedsFlexBuffers())
		F::Glow.InitFlexBuffers(std::max(iScreenW, 640), std::max(iScreenH, 480));
	m_bDrawing = true;

	// Per-pass work that's expensive and barely visible in the warp, dropped for
	// the capture passes only: dynamic entity shadows (CPU per pass), water
	// reflection/refraction (extra scene renders / framebuffer copies per face
	// on water maps), the CPU occlusion system (per-view software tests tuned
	// for a single main view), detail props (per-view sprite list rebuilds) and
	// dynamic lights (a muzzle flash dlight re-lights and re-renders the world
	// surfaces it touches in EVERY face pass - the main cause of fps dips while
	// shooting).
	static const char* s_szCaptureCvars[] =
	{
		"r_shadows", "r_WaterDrawReflection", "r_WaterDrawRefraction",
		"r_occlusion", "r_drawdetailprops", "r_dynamic",
	};
	constexpr int nCaptureCvars = sizeof(s_szCaptureCvars) / sizeof(s_szCaptureCvars[0]);
	// Resolved once rather than re-hashed twice per frame (see SceneCvar above).
	static ConVar* s_pCaptureCvars[nCaptureCvars] = {};
	static bool s_bCaptureCvarsResolved = false;
	if (!s_bCaptureCvarsResolved)
	{
		for (int i = 0; i < nCaptureCvars; i++)
			s_pCaptureCvars[i] = H::ConVars.FindVar(s_szCaptureCvars[i]);
		s_bCaptureCvarsResolved = true;
	}
	int iSavedCaptureCvars[nCaptureCvars] = {};
	for (int i = 0; i < nCaptureCvars; i++)
	{
		if (auto pVar = s_pCaptureCvars[i])
		{
			iSavedCaptureCvars[i] = pVar->GetInt();
			if (iSavedCaptureCvars[i]) pVar->SetValue(0);
		}
	}

	// Cheap-periphery detail cvars: per-model CPU spent on features nobody can
	// resolve off the front face (eye/flex/teeth rendering, jiggle bones) plus
	// forced low model/static-prop LOD. Pushed around individual peripheral
	// face renders only, so the front face keeps full quality.
	static const struct { const char* m_szName; int m_iCheap; } s_tCheapFaceCvars[] =
	{
		{ "r_eyes", 0 }, { "r_teeth", 0 }, { "r_flex", 0 }, { "r_jiggle_bones", 0 },
		{ "r_lod", 2 }, { "r_staticprop_lod", 3 },
	};
	constexpr int nCheapFaceCvars = sizeof(s_tCheapFaceCvars) / sizeof(s_tCheapFaceCvars[0]);
	// Resolved once rather than re-hashed per face per frame (see SceneCvar above).
	static ConVar* s_pCheapFaceCvars[nCheapFaceCvars] = {};
	static bool s_bCheapFaceCvarsResolved = false;
	if (!s_bCheapFaceCvarsResolved)
	{
		for (int c = 0; c < nCheapFaceCvars; c++)
			s_pCheapFaceCvars[c] = H::ConVars.FindVar(s_tCheapFaceCvars[c].m_szName);
		s_bCheapFaceCvarsResolved = true;
	}

	// Cheap-face cvars are applied once at the first cheap face and restored
	// after the loop. Only the front face is ever full quality, and it is
	// always captured first, so batching changes no pass's settings while
	// saving a set/restore pair of ConVar writes per extra peripheral face.
	int iSavedCheapCvars[nCheapFaceCvars] = {};
	bool bCheapApplied = false, bSkyApplied = false;
	int iSavedSky = 0;
	static auto r_3dsky = H::ConVars.FindVar("r_3dsky");

	for (int i = 0; i < nFaces; i++)
	{
		if (!bCapture[i])
			continue;

		const double flFaceStart = SDK::PlatFloatTime();
		m_iCaptureFace = i; // attribute this pass's model draws to the face

		// Face camera world basis from the (possibly tightened) frustum; ray
		// space is x = view-right, y = view-up, z = -view-forward. FaceCanSee
		// culls against this exact frustum, so narrowing a face narrows the
		// glow / chams per-face passes by the same amount.
		const auto ToWorld = [&](const Vec3& v) { return m_vViewRight * v.x + m_vViewUp * v.y - m_vViewFwd * v.z; };
		const Vec3 vWorldFwd = ToWorld(tWant[i].m_vFwd);
		const Vec3 vWorldRight = ToWorld(tWant[i].m_vRight);
		const Vec3 vWorldUp = ToWorld(tWant[i].m_vUp);
		const Vec3 vAngles = AnglesFromBasis(vWorldFwd, vWorldRight * -1.f, vWorldUp);
		m_vCaptureFwd = vWorldFwd;
		m_vCaptureRight = vWorldRight;
		m_vCaptureUp = vWorldUp;
		m_flCaptureTanX = tWant[i].m_flTanX;
		m_flCaptureTanY = tWant[i].m_flTanY;
		m_flCaptureInvX = 1.f / std::sqrt(1.f + m_flCaptureTanX * m_flCaptureTanX);
		m_flCaptureInvY = 1.f / std::sqrt(1.f + m_flCaptureTanY * m_flCaptureTanY);

		// Cheap periphery: every non-front cube face (the wide rig's faces both
		// cover screen-center regions, so it never applies there).
		const bool bCheapFace = Vars::Visuals::UI::FlexFOVCheapPeriphery.Value
			&& !m_bWideRig && i != FACE_FRONT;
		m_bCheapFace = bCheapFace;
		if (bCheapFace && !bCheapApplied)
		{
			bCheapApplied = true;
			for (int c = 0; c < nCheapFaceCvars; c++)
			{
				if (auto pVar = s_pCheapFaceCvars[c])
				{
					iSavedCheapCvars[c] = pVar->GetInt();
					if (iSavedCheapCvars[c] != s_tCheapFaceCvars[c].m_iCheap)
						pVar->SetValue(s_tCheapFaceCvars[c].m_iCheap);
				}
			}
		}

		// Optional (FlexFOVCheapSky): drop the 3D skybox on cheap faces too. Each
		// face draws the whole skybox world (its own DrawWorld/opaques pass, ~5%
		// of frame time across faces in vprof) for distant scenery only. Kept
		// separate from the always-on cheap list: the missing skybox geometry
		// leaves a visible seam against faces that still draw it.
		const bool bCheapSky = bCheapFace && Vars::Visuals::UI::FlexFOVCheapSky.Value && r_3dsky;
		if (bCheapSky && !bSkyApplied)
		{
			bSkyApplied = true;
			iSavedSky = r_3dsky->GetInt();
			if (iSavedSky) r_3dsky->SetValue(0);
		}

		const bool bRendered = RenderFace(rcx, pViewSetup, i, vAngles,
			2.f * std::atan(tWant[i].m_flTanX) / FLEXFOV_DEG2RAD,
			tWant[i].m_flTanX / std::max(tWant[i].m_flTanY, 1e-4f));

		m_bCheapFace = false;
		if (!bRendered)
		{
			m_bFaceCapValid[i] = false;
			continue;
		}
		m_tFaceCapFrustum[i] = tWant[i];
		m_vFaceCapFwd[i] = m_vViewFwd;
		m_vFaceCapRight[i] = m_vViewRight;
		m_vFaceCapUp[i] = m_vViewUp;
		m_uFaceCapFrame[i] = m_uCaptureFrame;
		m_flFaceCapTime[i] = flNow;
		m_vFaceCapOrigin[i] = m_vEyeOrigin;
		m_bFaceCapValid[i] = true;

		m_flFaceMs[i] = float((SDK::PlatFloatTime() - flFaceStart) * 1000.0);
		m_flFaceCostMs[i] = m_flFaceCostMs[i] > 0.f ? m_flFaceCostMs[i] * 0.8f + m_flFaceMs[i] * 0.2f : m_flFaceMs[i];
		m_nFacesCaptured++;
	}
	m_iCaptureFace = -1;
	if (bSkyApplied && iSavedSky)
		r_3dsky->SetValue(iSavedSky);
	if (bCheapApplied)
	{
		for (int c = 0; c < nCheapFaceCvars; c++)
		{
			if (auto pVar = s_pCheapFaceCvars[c]; pVar && iSavedCheapCvars[c] != s_tCheapFaceCvars[c].m_iCheap)
				pVar->SetValue(iSavedCheapCvars[c]);
		}
	}

	for (int i = 0; i < nCaptureCvars; i++)
	{
		if (auto pVar = s_pCaptureCvars[i]; pVar && iSavedCaptureCvars[i])
			pVar->SetValue(iSavedCaptureCvars[i]);
	}

	m_bDrawing = false;
	m_bFrameReady = true;
	for (int f = 0; f < nFaces; ++f)
		if (m_bFaceNeeded[f] && (!m_bFaceCapValid[f] || !m_pFaceTextures[f] || !m_pFaceMaterials[f]))
			m_bFrameReady = false;
	if (!m_bFrameReady)
		Fallback(FB_CAPTURE);
	else if (m_bComposite && !(m_bFrameReady = PrepareMesh()))
		Fallback(FB_MESH);
}

// Debug: blit the 6 faces as a 3x2 grid of thumbnails in the top-left corner,
// with the per-stage main-thread timings underneath (the scene passes are
// CPU-bound on submission, so this is the number the stagger/quality knobs
// move). Gated on the debug toggle specifically (NOT m_bActive, which is also
// set by the composite) so the tiles don't show whenever the composite alone
// is enabled.
void CFlexFOV::DrawDebug()
{
	if (!Vars::Visuals::UI::FlexFOVDebug.Value || !I::EngineClient->IsInGame())
		return;

	auto pRenderContext = I::MaterialSystem->GetRenderContext();
	if (!pRenderContext) return;

	int iScreenW = 0, iScreenH = 0;
	pRenderContext->GetWindowSize(iScreenW, iScreenH);

	const int iTile = iScreenW / 8;	// thumbnail edge length
	const int iPad = 4;

	for (int i = 0; i < FACE_COUNT; i++)
	{
		if (!m_pFaceMaterials[i] || !m_bFaceCapValid[i])
			continue;

		const int iCol = i % 3;
		const int iRow = i / 3;
		const int iX = iPad + iCol * (iTile + iPad);
		const int iY = iPad + iRow * (iTile + iPad);

		// Pass the texture's *actual* dimensions (not the requested face size) so
		// UVs stay correct even if the engine pads a non-pow2 render target.
		pRenderContext->DrawScreenSpaceRectangle(
			m_pFaceMaterials[i],
			iX, iY, iTile, iTile,
			0, 0, m_targetW[i], m_targetH[i],
			m_pFaceTextures[i]->GetActualWidth(), m_pFaceTextures[i]->GetActualHeight(),
			nullptr, 1, 1
		);
	}

	pRenderContext->Release();

	// Windowed averages: raw per-frame ms values jitter too much to read, so
	// every stat accumulates each frame and the *displayed* numbers only
	// refresh twice a second with the window's mean. Per-face values include
	// the frames a face was skipped (0 ms), so they read as the amortized
	// per-frame cost - the number the stagger knobs actually move.
	struct SAvg
	{
		float m_flSum = 0.f; int m_nSamples = 0; float m_flAvg = 0.f;
		float m_flMaxAccum = 0.f, m_flMax = 0.f; // window worst-case (spike finder)
		void Add(float v) { m_flSum += v; m_nSamples++; if (v > m_flMaxAccum) m_flMaxAccum = v; }
		void Flush()
		{
			m_flAvg = m_nSamples ? m_flSum / m_nSamples : 0.f; m_flSum = 0.f; m_nSamples = 0;
			m_flMax = m_flMaxAccum; m_flMaxAccum = 0.f;
		}
	};
	static SAvg s_tFace[FACE_COUNT], s_tCapture, s_tComposite, s_tMain, s_tScene, s_tViewmodel, s_tFaces, s_tFrame;
	static SAvg s_tProf[PROF_COUNT][CTX_COUNT], s_tModelCount[CTX_COUNT];
	static SAvg s_tFaceModels[FACE_COUNT], s_tFaceAge[FACE_COUNT], s_tW2S, s_tW2SMs, s_tMeshBuild;
	static float s_flRebuildRate = 0.f;
	static double s_flLastFrame = 0.0, s_flLastFlush = 0.0;
	static bool s_bCheap = false, s_bSkipped = false;

	const double flNow = SDK::PlatFloatTime();
	if (s_flLastFrame > 0.0)
	{
		const float flDt = float(flNow - s_flLastFrame);
		if (flDt > 0.f && flDt < 1.f)
			s_tFrame.Add(flDt * 1000.f);
	}
	s_flLastFrame = flNow;

	for (int i = 0; i < FACE_COUNT; i++)
	{
		s_tFace[i].Add(m_flFaceMs[i]);
		s_tFaceModels[i].Add(float(m_nFaceModelsFrame[i]));
		if (m_bFaceCapValid[i])
			s_tFaceAge[i].Add(float(m_uCaptureFrame - m_uFaceCapFrame[i]));
	}
	s_tCapture.Add(m_lastFrame.capture);
	s_tComposite.Add(m_lastFrame.composite);
	s_tMeshBuild.Add(m_lastFrame.mesh);
	s_tMain.Add(m_lastFrame.main);
	s_tScene.Add(m_lastFrame.scene);
	s_tViewmodel.Add(m_lastFrame.viewmodel);
	s_tFaces.Add(float(m_nFacesCaptured));
	s_tW2S.Add(float(m_nW2SFrame));
	s_tW2SMs.Add(m_flW2SFrameMs);
	for (int s = 0; s < PROF_COUNT; s++)
		for (int c = 0; c < CTX_COUNT; c++)
			s_tProf[s][c].Add(m_flProfFrame[s][c]);
	for (int c = 0; c < CTX_COUNT; c++)
		s_tModelCount[c].Add(float(m_nProfModelsFrame[c]));

	if (s_flLastFlush <= 0.0 || flNow - s_flLastFlush > 0.5)
	{
		for (int i = 0; i < FACE_COUNT; i++)
		{
			s_tFace[i].Flush(); s_tFaceModels[i].Flush(); s_tFaceAge[i].Flush();
		}
		s_tCapture.Flush(); s_tComposite.Flush(); s_tMeshBuild.Flush(); s_tMain.Flush();
		s_tScene.Flush(); s_tViewmodel.Flush(); s_tFaces.Flush(); s_tFrame.Flush(); s_tW2S.Flush(); s_tW2SMs.Flush();
		for (int s = 0; s < PROF_COUNT; s++)
			for (int c = 0; c < CTX_COUNT; c++)
				s_tProf[s][c].Flush();
		for (int c = 0; c < CTX_COUNT; c++)
			s_tModelCount[c].Flush();
		s_bCheap = m_lastFrame.cheap;
		s_bSkipped = m_lastFrame.skipped;
		// Drain the rebuild counter into a rate over the window just closed.
		const float flWindow = float(flNow - s_flLastFlush);
		s_flRebuildRate = s_flLastFlush > 0.0 && flWindow > 0.f ? m_nMeshRebuilds / flWindow : 0.f;
		m_nMeshRebuilds = 0;
		s_flLastFlush = flNow;
	}

	const auto& fFont = H::Fonts.GetFont(FONT_INDICATORS);
	const Color_t tText = { 255, 255, 255, 255 };
	const Color_t tOutline = { 0, 0, 0, 255 };
	int iY = iPad * 3 + iTile * 2 + 8; // below the 3x2 tile grid
	const int iLine = H::Draw.GetTextSize("W", fFont).y + 2;
	const auto Line = [&](const std::string& sText)
	{
		H::Draw.StringOutlined(fFont, iPad, iY, tText, tOutline, ALIGN_TOPLEFT, sText.c_str());
		iY += iLine;
	};

	Line(std::format("{} rig {}x{}, {:.1f} face(s)/frame, {:.0f} fps ({:.2f} ms avg, {:.2f} max)",
		m_bWideRig ? "wide" : "cube", m_iFaceW, m_iFaceH, s_tFaces.m_flAvg,
		s_tFrame.m_flAvg > 0.f ? 1000.f / s_tFrame.m_flAvg : 0.f, s_tFrame.m_flAvg, s_tFrame.m_flMax));

	// Settings echo, so a screenshot of the overlay is self-describing.
	Line(std::format("fov {:.0f} (actual {:.1f})  quality {:.2f}  stagger {}/{} (front {})  cheap periphery {}",
		CurrentFov(), m_displayFov, Vars::Visuals::UI::FlexFOVQuality.Value,
		Vars::Visuals::UI::FlexFOVStagger.Value,
		Vars::Visuals::UI::FlexFOVPeripheryInterval.Value,
		Vars::Visuals::UI::FlexFOVStaggerFront.Value ? "on" : "off",
		Vars::Visuals::UI::FlexFOVCheapPeriphery.Value ? "on" : "off"));

	// Main pass: "full" is the normal render; "replaced" is the scene-stripped
	// pass under the composite - "scene skipped" when the ViewDrawScene hook
	// cut the scene's CPU setup out, "cvars only" on the fallback path. The
	// scene share is what the skip removes (only measurable while not skipped).
	const char* szMode = !s_bCheap ? "full" : s_bSkipped ? "replaced, scene skipped" : "replaced, cvars only";
	Line(s_bSkipped
		? std::format("main {:.2f} ms ({})", s_tMain.m_flAvg, szMode)
		: std::format("main {:.2f} ms ({})  scene {:.2f} ms", s_tMain.m_flAvg, szMode, s_tScene.m_flAvg));

	static const char* cube[FACE_COUNT] = { "F", "B", "L", "R", "U", "D" };
	static const char* wide[FACE_COUNT] = { "R", "L", "-", "-", "-", "-" };
	const auto s_szFaceShort = m_bWideRig && WideYawDeg(m_flFovX) > 0 ? wide : cube;
	std::string sFaces;
	for (int i = 0; i < FACE_COUNT; i++)
	{
		if (!m_pFaceMaterials[i])
			continue;
		sFaces += std::format("{}{} {}", sFaces.empty() ? "" : "  ", s_szFaceShort[i],
			s_tFace[i].m_flAvg > 0.f ? std::format("{:.2f}", s_tFace[i].m_flAvg) : std::string("-"));
	}
	Line(std::format("capture {:.2f} ms  [{}]", s_tCapture.m_flAvg, sFaces));

	// Per-face capture frusta (h x v degrees) so the tight-faces narrowing is
	// verifiable in-game: full faces read 130x130 (cube) / 130x145 (wide).
	if (Vars::Visuals::UI::FlexFOVTightFaces.Value)
	{
		std::string sTight;
		for (int i = 0; i < FACE_COUNT; i++)
		{
			if (!m_pFaceMaterials[i] || !m_bFaceCapValid[i])
				continue;
			sTight += std::format("{}{} {:.0f}x{:.0f}", sTight.empty() ? "" : "  ", s_szFaceShort[i],
				2.f * std::atan(m_tFaceCapFrustum[i].m_flTanX) / FLEXFOV_DEG2RAD,
				2.f * std::atan(m_tFaceCapFrustum[i].m_flTanY) / FLEXFOV_DEG2RAD);
		}
		Line(std::format("tight frusta  [{}]", sTight));
	}

	// Per-face freshness and entity load: "age" is the mean staleness in frames
	// (0 = refreshed every frame; the stagger budget is what raises it), "mdl"
	// the mean model draws the face's scene pass issued - the face to optimize
	// is the one with a big mdl count that cheap-periphery/stagger isn't
	// touching. "off" = the composite mesh never samples the face at this fov.
	std::string sAges;
	for (int i = 0; i < FACE_COUNT; i++)
	{
		if (!m_pFaceMaterials[i])
			continue;
		std::string sVal;
		if (m_bComposite && !m_bFaceNeeded[i])
			sVal = "off";
		else if (!m_bFaceCapValid[i])
			sVal = "-";
		else
			sVal = std::format("{:.1f}/{:.0f}", s_tFaceAge[i].m_flAvg, s_tFaceModels[i].m_flAvg);
		sAges += std::format("{}{} {}", sAges.empty() ? "" : "  ", s_szFaceShort[i], sVal);
	}
	Line(std::format("age(frames)/models  [{}]", sAges));

	Line(std::format("composite {:.2f} ms (mesh build {:.2f} ms)  viewmodel {:.2f} ms",
		s_tComposite.m_flAvg, s_tMeshBuild.m_flAvg, s_tViewmodel.m_flAvg));

	// Composite mesh shape: where the triangles went (fewer faces = fewer scene
	// passes), the dynamic-mesh chunk count, and how often the buckets rebuilt -
	// ~fps while staggered+turning is expected, ~0 when the camera is still;
	// a nonzero rate while stationary means a cache param is oscillating.
	if (m_bPaintedComposite)
	{
		int nTris = 0;
		std::string sTris;
		for (int i = 0; i < FACE_COUNT; i++)
		{
			nTris += m_nCompTris[i];
			if (m_nCompTris[i])
				sTris += std::format("{}{} {}", sTris.empty() ? "" : "  ", s_szFaceShort[i], m_nCompTris[i]);
		}
		Line(std::format("mesh {} tris [{}]  {} chunk(s)  rebuilds {:.0f}/s ({:.2f} ms peak)",
			nTris, sTris, m_nCompChunks, s_flRebuildRate, s_tMeshBuild.m_flMax));
	}

	// Overlay reprojection load (SDK::W2S routed through CFlexFOV::WorldToScreen)
	// and live face color memory. RGB888 RTs pad
	// to 32bpp on the GPU; mipmapped faces (quality > 0.6) cost an extra third.
	size_t uRTBytes = 0;
	int nLive = 0;
	for (int i = 0; i < FACE_COUNT; i++)
	{
		if (!m_pFaceTextures[i])
			continue;
		uRTBytes += size_t(m_pFaceTextures[i]->GetActualWidth()) * m_pFaceTextures[i]->GetActualHeight() * 4;
		nLive++;
	}
	if (m_bMipmaps)
		uRTBytes += uRTBytes / 3;
	Line(std::format("w2s {:.0f} calls/frame ({:.3f} ms, {:.0f} ns/call, seed table {})  live face color ~{:.0f} MiB ({} faces)",
		s_tW2S.m_flAvg, s_tW2SMs.m_flAvg, s_tW2S.m_flAvg > 0.f ? s_tW2SMs.m_flAvg * 1e6f / s_tW2S.m_flAvg : 0.f,
		m_tLensLut.valid ? "ready" : m_tLensLut.building ? "pending" : "not needed",
		uRTBytes / (1024.0 * 1024.0), nLive));
	Line(std::format("status: {}", StatusText()));

	// Disposal: everything still waiting to be freed, and how drains went.
	// Healthy: counts return to 0 within ~16 frames of a resize or reload.
	// "deferred" climbing with no "drained" means the locked context is still
	// queued; "fallback" then releases aged textures/materials anyway.
	{
		size_t uRetiredBytes = 0;
		int nTex = 0, nMat = 0;
		for (const auto& r : m_vRetired)
		{
			uRetiredBytes += r.m_uBytes;
			nTex += r.m_pTexture != nullptr;
			nMat += r.m_pMaterial != nullptr;
		}
		unsigned uOldest = 0;
		if (!m_vRetired.empty()) uOldest = std::max(uOldest, m_retireTick - m_vRetired.front().m_uFrame);
		if (!m_vRetiredMeshes.empty()) uOldest = std::max(uOldest, m_retireTick - m_vRetiredMeshes.front().m_uFrame);
		const auto& st = m_retireStats;
		Line(std::format("retired {} tex, {} mat, {} mesh (~{:.0f} MiB color), oldest {} f",
			nTex, nMat, m_vRetiredMeshes.size(), uRetiredBytes / (1024.0 * 1024.0), uOldest));
		Line(std::format("drains {} ok / {} deferred / {} fallback of {}  freed {} tex {} mat {} mesh  alloc fails {}/{}",
			st.drained, st.deferred, st.fallback, st.attempts,
			st.releasedTextures, st.releasedMaterials, st.destroyedMeshes, m_allocFailures, m_stageFailures));
	}

	Line(std::format("capture + main incl. paint {:.2f} ms",
		s_tCapture.m_flAvg + s_tMain.m_flAvg));

	// Scene-stage breakdown (the mini-vprof buckets), one row per stage with
	// per-context columns, sorted by total cost so the top row is the thing to
	// optimize next. "scene other" is the ViewDrawScene remainder no stage hook
	// accounts for; "models" runs inside world/translucent (a breakdown, not an
	// addition), so it's listed last with its draw counts instead of sorted in.
	iY += iLine / 2;
	Line("stage ms: main / faces / aux");

	struct SRow { const char* m_szName; const SAvg* m_pCtx; };
	SRow tRows[] =
	{
		{ "world", s_tProf[PROF_WORLD] },
		{ "translucent", s_tProf[PROF_TRANSLUCENT] },
		{ "3d skybox", s_tProf[PROF_SKY3D] },
		{ "scene other", nullptr }, // computed below
	};
	float flOther[CTX_COUNT];
	for (int c = 0; c < CTX_COUNT; c++)
		flOther[c] = std::max(0.f, s_tProf[PROF_SCENE][c].m_flAvg - s_tProf[PROF_WORLD][c].m_flAvg
			- s_tProf[PROF_TRANSLUCENT][c].m_flAvg - s_tProf[PROF_SKY3D][c].m_flAvg);

	const auto Cell = [](float flMs) {
		return flMs >= 0.005f ? std::format("{:.2f}", flMs) : std::string("-");
	};
	const auto RowTotal = [&](const SRow& tRow) {
		float flTotal = 0.f;
		for (int c = 0; c < CTX_COUNT; c++)
			flTotal += tRow.m_pCtx ? tRow.m_pCtx[c].m_flAvg : flOther[c];
		return flTotal;
	};
	std::sort(std::begin(tRows), std::end(tRows),
		[&](const SRow& a, const SRow& b) { return RowTotal(a) > RowTotal(b); });

	for (const auto& tRow : tRows)
	{
		std::string sCells;
		for (int c = 0; c < CTX_COUNT; c++)
			sCells += std::format("{}{}", c ? " / " : "", Cell(tRow.m_pCtx ? tRow.m_pCtx[c].m_flAvg : flOther[c]));
		Line(std::format("{:<12} {}  ({:.2f})", tRow.m_szName, sCells, RowTotal(tRow)));
	}

	std::string sModelCells, sModelCounts;
	for (int c = 0; c < CTX_COUNT; c++)
	{
		sModelCells += std::format("{}{}", c ? " / " : "", Cell(s_tProf[PROF_MODELS][c].m_flAvg));
		sModelCounts += std::format("{}{:.0f}", c ? "/" : "", s_tModelCount[c].m_flAvg);
	}
	Line(std::format("{:<12} {}  ({} draws, inside world+transl)", "models", sModelCells, sModelCounts));
}

// Topology is owned by the lens plan. Coverage tests guarantee each stale
// capture still contains its assigned triangles. Fold camera rotation and
// projection into three vectors, updating only changed UVs before scene skip.
bool CFlexFOV::PrepareMesh()
{
	auto ctx = I::MaterialSystem->GetRenderContext();
	if (!ctx) return false;
	int w = 0, h = 0;
	ctx->GetWindowSize(w, h);
	int screenW = 0, screenH = 0;
	I::MatSystemSurface->GetScreenSize(screenW, screenH);
	bool ready = w > 0 && h > 0 && w == screenW && h == screenH && w == m_tViewSetup.width
		&& h == m_tViewSetup.height && ctx->GetMaxIndicesToRender() >= 3;
	for (int i = 0; ready && i < FACE_COUNT; ++i)
		if (!m_mesh[i].indices.empty())
			ready = m_bFaceCapValid[i] && m_pFaceMaterials[i] && ctx->GetMaxVerticesToRender(m_pFaceMaterials[i]) >= 3;
	ctx->Release();
	if (!ready) return false;

	const double start = SDK::PlatFloatTime();
	const bool reset = w != m_meshW || h != m_meshH || m_meshPlan != m_uPlanGen;
	if (reset) RetireCompMeshes();
	bool changed = reset;
	int total = 0;
	for (int i = 0; i < FACE_COUNT; ++i)
	{
		auto& mesh = m_mesh[i];
		m_nCompTris[i] = static_cast<int>(mesh.indices.size()) / 3;
		total += m_nCompTris[i];
		if (mesh.indices.empty()) continue;
		const auto& fr = m_tFaceCapFrustum[i];
		const bool aligned = m_uFaceCapFrame[i] == m_uCaptureFrame
			|| (m_vFaceCapFwd[i] == m_vViewFwd && m_vFaceCapUp[i] == m_vViewUp);
		const auto fold = [&](const Vec3& b)
		{
			if (aligned) return b;
			const Vec3 world = m_vFaceCapRight[i] * b.x + m_vFaceCapUp[i] * b.y - m_vFaceCapFwd[i] * b.z;
			return Vec3(world.Dot(m_vViewRight), world.Dot(m_vViewUp), -world.Dot(m_vViewFwd));
		};
		bool dirty = false;
		if (!mesh.Update(m_vPlanRays, fold(fr.m_vFwd), fold(fr.m_vRight) / fr.m_flTanX,
			fold(fr.m_vUp) / fr.m_flTanY, dirty))
		{
			m_meshPlan = 0;
			return false;
		}
		if (dirty)
		{
			RetireCompMeshes(i);
			changed = true;
		}
		else if (!reset && m_stableFrames[i] < COMP_BAKE_STABLE_FRAMES)
			++m_stableFrames[i];
	}
	if (!total) return false;
	m_meshPlan = m_uPlanGen;
	m_meshW = w;
	m_meshH = h;
	if (changed)
	{
		++m_nMeshRebuilds;
		m_flMeshBuildMs = float((SDK::PlatFloatTime() - start) * 1000.0);
	}
	return true;
}

bool CFlexFOV::EnsureStage()
{
	const int w = m_meshW, h = m_meshH;
	if (w <= 0 || h <= 0) return false;
	if (m_stageTexture && !m_stageTexture->IsError() && !IsErrorMaterial(m_stageMaterial)
		&& m_stageTexture->GetActualWidth() == w && m_stageTexture->GetActualHeight() == h)
		return true;

	RetireResource(m_stageMaterial, m_stageTexture);
	m_stageMaterial = nullptr;
	m_stageTexture = nullptr;
	const double now = SDK::PlatFloatTime();
	if (now < m_nextStage) return false;
	// Pessimistically count this attempt; success below clears it.
	m_nextStage = now + RetryDelay(++m_stageFailures);
	static unsigned generation = 0;
	char name[64];
	snprintf(name, sizeof(name), "FlexFOV_Stage_%u", ++generation);
	I::MaterialSystem->BeginRenderTargetAllocation();
	auto texture = I::MaterialSystem->CreateNamedRenderTargetTextureEx(name, w, h, RT_SIZE_LITERAL,
		IMAGE_FORMAT_RGB888, MATERIAL_RT_DEPTH_NONE, TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT, 0);
	if (texture) texture->IncrementReferenceCount();
	I::MaterialSystem->EndRenderTargetAllocation();
	if (!texture) return false;
	if (texture->IsError() || !texture->IsRenderTarget() || texture->GetActualWidth() != w || texture->GetActualHeight() != h)
	{
		RetireResource(nullptr, texture);
		return false;
	}
	auto kv = new KeyValues("UnlitGeneric");
	kv->SetString("$basetexture", name);
	kv->SetInt("$ignorez", 1);
	kv->SetInt("$nofog", 1);
	auto material = F::Materials.Create(name, kv);
	if (IsErrorMaterial(material))
	{
		RetireResource(material, texture);
		return false;
	}
	m_stageMaterial = material;
	m_stageTexture = texture;
	m_nextStage = 0;
	m_stageFailures = 0;
	return true;
}

bool CFlexFOV::PresentStage()
{
	if (!m_staged || !m_bFrameReady || !m_bComposite || m_bDrawing || !m_stageTexture || m_stageTexture->IsError()
		|| IsErrorMaterial(m_stageMaterial) || !I::EngineClient->IsInGame()) return false;
	auto ctx = I::MaterialSystem->GetRenderContext();
	if (!ctx) return false;
	int x = 0, y = 0, w = 0, h = 0, sw = 0, sh = 0;
	ctx->GetViewport(x, y, w, h);
	ctx->GetWindowSize(sw, sh);
	const bool valid = !x && !y && w == m_meshW && h == m_meshH && sw == w && sh == h
		&& w == m_stageTexture->GetActualWidth() && h == m_stageTexture->GetActualHeight()
		&& ctx->GetMaxVerticesToRender(m_stageMaterial) >= 4 && ctx->GetMaxIndicesToRender() >= 6;
	if (valid)
		ctx->DrawScreenSpaceRectangle(m_stageMaterial, 0, 0, w, h, 0, 0, w - 1.f, h - 1.f, w, h, nullptr, 1, 1);
	ctx->Release();
	return valid;
}

bool CFlexFOV::TryReplaceScene(const CViewSetup& view)
{
	if (!m_replacePending || m_bDrawing) return false;
	m_replacePending = false;
	if (view.x || view.y || view.width != m_meshW || view.height != m_meshH)
	{
		m_staged = false;
		Fallback(FB_VIEWPORT);
		return false;
	}
	if (!ShouldReplaceView() || !PresentStage())
	{
		m_staged = false;
		return false;
	}
	m_bPaintedComposite = true;
	BeginCheapMainView();
	return true;
}

void CFlexFOV::DrawComposite()
{
	// Reapply after post-processing, or present here for a full main pass.
	if (H::Draw.m_nScreenW == m_meshW && H::Draw.m_nScreenH == m_meshH && PresentStage())
		m_bPaintedComposite = true;
}

void CFlexFOV::StageComposite()
{
	m_staged = false;
	if (!m_bComposite || !m_bFrameReady || !I::EngineClient->IsInGame() || !EnsureStage()) return;
	const double flCompositeStart = SDK::PlatFloatTime();
	auto pRenderContext = I::MaterialSystem->GetRenderContext();
	if (!pRenderContext) return;
	int sw = 0, sh = 0;
	pRenderContext->GetWindowSize(sw, sh);
	if (sw != m_meshW || sh != m_meshH)
	{
		pRenderContext->Release();
		return;
	}
	m_nCompChunks = 0;
	size_t submitted = 0, expected = 0;
	for (const auto& mesh : m_mesh) expected += mesh.indices.size();

	// Partial draws must never touch the main framebuffer.
	pRenderContext->PushRenderTargetAndViewport(m_stageTexture, 0, 0, sw, sh);
	if (pRenderContext->GetRenderTarget() != m_stageTexture)
	{
		pRenderContext->PopRenderTargetAndViewport();
		pRenderContext->Release();
		return;
	}
	// Identity model/view/projection so vertex positions are clip coords.
	pRenderContext->MatrixMode(MATERIAL_PROJECTION);
	pRenderContext->PushMatrix();
	pRenderContext->LoadIdentity();
	pRenderContext->MatrixMode(MATERIAL_VIEW);
	pRenderContext->PushMatrix();
	pRenderContext->LoadIdentity();
	pRenderContext->MatrixMode(MATERIAL_MODEL);
	pRenderContext->PushMatrix();
	pRenderContext->LoadIdentity();

	// D3D9 half-pixel convention: raw clip coords land half a pixel right/down
	// of the pixel grid, so a [-1,1] mesh leaves the top row and left column
	// uncovered (a 1px seam of the pass underneath). Nudge every vertex half a
	// pixel up-left (clip y is up = screen top) so the mesh covers row 0/col 0.
	const float flHalfPxX = sw > 0 ? 1.f / sw : 0.f;
	const float flHalfPxY = sh > 0 ? 1.f / sh : 0.f;

	// Vertex/index fill shared by the dynamic and retained (static) mesh paths.
	const auto FillVerts = [flHalfPxX, flHalfPxY](MeshDesc_t& desc, const std::vector<FVert>& vBucket, const std::vector<unsigned short>& indices)
	{
		if (!desc.m_pPosition || !desc.m_pTexCoord[0] || !desc.m_pIndices || desc.m_nFirstVertex < 0
			|| (desc.m_VertexSize_Color && !desc.m_pColor)
			|| size_t(desc.m_nFirstVertex) + vBucket.size() > 65536u)
			return false;
		for (size_t n = 0; n < vBucket.size(); n++)
		{
			const FVert& fv = vBucket[n];

			float* pPos = reinterpret_cast<float*>(reinterpret_cast<unsigned char*>(desc.m_pPosition) + n * desc.m_VertexSize_Position);
			pPos[0] = fv.x - flHalfPxX; pPos[1] = fv.y + flHalfPxY; pPos[2] = fv.z;

			float* pUV = reinterpret_cast<float*>(reinterpret_cast<unsigned char*>(desc.m_pTexCoord[0]) + n * desc.m_VertexSize_TexCoord[0]);
			pUV[0] = fv.u; pUV[1] = fv.v;

			if (desc.m_VertexSize_Color)
			{
				unsigned char* pCol = desc.m_pColor + n * desc.m_VertexSize_Color;
				pCol[0] = pCol[1] = pCol[2] = pCol[3] = 255;
			}

		}
		for (size_t n = 0; n < indices.size(); ++n)
			desc.m_pIndices[n] = static_cast<unsigned short>(desc.m_nFirstVertex + indices[n]);
		return true;
	};

	// Retain stable buckets independently. A failed allocation only delays
	// further bakes. Valid static meshes remain usable during the cooldown.
	for (int f = 0; f < FACE_COUNT; ++f)
	{
		IMaterial* pMat = m_pFaceMaterials[f];
		if (m_mesh[f].indices.empty()) continue;
		if (IsErrorMaterial(pMat) || m_mesh[f].vertices.empty()) break;
		if (!m_pCompMesh[f] && m_stableFrames[f] >= COMP_BAKE_STABLE_FRAMES && flCompositeStart >= m_nextBake)
		{
			// A 96 grid needs at most 9,409 shared vertices and 55,296 indices
			// per face, within the 16-bit index address range.
			const int nTotal = static_cast<int>(m_mesh[f].vertices.size());
			IMesh* pMesh = pRenderContext->CreateStaticMesh(pMat->GetVertexFormat(), "FlexFOV_Composite", pMat);
			if (pMesh)
			{
				pMesh->SetPrimitiveType(MATERIAL_TRIANGLES);
				MeshDesc_t desc{};
				const int ni = static_cast<int>(m_mesh[f].indices.size());
				pMesh->LockMesh(nTotal, ni, desc);
				if (FillVerts(desc, m_mesh[f].vertices, m_mesh[f].indices))
				{
					pMesh->UnlockMesh(nTotal, ni, desc);
					m_pCompMesh[f] = pMesh;
				}
				else
				{
					pMesh->UnlockMesh(0, 0, desc);
					m_vRetiredMeshes.push_back({ pMesh, m_retireTick });
				}
			}
			if (!m_pCompMesh[f]) m_nextBake = flCompositeStart + 1.0;
		}
		pRenderContext->Bind(pMat);
		if (m_pCompMesh[f])
		{
			m_pCompMesh[f]->Draw();
			submitted += m_mesh[f].indices.size();
			++m_nCompChunks;
			continue;
		}

		const int nMaxVerts = std::min(pRenderContext->GetMaxVerticesToRender(pMat), 65535);
		const int nMaxIndices = pRenderContext->GetMaxIndicesToRender();
		if (nMaxVerts < 3 || nMaxIndices < 3)
			continue;

		if (m_mesh[f].vertices.size() <= size_t(nMaxVerts) && m_mesh[f].indices.size() <= size_t(nMaxIndices))
		{
			IMesh* mesh = pRenderContext->GetDynamicMesh(true, nullptr, nullptr, pMat);
			if (!mesh) break;
			mesh->SetPrimitiveType(MATERIAL_TRIANGLES);
			MeshDesc_t desc{};
			const int nv = int(m_mesh[f].vertices.size()), ni = int(m_mesh[f].indices.size());
			mesh->LockMesh(nv, ni, desc);
			if (!FillVerts(desc, m_mesh[f].vertices, m_mesh[f].indices))
			{
				mesh->UnlockMesh(0, 0, desc);
				break;
			}
			mesh->UnlockMesh(nv, ni, desc);
			mesh->Draw();
			submitted += ni;
			++m_nCompChunks;
			continue;
		}

		// Remap each chunk's shared vertices into the dynamic allocation.
		// Reused capacity avoids allocations while turning. Both limits are
		// independent: indices can outnumber vertices by almost six to one.
		static std::vector<FVert> chunkVertices;
		static std::vector<unsigned short> chunkIndices;
		static std::vector<int> remap;
		size_t base = 0;
		while (base < m_mesh[f].indices.size())
		{
			BuildMeshChunk(m_mesh[f].vertices, m_mesh[f].indices, base, nMaxVerts, nMaxIndices, chunkVertices, chunkIndices, remap);
			IMesh* pMesh = pRenderContext->GetDynamicMesh(true, nullptr, nullptr, pMat);
			if (!pMesh) break;
			pMesh->SetPrimitiveType(MATERIAL_TRIANGLES);
			m_nCompChunks++;
			MeshDesc_t desc{};
			const int nv = static_cast<int>(chunkVertices.size()), ni = static_cast<int>(chunkIndices.size());
			pMesh->LockMesh(nv, ni, desc);
			if (!FillVerts(desc, chunkVertices, chunkIndices))
			{
				pMesh->UnlockMesh(0, 0, desc);
				break;
			}
			pMesh->UnlockMesh(nv, ni, desc);
			pMesh->Draw();
			submitted += ni;
		}
	}

	pRenderContext->MatrixMode(MATERIAL_PROJECTION);
	pRenderContext->PopMatrix();
	pRenderContext->MatrixMode(MATERIAL_VIEW);
	pRenderContext->PopMatrix();
	pRenderContext->MatrixMode(MATERIAL_MODEL);
	pRenderContext->PopMatrix();
	pRenderContext->PopRenderTargetAndViewport();
	pRenderContext->Release();

	m_flCompositeMs = float((SDK::PlatFloatTime() - flCompositeStart) * 1000.0);
	m_staged = m_bFrameReady && m_stageTexture && expected > 0 && expected == submitted;
}

// The composite covers every pixel of the main pass, including its viewmodels
// (and the cheap pass strips r_drawviewmodel anyway), so redraw them here on
// top of the composite at their native rectilinear projection - visually
// correct too, since viewmodels shouldn't take part in the globe warp. Depth is
// cleared first: the backbuffer depth still holds whatever the main pass left
// (composite draws with $ignorez), and viewmodels render in the near depth
// range expecting a fresh buffer.
void CFlexFOV::DrawViewmodel()
{
	m_flViewmodelMs = 0.f;
	static auto CViewRender_DrawViewModels = U::Hooks.m_mHooks["CViewRender_DrawViewModels"];
	if (!m_bPaintedComposite || !m_bViewSetupValid || !CViewRender_DrawViewModels)
		return;
	const double flStart = SDK::PlatFloatTime();

	auto pRenderContext = I::MaterialSystem->GetRenderContext();
	if (!pRenderContext) return;
	pRenderContext->ClearBuffers(false, true, false);
	pRenderContext->Release();

	// This runs inside the cheap main pass, where BeginCheapMainView zeroed the
	// scene cvars - and DrawViewModels re-checks them internally: its
	// ShouldDrawViewModel gate needs r_drawviewmodel AND (via ShouldDrawEntities)
	// r_drawentities, so both must be forced back on or nothing draws.
	static auto r_drawviewmodel = H::ConVars.FindVar("r_drawviewmodel");
	static auto r_drawentities = H::ConVars.FindVar("r_drawentities");
	const int iOldViewmodel = r_drawviewmodel ? r_drawviewmodel->GetInt() : 1;
	const int iOldEntities = r_drawentities ? r_drawentities->GetInt() : 1;
	if (r_drawviewmodel && !iOldViewmodel)
		r_drawviewmodel->SetValue(1);
	if (r_drawentities && !iOldEntities)
		r_drawentities->SetValue(1);

	CViewRender_DrawViewModels->Call<void>(I::ViewRender, m_tViewSetup, true);

	if (r_drawviewmodel && !iOldViewmodel)
		r_drawviewmodel->SetValue(iOldViewmodel);
	if (r_drawentities && !iOldEntities)
		r_drawentities->SetValue(iOldEntities);

	m_flViewmodelMs = float((SDK::PlatFloatTime() - flStart) * 1000.0);
}

// Forward flex-FOV projection used by SDK::W2S while the composite is active.
// world point -> view-local ray -> forward Panini/Mercator -> clip -> pixel.
bool CFlexFOV::WorldToScreen(const Vec3& vWorld, Vec3& vScreen, bool bAlways, bool forBounds)
{
	m_nW2SAccum++; // overlay reprojection load, shown by the debug overlay
	vScreen = Vec3();
	// Inclusive time per call, only while the debug overlay reads it.
	struct Timer
	{
		float* out; double start;
		Timer(float* o) : out(o), start(o ? SDK::PlatFloatTime() : 0.0) {}
		~Timer() { if (out) *out += float((SDK::PlatFloatTime() - start) * 1000.0); }
	} timer(Vars::Visuals::UI::FlexFOVDebug.Value ? &m_flW2SAccumMs : nullptr);

	// Ray from the (snapshotted) eye to the target, in the cached view basis.
	Vec3 vDir = vWorld - m_vEyeOrigin;
	const float flLenSqr = Dot3(vDir, vDir);
	if (flLenSqr < 1e-8f) // (1e-4)^2
		return false;
	// One reciprocal, folded into the basis dots below (was 3 divides on vDir).
	const float flInvLen = 1.f / std::sqrt(flLenSqr);

	// Native flex-fov frame: fx = right, fy = up, fz = forward (forward = +z).
	const float fx = Dot3(vDir, m_vViewRight) * flInvLen;
	const float fy = Dot3(vDir, m_vViewUp) * flInvLen;
	const float fz = Dot3(vDir, m_vViewFwd) * flInvLen;

	float sx = 0.f, sy = 0.f;
	if (ForwardProject(Vec3(fx, fy, fz), m_tLens, sx, sy, &m_tLensLut))
	{
		const float cx = sx;                 // clip x (-1..1)
		const float cy = sy * m_flAspect;    // undo ScreenToRay's cy/aspect
		// clip -> pixel, matching SDK::W2S's screen convention (y down).
		vScreen.x = (0.5f + 0.5f * cx) * H::Draw.m_nScreenW;
		vScreen.y = (0.5f - 0.5f * cy) * H::Draw.m_nScreenH;
		// Preserve projectable off-screen points for partial bounds.
		return forBounds || (std::fabs(cx) <= 1.000002f && std::fabs(cy) <= 1.000002f);
	}

	// Behind / outside the projectable domain. For bAlways (offscreen arrows) emit
	// a best-effort off-screen direction from the raw angles so the arrow still points.
	if (bAlways)
	{
		const float flLon = std::atan2(fx, fz);
		const float flLat = std::asin(std::clamp(fy, -0.9999f, 0.9999f));
		const float flHalf = std::max(m_flFovX, 1.f) * (3.14159265f / 180.f) * 0.5f;
		const float cx = std::clamp(flLon / flHalf, -8.f, 8.f);
		const float cy = std::clamp(flLat / flHalf * m_flAspect, -8.f, 8.f);
		vScreen.x = (0.5f + 0.5f * cx) * H::Draw.m_nScreenW;
		vScreen.y = (0.5f - 0.5f * cy) * H::Draw.m_nScreenH;
	}
	return false;
}

// Whether the face currently being captured (m_bDrawing) can possibly see a
// point, with slack for the entity's own extent. Everything the per-face chams /
// glow passes draw is 2+ model draws per entity per face, and at wide fov half
// the set is behind any given face - so this is the cull that decides how much
// work a face pass does, and how tight it is shows up directly in DrawModel.
//
// Sphere against the frustum's four side planes. Every plane passes through the
// eye, so a plane's signed distance is just (fwd*tan -/+ off-axis) scaled by
// 1/sqrt(1+tan^2); the sphere is rejected once that falls below -radius. Folding
// the +/- pair into one |.| leaves 3 dots and 2 compares, and the behind-the-face
// case needs no separate test (a point far enough back fails both axes).
// Conservative only in the corners - a sphere can sit outside the pyramid while
// still within reach of two planes - so it never culls something visible.
//
// This replaced a cone circumscribing the frustum, which was looser (77% more
// solid angle on a tight 64x124 deg side face) and degenerated when the extent
// approached the distance, because its asin slack saturated at 90 degrees -
// callers with a large extent had to guard that case by hand. The plane form
// handles it exactly and costs less.
bool CFlexFOV::FaceCanSee(const Vec3& vOrigin, float flExtent)
{
	const Vec3 vDelta = vOrigin - m_vEyeOrigin;
	const float flFwd = vDelta.Dot(m_vCaptureFwd);
	const float flMin = -flExtent;
	if ((flFwd * m_flCaptureTanX - std::fabs(vDelta.Dot(m_vCaptureRight))) * m_flCaptureInvX < flMin)
		return false;
	return (flFwd * m_flCaptureTanY - std::fabs(vDelta.Dot(m_vCaptureUp))) * m_flCaptureInvY >= flMin;
}

// Desired face width. Pixels-per-radian at a face center is
// size * 0.5/tan(faceFov/2), so the wide 130deg faces scale their size up by
// tan(faceFov/2)/tan(ref/2) (~1.96x at 130) to keep the same center fidelity
// the original 95deg screen-height faces had. That extra size is GPU fill,
// which testing showed is free (the cost is CPU per scene pass); the quality
// slider still scales it down for GPU-limited machines.
int CFlexFOV::DesiredFaceSize()
{
	int iScreenW = 0, iScreenH = 0;
	I::MaterialSystem->GetBackBufferDimensions(iScreenW, iScreenH);
	const int iBase = iScreenH > 0 ? iScreenH : 1024;
	const float flFidelity = std::tan(FLEXFOV_FACE_FOV * 0.5f * FLEXFOV_DEG2RAD)
		/ std::tan(FLEXFOV_REF_FACE_FOV * 0.5f * FLEXFOV_DEG2RAD);
	const float quality = Vars::Visuals::UI::FlexFOVQuality.Value;
	const float flQuality = std::isfinite(quality) ? std::clamp(quality, 0.2f, 1.f) : 1.f;
	return std::clamp(static_cast<int>(iBase * flFidelity * flQuality), 256, 4096);
}

void CFlexFOV::ComputeRig(bool& bWide, int& iW, int& iH)
{
	int iScreenW = 0, iScreenH = 0;
	I::MaterialSystem->GetBackBufferDimensions(iScreenW, iScreenH);
	const float flAspect = iScreenH > 0 ? float(iScreenW) / float(iScreenH) : (16.f / 9.f);

	bWide = UseWideRig(CurrentFov(), flAspect)
		&& !(m_bWideRejected && m_tWideRejected == CurrentLensKey(flAspect));
	iW = iH = DesiredFaceSize();
	if (bWide)
	{
		// Square texels at the face center: H/W = tan(vfov/2)/tan(hfov/2)
		// (~1.48). If that overflows the safe RT ceiling, shrink both axes so
		// texels stay square.
		float flW = float(iW);
		float flH = flW * std::tan(FLEXFOV_WIDE_FOV_V * 0.5f * FLEXFOV_DEG2RAD)
			/ std::tan(FLEXFOV_FACE_FOV * 0.5f * FLEXFOV_DEG2RAD);
		if (flH > 4096.f)
		{
			flW *= 4096.f / flH;
			flH = 4096.f;
		}
		iW = static_cast<int>(flW);
		iH = static_cast<int>(flH);
	}
}

void CFlexFOV::Initialize()
{
	ComputeRig(m_bWideRig, m_iFaceW, m_iFaceH);
	m_bMipmaps = std::clamp(Vars::Visuals::UI::FlexFOVQuality.Value, 0.2f, 1.f) > 0.6f;
	m_flNextAllocation = m_nextBake = 0.0;
	m_allocFailures = 0;
	m_flMismatchStart = -1.0;
	m_bRecovery = true;
	m_bFrameReady = false;
	m_bPaintedComposite = false;
	for (int i = 0; i < FACE_COUNT; ++i)
	{
		m_bFaceCapValid[i] = false;
		m_flFaceCostMs[i] = 0.f;
		m_targetW[i] = m_targetH[i] = 0;
	}
	m_bWantDirty = true;
}

bool CFlexFOV::EnsureFaces()
{
	const bool all = !m_bComposite;
	const int nFaces = m_bWideRig ? (WideYawDeg(m_flFovX) > 0.f ? 2 : 1) : FACE_COUNT;
	bool missing = false;
	for (int i = 0; i < nFaces; ++i)
	{
		if (!all && !m_bFaceNeeded[i]) continue;
		// Tiny polar strips have little screen area. Grow immediately once
		// needed and retain the larger size until a rig rebuild to avoid churn.
		const bool polar = !all && !m_bWideRig && (i == FACE_UP || i == FACE_DOWN);
		const bool reducePolar = polar && m_flFaceShare[i] <= 0.02f && m_targetW[i] < m_iFaceW;
		const int w = reducePolar ? std::max(256, m_iFaceW / 2) : m_iFaceW;
		const int h = reducePolar ? std::max(256, m_iFaceH / 2) : m_iFaceH;
		if (w != m_targetW[i] || h != m_targetH[i])
		{
			if (m_pFaceTextures[i] || m_pFaceMaterials[i])
			{
				RetireCompMeshes(i);
				RetireResource(m_pFaceMaterials[i], m_pFaceTextures[i]);
				m_pFaceMaterials[i] = nullptr;
				m_pFaceTextures[i] = nullptr;
			}
			m_targetW[i] = w;
			m_targetH[i] = h;
			m_flFaceCostMs[i] = 0.f;
			m_bFaceCapValid[i] = false;
		}
		missing |= !m_pFaceTextures[i] || !m_pFaceMaterials[i];
	}
	if (!missing) return true;
	const double now = SDK::PlatFloatTime();
	if (now < m_flNextAllocation) return false;
	I::MaterialSystem->BeginRenderTargetAllocation();
	// Generation-suffixed names: the old faces are deliberately kept alive for
	// several frames after a rebuild (see RetireFaces/DrainRetired), and
	// CreateNamedRenderTargetTextureEx resolves by name - a recurring name
	// ("FlexFOV_Front") would hand back the still-alive retired RT of the OLD
	// size while m_iFaceW/H describe the new one, making RenderFace set a
	// viewport larger than the target (crash). A generation counter makes every
	// rebuild's names unique.
	static unsigned int s_uGeneration = 0;
	s_uGeneration++;

	// Auto-mipmap gives the reprojection trilinear filtering where faces are
	// minified toward the composite edges, but regenerates the full mip chain
	// on every face write. At low quality the faces render near/below screen
	// density (little minification anywhere), so drop the mips there and save
	// the per-write regeneration on the GPU-limited machines that slider is for.
	const bool bMipmaps = m_bMipmaps;
	bool complete = true;
	for (int i = 0; i < nFaces; i++)
	{
		if ((!all && !m_bFaceNeeded[i]) || (m_pFaceTextures[i] && m_pFaceMaterials[i]))
			continue;
		// Partial prior allocations are retired before retrying under a fresh name.
		RetireResource(m_pFaceMaterials[i], m_pFaceTextures[i]);
		m_pFaceMaterials[i] = nullptr; m_pFaceTextures[i] = nullptr;
		m_bFaceCapValid[i] = false;
		char szName[64];
		snprintf(szName, sizeof(szName), "%s_g%u_%dx%d", s_szFaceNames[i], s_uGeneration, m_targetW[i], m_targetH[i]);

		if (!m_pFaceTextures[i])
		{
			m_pFaceTextures[i] = I::MaterialSystem->CreateNamedRenderTargetTextureEx(
				szName,
				m_targetW[i],
				m_targetH[i],
				RT_SIZE_LITERAL,
				IMAGE_FORMAT_RGB888,
				// Own depth per face: the fidelity-scaled faces are larger than
				// the screen, so the shared (framebuffer-sized) depth no longer fits.
				MATERIAL_RT_DEPTH_SEPARATE,
				TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT,
				CREATERENDERTARGETFLAGS_HDR | (bMipmaps ? CREATERENDERTARGETFLAGS_AUTOMIPMAP : 0)
			);
			if (!m_pFaceTextures[i])
			{
				complete = false;
				continue;
			}
			m_pFaceTextures[i]->IncrementReferenceCount();
			// The mesh samples the full normalized texture, so padding is
			// just as invalid as an undersized target.
			if (m_pFaceTextures[i]->IsError() || !m_pFaceTextures[i]->IsRenderTarget()
				|| m_pFaceTextures[i]->GetActualWidth() != m_targetW[i] || m_pFaceTextures[i]->GetActualHeight() != m_targetH[i])
			{
				RetireResource(nullptr, m_pFaceTextures[i]);
				m_pFaceTextures[i] = nullptr;
				complete = false;
				continue;
			}
		}

		if (!m_pFaceMaterials[i])
		{
			KeyValues* kv = new KeyValues("UnlitGeneric");
			kv->SetString("$basetexture", szName);
			kv->SetInt("$ignorez", 1);
			kv->SetInt("$nofog", 1);
			kv->SetInt("$nocull", 1);
			m_pFaceMaterials[i] = F::Materials.Create(szName, kv);
			if (IsErrorMaterial(m_pFaceMaterials[i]))
			{
				RetireResource(m_pFaceMaterials[i], m_pFaceTextures[i]);
				m_pFaceMaterials[i] = nullptr;
				m_pFaceTextures[i] = nullptr;
				complete = false;
			}
		}
	}
	I::MaterialSystem->EndRenderTargetAllocation();
	// Each failed attempt can retire a partial set, so repeated failures back
	// off exponentially instead of retrying every 0.4 s forever.
	m_allocFailures = complete ? 0u : m_allocFailures + 1u;
	m_flNextAllocation = complete ? 0.0 : now + RetryDelay(m_allocFailures);
	return complete;
}

void CFlexFOV::RetireResource(IMaterial* material, ITexture* texture)
{
	if (!material && !texture)
		return;
	const size_t bytes = texture
		? size_t(std::max(texture->GetActualWidth(), 0)) * size_t(std::max(texture->GetActualHeight(), 0)) * 4u : 0u;
	m_vRetired.push_back({ material, texture, m_retireTick, bytes });
}

void CFlexFOV::AdvanceRetireTick()
{
	// Count distinct render frames, independent of activation, map resets
	// and nested calls. A frame counter reset must never force a drain.
	const int frame = I::GlobalVars->framecount;
	if (frame != m_lastRetireFrame)
	{
		m_lastRetireFrame = frame;
		++m_retireTick;
	}
}

void CFlexFOV::ServiceRetired()
{
	if (m_vRetired.empty() && m_vRetiredMeshes.empty())
		return;
	AdvanceRetireTick();
	DrainRetired(false);
}

void CFlexFOV::RetireFaces()
{
	m_staged = m_replacePending = false;
	RetireResource(m_stageMaterial, m_stageTexture);
	m_stageTexture = nullptr;
	m_stageMaterial = nullptr;
	m_nextStage = 0;
	m_stageFailures = 0;
	m_bFrameReady = false;
	m_bPaintedComposite = false;
	for (int i = 0; i < FACE_COUNT; i++)
	{
		RetireResource(m_pFaceMaterials[i], m_pFaceTextures[i]);
		m_pFaceMaterials[i] = nullptr;
		m_pFaceTextures[i] = nullptr;
		m_bFaceCapValid[i] = false;
	}
}

void CFlexFOV::RetireCompMeshes(int face)
{
	for (int f = 0; f < FACE_COUNT; f++)
	{
		if (face >= 0 && f != face) continue;
		m_stableFrames[f] = 0;
		if (m_pCompMesh[f])
			m_vRetiredMeshes.push_back({ m_pCompMesh[f], m_retireTick });
		m_pCompMesh[f] = nullptr;
	}
}

void CFlexFOV::DrainRetired(bool bAll)
{
	// Age batches disposal work. Never infer that the render queue has
	// finished from the frame counter alone.
	const auto due = [&](const auto& list, unsigned age)
	{
		return !list.empty() && (bAll || m_retireTick - list.front().m_uFrame >= age);
	};
	if (!due(m_vRetiredMeshes, RETIRE_SAFE_AGE) && !due(m_vRetired, RETIRE_SAFE_AGE)) return;
	auto& stats = m_retireStats;
	++stats.attempts;

	// Releases textures/materials at least minAge frames old.
	const auto ReleaseResources = [&](unsigned minAge)
	{
		for (auto it = m_vRetired.begin(); it != m_vRetired.end();)
		{
			if (!bAll && m_retireTick - it->m_uFrame < minAge)
			{
				++it;
				continue;
			}

			if (it->m_pMaterial)
			{
				// Through F::Materials.Remove, NOT a raw release: Create() registered
				// the material in m_mMatList, and the CMaterial_Uncache hook blocks
				// uncaching (and thus real teardown) for anything still in that list -
				// a raw release both leaves a dangling pointer there and keeps the
				// material (and its $basetexture ref) alive forever. Remove() adds
				// its own 16-frame delay before DeleteIfUnreferenced.
				F::Materials.Remove(it->m_pMaterial);
				++stats.releasedMaterials;
			}

			if (it->m_pTexture)
			{
				it->m_pTexture->DecrementReferenceCount();
				it->m_pTexture->DeleteIfUnreferenced();
				++stats.releasedTextures;
			}

			it = m_vRetired.erase(it);
		}
	};

	// Drain outstanding CPU submissions before switching to the locked
	// context. If the engine still exposes a queue, nothing is destroyed here.
	auto system = I::MaterialSystem;
	if (!system) return;
	if (system->GetThreadMode() != MATERIAL_SINGLE_THREADED)
		system->ExecuteQueued();
	const auto lock = system->Lock();
	auto pRenderContext = system->GetRenderContext();
	if (!pRenderContext || pRenderContext->GetCallQueue())
	{
		if (pRenderContext) pRenderContext->Release();
		system->Unlock(lock);
		++stats.deferred;
		++stats.streak;
		// A queue that never clears would otherwise keep every retired target
		// resident forever. Fall back to the main-thread rule CMaterials has
		// used for live material edits: release only well-aged resources.
		// Static meshes stay retired until a locked drain succeeds.
		if (bAll || stats.streak >= RETIRE_FALLBACK_STREAK)
		{
			const size_t before = m_vRetired.size();
			ReleaseResources(RETIRE_FALLBACK_AGE);
			if (m_vRetired.size() != before)
				++stats.fallback;
		}
		return;
	}
	stats.streak = 0;
	++stats.drained;
	pRenderContext->Flush(true);
	for (auto it = m_vRetiredMeshes.begin(); it != m_vRetiredMeshes.end();)
	{
		if (!bAll && m_retireTick - it->m_uFrame < RETIRE_SAFE_AGE)
		{
			++it;
			continue;
		}
		pRenderContext->DestroyStaticMesh(it->m_pMesh);
		++stats.destroyedMeshes;
		it = m_vRetiredMeshes.erase(it);
	}
	ReleaseResources(RETIRE_SAFE_AGE);
	pRenderContext->Release();
	system->Unlock(lock);
}

void CFlexFOV::Unload(bool finalShutdown)
{
	F::Glow.UnloadFlexBuffers();

	RetireFaces();
	RetireCompMeshes();
	if (finalShutdown) DrainRetired(true);
}
