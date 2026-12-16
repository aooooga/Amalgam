#pragma once
#include <algorithm>
#include <cmath>
#include <vector>

// The host supplies Vec3. Camera rays use -Z forward, projection input uses +Z.
namespace FlexProjection
{
static constexpr float FLEXFOV_DEG2RAD = 3.14159265f / 180.f;

static inline float Dot3(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

// flex-fov's tier easing: fast in, level off.
static float TierEase(float t)
{
	t = std::clamp(t, 0.f, 1.f);
	return 1.f - (1.f - t) * (1.f - t);
}

// Weight of the Panini/vertical-stereo (hybrid) tier at this fov: 0 at 90 (pure
// rectilinear), easing to 1 at the transition start, easing back to 0 at the
// transition end (pure Mercator). The vertical-stereo pitch blend is scaled by
// this envelope so looking straight up converges to the same projection the
// horizon shows at high fov, instead of popping to full stereographic.
static float HybridWeight(float flFovXDeg, float flLo, float flHi)
{
	if (flFovXDeg >= flHi)
		return 0.f;
	if (flFovXDeg >= flLo)
		return 1.f - TierEase((flFovXDeg - flLo) / std::max(flHi - flLo, 1e-3f));
	if (flFovXDeg <= 90.f)
		return 0.f;
	return TierEase((flFovXDeg - 90.f) / std::max(flLo - 90.f, 1e-3f));
}

// Blend two ray directions and renormalize (the mix() of the flex-fov shader).
static Vec3 NormMix(const Vec3& a, const Vec3& b, float t)
{
	Vec3 m(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t);
	const float flLen = std::sqrt(m.x * m.x + m.y * m.y + m.z * m.z);
	if (flLen > 1e-6f) { m.x /= flLen; m.y /= flLen; m.z /= flLen; }
	return m;
}

// --- Radial ("round") Panini projection ------------------------------------------
// The Panini compression applied radially symmetrically instead of only around
// the vertical axis: plane radius r(theta) = (d+1)*sin(theta)/(d+cos(theta)) for
// a ray theta off-axis. At d = 1 this is exactly stereographic (2*tan(theta/2)),
// the projection the original flex-fov blends toward when pitching; for any
// other d its central magnification matches PaniniRay's with the same d, so the
// horizon <-> zenith transition never visibly changes zoom or warp strength.
// Scaled like PaniniRay/MercatorRay so sx = +-1 lands exactly on lon = +-fov/2
// along the horizontal axis. Native frame here: forward = +z (callers negate z
// per the flex-fov convention).

// The corners reach farther than the horizontal edge. For d>1 the
// monotone branch ends at radius sqrt((d+1)/(d-1)). Stay on that branch.
// Bound magnification near the pole too, even for d<=1.
static float RadialPlaneScale(float fov, float d, float aspect)
{
	const float diagonal = std::hypot(1.f, 1.f / aspect);
	const float cap = d > 1.f ? std::min(32.f, 0.995f * std::sqrt((d + 1.f) / (d - 1.f)) / diagonal) : 32.f;
	const float theta = fov * FLEXFOV_DEG2RAD * 0.5f;
	const float z = std::cos(theta);
	if (d + z <= 0.f || 1.f + d * z <= 0.f)
		return cap;
	return std::min(cap, (d + 1.f) * std::sin(theta) / (d + z));
}

// --- Inverse projection math (ported from shaunlebron/flex-fov flex.fs) ------
// Coordinate frame: forward = +z, right = +x, up = +y, then z is negated so the
// front face looks down -z (matching the flex-fov camera-frame convention).

static Vec3 LatLonToRay(float flLat, float flLon)
{
	// cos(flLat) was evaluated twice; hoist it. (Per-vertex via Mercator/Panini.)
	const float flCosLat = std::cos(flLat);
	return Vec3(
		std::sin(flLon) * flCosLat,
		std::sin(flLat),
		std::cos(flLon) * flCosLat
	);
}

// Rectilinear ("standard"), the projection the fov slider fades out of between
// 90 and the transition start. tan(fov/2) diverges at 180, so the scale fov is
// clamped: a transition start pushed past ~175 just stops adding rectilinear
// reach instead of flipping the image.
static float StandardPlaneScale(float flFovXDeg)
{
	return std::tan(std::min(flFovXDeg, 175.f) * FLEXFOV_DEG2RAD * 0.5f);
}

// Resolved once per lens change, shared by planning and presentation.
struct RayCtx
{
	float m_flHalfHeight = 9.f / 16.f; // plane coordinates use half-width units
	float m_flFovXDeg = 140.f;
	float m_flStrength = 1.f;   // Panini/radial compression d
	float m_flStereo = 0.f;
	float m_flPaniniD = 1.f;
	float m_flLo = 160.f, m_flHi = 300.f;

	// Which tier(s) this frame actually needs, and their blend weight.
	bool  m_bPureMercator = false; // fov >= hi
	bool  m_bPureStandard = false; // fov <= 90
	bool  m_bPurePanini = false;   // 90 < fov <= lo with saturated ease
	bool  m_bPaniniMercator = false; // lo < fov < hi
	bool  m_bStandardPanini = false; // 90 < fov <= lo, unsaturated
	float m_flTierW = 0.f;         // blend weight for the mixed tiers

	// Pre-resolved projection scales (each was a transcendental per vertex).
	float m_flStandardScale = 0.f; // tan(min(fov,175)/2)
	float m_flPaniniScale = 0.f;   // S*sin(halfLon)
	float m_flMercScale = 0.f;     // fov/2 rad
	float m_flRadialScale = 0.f;   // RadialForwardR(min(halfFov, maxHalf), d)

	bool  m_bStereo = false;       // flStereo in (0,1)
	bool  m_bPureRadial = false;   // flStereo >= 1
};

static RayCtx MakeRayCtx(float flFovXDeg, float flStrength, float flStereo, float flLo, float flHi, float aspect = 16.f / 9.f)
{
	RayCtx c;
	c.m_flHalfHeight = 1.f / aspect;
	c.m_flFovXDeg = flFovXDeg;
	c.m_flStrength = flStrength;
	c.m_flStereo = flStereo;
	c.m_flLo = flLo;
	c.m_flHi = flHi;

	c.m_bPureRadial = flStereo >= 1.f;
	c.m_bStereo = flStereo > 0.f && flStereo < 1.f;

	// Keep standard below its pole. Complete the Mercator transition
	// before Panini becomes ill-conditioned at a full turn.
	flLo = std::min(flLo, 175.f);
	flHi = std::min(flHi, 340.f);
	if (flFovXDeg >= flHi)
		c.m_bPureMercator = true;
	else if (flFovXDeg > flLo)
	{
		c.m_bPaniniMercator = true;
		c.m_flTierW = TierEase((flFovXDeg - flLo) / std::max(flHi - flLo, 1e-3f));
	}
	else if (flFovXDeg <= 90.f)
		c.m_bPureStandard = true;
	else
	{
		const float w = TierEase((flFovXDeg - 90.f) / std::max(flLo - 90.f, 1e-3f));
		if (w >= 1.f)
			c.m_bPurePanini = true;
		else
		{
			c.m_bStandardPanini = true;
			c.m_flTierW = w;
		}
	}

	// Resolve only the scales the selected tiers (and stereo) actually use.
	const bool bNeedStandard = c.m_bPureStandard || c.m_bStandardPanini;
	const bool bNeedPanini = c.m_bPurePanini || c.m_bStandardPanini || c.m_bPaniniMercator;
	const bool bNeedMerc = c.m_bPureMercator || c.m_bPaniniMercator;
	const bool bNeedRadial = c.m_bPureRadial || c.m_bStereo;

	if (bNeedStandard)
		c.m_flStandardScale = StandardPlaneScale(flFovXDeg);
	if (bNeedPanini)
	{
		const float flLon = flFovXDeg * FLEXFOV_DEG2RAD * 0.5f;
		// A pole (d+cos=0) or fold (1+d*cos=0) can mirror finite
		// rays. Move only unsafe compression values toward d=1.
		const float z = std::cos(flLon);
		const float slack = std::min(0.1f, 1.f + z);
		c.m_flPaniniD = std::clamp(flStrength, std::clamp(slack - z, 0.f, 1.f),
			z < -0.001f ? std::clamp((1.f - slack) / -z, 1.f, 2.f) : 2.f);
		const float S = (c.m_flPaniniD + 1.f) / (c.m_flPaniniD + z);
		c.m_flPaniniScale = S * std::sin(flLon);
	}
	if (bNeedMerc)
		c.m_flMercScale = flFovXDeg * FLEXFOV_DEG2RAD * 0.5f;
	if (bNeedRadial)
		c.m_flRadialScale = RadialPlaneScale(flFovXDeg, flStrength, aspect);
	return c;
}

// Scaled ray variants: identical math to PaniniRay/MercatorRay/StandardRay/
// RadialRay but take the already-resolved scale from the RayCtx.
static Vec3 PaniniRayScaled(float sx, float sy, float d, float scale)
{
	// Plane coordinates are proportional to (sin(lon), tan(lat), cos(lon)).
	// For the default compression, S*cos(lon) reduces to 1 - x*x/4.
	const float x = sx * scale, y = sy * scale;
	const float z = d == 1.f ? 1.f - 0.25f * x * x
		: ((1.f + d) * (1.f + d) - d * d * x * x)
			/ ((1.f + d) * (1.f + d * std::sqrt(std::max(0.f, 1.f + (1.f - d) / (1.f + d) * x * x))));
	return Vec3(x, y, -z) * (1.f / std::sqrt(x * x + y * y + z * z));
}

static Vec3 MercatorRayScaled(float sx, float sy, float scale)
{
	const float lon = sx * scale, y = std::sinh(sy * scale);
	if (!std::isfinite(y) || std::fabs(y) > 1e18f)
		return Vec3(0.f, std::copysign(1.f, y), 0.f);
	// Both full-turn edges represent the same meridian. Avoid opposite
	// signs from sin(+/-pi) rounding at the duplicated mesh vertices.
	const float x = std::fabs(lon) == 180.f * FLEXFOV_DEG2RAD ? 0.f : std::sin(lon);
	return Vec3(x, y, -std::cos(lon)) * (1.f / std::sqrt(1.f + y * y));
}

static Vec3 StandardRayScaled(float sx, float sy, float flScale)
{
	const float x = sx * flScale;
	const float y = sy * flScale;
	const float flInv = 1.f / std::sqrt(x * x + y * y + 1.f);
	return Vec3(x * flInv, y * flInv, -flInv);
}

static Vec3 RadialRayScaled(float sx, float sy, float d, float flScale)
{
	const float x = sx * flScale;
	const float y = sy * flScale;
	const float k = (x * x + y * y) / ((d + 1.f) * (d + 1.f));
	const float root = d == 1.f ? 1.f : std::sqrt(std::max(0.f, 1.f + k * (1.f - d * d)));
	const float z = (root - k * d) / (1.f + k);
	const float inv = (d + z) / (d + 1.f);
	return Vec3(x * inv, y * inv, -z);
}

static Vec3 BaseRay(float sx, float sy, const RayCtx& c)
{
	if (c.m_bPureMercator)
		return MercatorRayScaled(sx, sy, c.m_flMercScale);
	if (c.m_bPaniniMercator)
		return NormMix(PaniniRayScaled(sx, sy, c.m_flPaniniD, c.m_flPaniniScale),
			MercatorRayScaled(sx, sy, c.m_flMercScale), c.m_flTierW);
	if (c.m_bPureStandard)
		return StandardRayScaled(sx, sy, c.m_flStandardScale);
	if (c.m_bPurePanini)
		return PaniniRayScaled(sx, sy, c.m_flPaniniD, c.m_flPaniniScale);
	return NormMix(StandardRayScaled(sx, sy, c.m_flStandardScale),
		PaniniRayScaled(sx, sy, c.m_flPaniniD, c.m_flPaniniScale), c.m_flTierW);
}

// Base (rectilinear/Panini/Mercator) ray blended toward the radial projection
// by flStereo (0 = base, 1 = pure radial). flStereo arrives already scaled by
// the fov-tier envelope (CurrentStereoBlend); 1 only ever means the full-
// stereographic toggle, which bypasses the tiers entirely.
static Vec3 ScreenToRay(float sx, float sy, const RayCtx& c)
{
	if (c.m_bPureRadial)
		return RadialRayScaled(sx, sy, c.m_flStrength, c.m_flRadialScale);
	const Vec3 a = BaseRay(sx, sy, c);
	if (!c.m_bStereo)
		return a;
	return NormMix(a, RadialRayScaled(sx, sy, c.m_flStrength, c.m_flRadialScale), c.m_flStereo);
}

// Forward projection shares the inverse's resolved scales. Mixed projections
// need an actual inverse: interpolating projected coordinates is not equivalent
// to inverting a normalized ray blend.
static bool ProjectStandard(const Vec3& r, const RayCtx& c, float& x, float& y)
{
	if (r.z <= 1e-6f || c.m_flStandardScale <= 1e-6f) return false;
	x = r.x / (r.z * c.m_flStandardScale);
	y = r.y / (r.z * c.m_flStandardScale);
	return true;
}

static bool ProjectPanini(const Vec3& r, const RayCtx& c, float& x, float& y)
{
	const float rho = std::sqrt(r.x * r.x + r.z * r.z);
	if (rho <= 1e-6f || rho + c.m_flPaniniD * r.z <= 0.f) return false;
	const float den = c.m_flPaniniD * rho + r.z;
	if (den <= 1e-6f || c.m_flPaniniScale <= 1e-6f) return false;
	const float inv = (c.m_flPaniniD + 1.f) / (den * c.m_flPaniniScale);
	x = r.x * inv; y = r.y * inv;
	return true;
}

static bool ProjectMercator(const Vec3& r, const RayCtx& c, float& x, float& y)
{
	const float rho = std::sqrt(r.x * r.x + r.z * r.z);
	if (rho <= 1e-6f || c.m_flMercScale <= 1e-6f) return false;
	// Choose the right edge for the rear meridian, including negative zero.
	x = std::atan2(r.x == 0.f ? 0.f : r.x, r.z) / c.m_flMercScale;
	y = std::asinh(r.y / rho) / c.m_flMercScale;
	return true;
}

static bool ProjectRadial(const Vec3& r, const RayCtx& c, float& x, float& y)
{
	const float den = c.m_flStrength + r.z;
	if (1.f + c.m_flStrength * r.z <= 0.f || den <= 1e-6f || c.m_flRadialScale <= 1e-6f) return false;
	const float inv = (c.m_flStrength + 1.f) / (den * c.m_flRadialScale);
	x = r.x * inv; y = r.y * inv;
	return true;
}

static bool MixProjection(bool a, float ax, float ay, bool b, float bx, float by, float t, float& x, float& y)
{
	if (a && b) { x = ax + (bx - ax) * t; y = ay + (by - ay) * t; return true; }
	if (a) { x = ax; y = ay; return true; }
	if (b) { x = bx; y = by; return true; }
	return false;
}

// Analytic starting point for the inverse of a mixed lens: the tiers'
// closed-form projections, blended in screen space and clamped to the image.
static bool AnalyticSeed(const Vec3& target, const RayCtx& c, float& x, float& y)
{
	float ax = 0.f, ay = 0.f, bx = 0.f, by = 0.f;
	bool base;
	if (c.m_bPureStandard) base = ProjectStandard(target, c, x, y);
	else if (c.m_bPurePanini) base = ProjectPanini(target, c, x, y);
	else if (c.m_bPureMercator) base = ProjectMercator(target, c, x, y);
	else
	{
		const bool a = c.m_bPaniniMercator ? ProjectPanini(target, c, ax, ay) : ProjectStandard(target, c, ax, ay);
		const bool b = c.m_bPaniniMercator ? ProjectMercator(target, c, bx, by) : ProjectPanini(target, c, bx, by);
		base = MixProjection(a, ax, ay, b, bx, by, c.m_flTierW, x, y);
	}
	if (c.m_bStereo)
	{
		const bool radial = ProjectRadial(target, c, bx, by);
		if (!base) { x = bx; y = by; base = radial; }
		else if (radial) { x += (bx - x) * c.m_flStereo; y += (by - y) * c.m_flStereo; }
	}
	if (!base || !std::isfinite(x) || !std::isfinite(y)) return false;
	// Start on the visible branch. Near a pole one analytic seed can
	// be well outside the image even for a visible blended ray. Steps
	// can still leave the image for off-screen projection.
	x = std::clamp(x, -1.f, 1.f);
	y = std::clamp(y, -c.m_flHalfHeight, c.m_flHalfHeight);
	// A near-pole seed can overshoot into a poorly conditioned portrait
	// corner. Compare it with the inscribed square before iterating.
	if (std::fabs(y) > 1.f)
	{
		const Vec3 rayTarget(target.x, target.y, -target.z);
		const float inner = std::copysign(1.f, y);
		if (Dot3(ScreenToRay(x, inner, c), rayTarget) > Dot3(ScreenToRay(x, y, c), rayTarget))
			y = inner;
	}
	return true;
}

// Gauss-Newton in ray space from a seed. Avoids longitude discontinuities
// and pole singularities. A line search bounds each step; failure never
// publishes a plausible-looking but incorrect on-screen coordinate.
//
// Cost is lens evaluations (ScreenToRay), so: the accepted line-search
// point becomes the next iterate's ray instead of being re-evaluated, the
// Jacobian uses forward differences from that ray (2 evaluations, not 4),
// and iteration stops at a 3e-6 rad residual (about 0.005 px at 1920
// across 140 degrees). Acceptance (1e-10) is independent of the seed.
static bool RefineProjection(const Vec3& target, const RayCtx& c, float& x, float& y)
{
	constexpr float h = 0.0005f;
	const Vec3 rayTarget(target.x, target.y, -target.z);
	Vec3 r = ScreenToRay(x, y, c);
	Vec3 error = r - rayTarget;
	float e2 = Dot3(error, error);
	for (int iteration = 0; iteration < 12; ++iteration)
	{
		if (e2 < 1e-11f) return true;
		const Vec3 dx = (ScreenToRay(x + h, y, c) - r) * (1.f / h);
		const Vec3 dy = (ScreenToRay(x, y + h, c) - r) * (1.f / h);
		const float aa = Dot3(dx, dx), ab = Dot3(dx, dy), bb = Dot3(dy, dy);
		const float det = aa * bb - ab * ab;
		if (!std::isfinite(det) || det <= 1e-16f) return false;
		const float ex = Dot3(dx, error), ey = Dot3(dy, error);
		const float stepX = std::clamp((bb * ex - ab * ey) / det, -1.f, 1.f);
		const float stepY = std::clamp((aa * ey - ab * ex) / det, -1.f, 1.f);
		bool improved = false;
		for (float scale = 1.f; scale >= 0.0625f; scale *= 0.5f)
		{
			const float nx = std::clamp(x - stepX * scale, -8.f, 8.f);
			const float ny = std::clamp(y - stepY * scale, -8.f, 8.f);
			const Vec3 nr = ScreenToRay(nx, ny, c);
			const Vec3 ne = nr - rayTarget;
			const float n2 = Dot3(ne, ne);
			if (n2 < e2) { x = nx; y = ny; r = nr; error = ne; e2 = n2; improved = true; break; }
		}
		if (!improved) return e2 < 1e-10f;
	}
	return e2 < 1e-10f;
}

static bool OnScreen(const RayCtx& c, float x, float y)
{
	return std::fabs(x) <= 1.001f && std::fabs(y) <= c.m_flHalfHeight + 0.001f;
}

static bool IsClosedForm(const RayCtx& c)
{
	return c.m_bPureRadial || (!c.m_bStereo && (c.m_bPureStandard || c.m_bPurePanini || c.m_bPureMercator));
}

// Solved screen positions on an octahedral grid of view directions, built
// once per lens. A lookup replaces the analytic seed, so a typical overlay
// projection converges after one refinement step instead of several. The
// table only seeds: every result still passes RefineProjection's check.
struct InverseLut
{
	static constexpr int N = 48; // cells per side, (N+1)^2 nodes
	std::vector<float> sx, sy;
	std::vector<unsigned char> ok;
	bool valid = false;
	// Built a few rows per frame: a full table costs 1-4 ms, and with the
	// vertical-stereo lens a plan can change every frame while pitching.
	RayCtx ctx;
	int nextRow = 0;
	bool building = false;

	// Forward-positive frame (z = forward) to the octahedral square [-1,1]^2.
	static void Encode(const Vec3& d, float& u, float& v)
	{
		const float s = std::fabs(d.x) + std::fabs(d.y) + std::fabs(d.z);
		u = d.x / s; v = d.y / s;
		if (d.z < 0.f)
		{
			const float fu = (1.f - std::fabs(v)) * (u < 0.f ? -1.f : 1.f);
			const float fv = (1.f - std::fabs(u)) * (v < 0.f ? -1.f : 1.f);
			u = fu; v = fv;
		}
	}
	static Vec3 Decode(float u, float v)
	{
		float z = 1.f - std::fabs(u) - std::fabs(v);
		if (z < 0.f)
		{
			const float fu = (1.f - std::fabs(v)) * (u < 0.f ? -1.f : 1.f);
			const float fv = (1.f - std::fabs(u)) * (v < 0.f ? -1.f : 1.f);
			u = fu; v = fv;
		}
		const float n = std::sqrt(u * u + v * v + z * z);
		return Vec3(u / n, v / n, z / n);
	}

	void Begin(const RayCtx& c)
	{
		valid = false;
		ctx = c;
		nextRow = 0;
		building = !IsClosedForm(c);
		if (!building)
			return;
		constexpr int S = N + 1;
		sx.assign(S * S, 0.f); sy.assign(S * S, 0.f); ok.assign(S * S, 0);
	}

	// Solves up to `rows` more rows; returns whether the table is usable.
	bool Step(int rows)
	{
		if (!building)
			return valid;
		const RayCtx& c = ctx;
		constexpr int S = N + 1;
		for (int end = std::min(S, nextRow + rows); nextRow < end; ++nextRow)
		{
			const int j = nextRow;
			for (int i = 0; i < S; ++i)
			{
				const Vec3 d = Decode(-1.f + 2.f * i / N, -1.f + 2.f * j / N);
				float x = 0.f, y = 0.f;
				// Continue from a solved neighbour: one step usually suffices.
				const int k = j * S + i;
				if (i > 0 && ok[k - 1]) { x = sx[k - 1]; y = sy[k - 1]; }
				else if (j > 0 && ok[k - S]) { x = sx[k - S]; y = sy[k - S]; }
				else if (!AnalyticSeed(d, c, x, y)) continue;
				const bool solved = RefineProjection(d, c, x, y) && std::isfinite(x) && std::isfinite(y);
				// Past the image edge the lens can wrap, so one direction may
				// have an off-screen solution too. Continuation can drift onto
				// it; the analytic seed starts on the visible branch.
				if (!solved || !OnScreen(c, x, y))
				{
					float ax = 0.f, ay = 0.f;
					if (AnalyticSeed(d, c, ax, ay) && RefineProjection(d, c, ax, ay)
						&& (!solved || OnScreen(c, ax, ay)))
						x = ax, y = ay;
					else if (!solved)
						continue;
				}
				sx[k] = x; sy[k] = y; ok[k] = 1;
			}
		}
		if (nextRow >= S)
		{
			building = false;
			valid = true;
		}
		return valid;
	}

	void Build(const RayCtx& c) { Begin(c); Step(N + 1); }

	bool Seed(const Vec3& d, float& x, float& y) const
	{
		if (!valid) return false;
		float u, v;
		Encode(d, u, v);
		if (!std::isfinite(u) || !std::isfinite(v)) return false;
		const float fu = std::clamp((u + 1.f) * 0.5f * N, 0.f, float(N) - 1e-3f);
		const float fv = std::clamp((v + 1.f) * 0.5f * N, 0.f, float(N) - 1e-3f);
		const int i = int(fu), j = int(fv);
		const float tu = fu - i, tv = fv - j;
		constexpr int S = N + 1;
		const int k = j * S + i;
		const int idx[4] = { k, k + 1, k + S, k + S + 1 };
		const float w[4] = { (1 - tu) * (1 - tv), tu * (1 - tv), (1 - tu) * tv, tu * tv };
		bool all = true;
		float lo = 1e30f, hi = -1e30f;
		for (int n = 0; n < 4; ++n)
		{
			all &= ok[idx[n]] != 0;
			if (ok[idx[n]]) { lo = std::min(lo, sx[idx[n]]); hi = std::max(hi, sx[idx[n]]); }
		}
		// Interpolate only inside one branch; at a seam or domain edge use
		// the nearest solved node.
		if (all && hi - lo < 0.5f)
		{
			x = y = 0.f;
			for (int n = 0; n < 4; ++n) { x += w[n] * sx[idx[n]]; y += w[n] * sy[idx[n]]; }
			return true;
		}
		int best = -1; float bestW = -1.f;
		for (int n = 0; n < 4; ++n)
			if (ok[idx[n]] && w[n] > bestW) { bestW = w[n]; best = idx[n]; }
		if (best < 0) return false;
		x = sx[best]; y = sy[best];
		return true;
	}
};

static bool ForwardProject(const Vec3& target, const RayCtx& c, float& x, float& y, const InverseLut* lut = nullptr)
{
	// Pure modes retain closed-form, constant-time projection.
	if (c.m_bPureRadial) return ProjectRadial(target, c, x, y);
	if (!c.m_bStereo)
	{
		if (c.m_bPureStandard) return ProjectStandard(target, c, x, y);
		if (c.m_bPurePanini) return ProjectPanini(target, c, x, y);
		if (c.m_bPureMercator) return ProjectMercator(target, c, x, y);
	}
	// A table seed is already near the answer. It is trusted only when it
	// lands on screen: off screen the lens can wrap, and the analytic seed is
	// what selects the visible branch, so those cases take the original path.
	// A seed already well off screen would only be discarded after refining.
	if (lut && lut->Seed(target, x, y) && std::fabs(x) <= 1.05f && std::fabs(y) <= c.m_flHalfHeight + 0.05f
		&& RefineProjection(target, c, x, y) && OnScreen(c, x, y))
		return true;
	return AnalyticSeed(target, c, x, y) && RefineProjection(target, c, x, y);
}
}
