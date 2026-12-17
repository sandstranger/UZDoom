/*
** hw_culling.cpp
** Frustum, occlusion and light culling of the hardware renderers' scenes (see hw_culling.h)
**
**---------------------------------------------------------------------------
**
** Copyright 2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
*/

#include <float.h>
#include <math.h>
#include <string.h>
#include <algorithm>
#include "hw_culling.h"
#include "matrix.h"
#include "c_cvars.h"
#include "stats.h"
#include "m_bbox.h"
#include "r_defs.h"
#include "r_sections.h"
#include "r_sky.h"
#include "g_levellocals.h"
#include "p_lnspec.h"
#include "p_3dfloors.h"
#include "a_dynlight.h"
#include "texturemanager.h"
#include "hw_viewpointuniforms.h"
#include "selaco.h"

CVAR(Bool, r_cull_frustum, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)		// BSP nodes, subsectors and sprites against the 3D view frustum
CVAR(Bool, r_cull_occlusion, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)	// ... and against the coarse depth buffer of the opaque walls
CVAR(Bool, r_cull_lights, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)		// dynamic lights out of the frustum left out of the light lists

HWOcclusion hwOcclusion;
HWCullHeights hwCullHeights;
HWCullStats hwCullStats;

static constexpr auto relaxed = std::memory_order_relaxed;
static constexpr float UNLIMITED = 32768.f;	// how far sky and portal walls reach

//==========================================================================
//
// The frustum
//
//==========================================================================

void HWFrustum::Setup(const VSMatrix &projection, const VSMatrix &view)
{
	const float *p = projection.get();
	const float *v = view.get();
	float m[16];	// projection * view, column major
	for (int c = 0; c < 4; c++)
	{
		for (int r = 0; r < 4; r++)
		{
			float s = 0;
			for (int k = 0; k < 4; k++) s += p[k * 4 + r] * v[c * 4 + k];
			m[c * 4 + r] = s;
		}
	}
	// the GL position of a map point (x, y, z) is (x, z, y)
	for (int r = 0; r < 4; r++)
	{
		clip[r][0] = m[0 * 4 + r];
		clip[r][1] = m[2 * 4 + r];
		clip[r][2] = m[1 * 4 + r];
		clip[r][3] = m[3 * 4 + r];
	}
	// -w <= x <= w, -w <= y <= w and w >= FRUSTUM_NEAR_W, whatever the depth range and handedness (mirrors) are
	for (int i = 0; i < 4; i++)
	{
		planes[0][i] = clip[3][i] + clip[0][i];
		planes[1][i] = clip[3][i] - clip[0][i];
		planes[2][i] = clip[3][i] + clip[1][i];
		planes[3][i] = clip[3][i] - clip[1][i];
		planes[4][i] = clip[3][i];
	}
	planes[4][3] -= FRUSTUM_NEAR_W;
	for (auto &pl : planes)
	{
		float len = sqrtf(pl[0] * pl[0] + pl[1] * pl[1] + pl[2] * pl[2]);
		if (len > 0.f)
		{
			float inv = 1.f / len;
			for (auto &c : pl) c *= inv;
		}
	}
	valid = true;
}

bool HWFrustum::BoxVisible(const float mins[3], const float maxs[3], int &mask) const
{
	for (int i = 0; i < 5; i++)
	{
		if (!(mask & (1 << i))) continue;
		auto &pl = planes[i];
		// the box's corner farthest inside: out if even that is outside
		float x = pl[0] >= 0.f ? maxs[0] : mins[0];
		float y = pl[1] >= 0.f ? maxs[1] : mins[1];
		float z = pl[2] >= 0.f ? maxs[2] : mins[2];
		if (pl[0] * x + pl[1] * y + pl[2] * z + pl[3] < 0.f) return false;
		// the corner farthest outside: wholly inside the plane if even that is inside
		x = pl[0] >= 0.f ? mins[0] : maxs[0];
		y = pl[1] >= 0.f ? mins[1] : maxs[1];
		z = pl[2] >= 0.f ? mins[2] : maxs[2];
		if (pl[0] * x + pl[1] * y + pl[2] * z + pl[3] >= 0.f) mask &= ~(1 << i);
	}
	return true;
}

bool HWFrustum::SphereVisible(float x, float y, float z, float radius) const
{
	for (auto &pl : planes)
	{
		if (pl[0] * x + pl[1] * y + pl[2] * z + pl[3] < -radius) return false;
	}
	return true;
}

bool HWFrustum::LightVisible(FDynamicLight *light, int portalgroup, double ticFrac) const
{
	if (!cullLights) return true;
	float radius = light->GetRadius();
	if (radius <= 0.f) return true;	// the light's own checks leave it out
	// where AddLightToList puts it
	DVector3 pos = g_SelacoMode ? light->PosRelative(portalgroup, ticFrac) : light->PosRelative(portalgroup);
	if (SphereVisible((float)pos.X, (float)pos.Y, (float)pos.Z, radius)) return true;
	hwCullStats.lightsCulled.fetch_add(1, relaxed);
	return false;
}

//==========================================================================
//
// The coarse depth buffer
//
//==========================================================================

void HWOcclusion::Begin(const HWFrustum &frustum, const HWViewpointUniforms &uniforms, bool enable)
{
	active = enable && frustum.valid;
	if (!active) return;
	memcpy(clip, frustum.clip, sizeof(clip));
	clipLine = uniforms.mClipLine.X > -1000000.f;
	lineX = uniforms.mClipLine.X;
	lineY = uniforms.mClipLine.Y;
	lineDX = uniforms.mClipLine.Z;
	lineDY = uniforms.mClipLine.W;
	clipHeight = uniforms.mClipHeight;
	clipHeightDir = uniforms.mClipHeightDirection;
	// the eye: clip rows x, y and w are 0 there (Cramer's rule)
	{
		const float a[3][3] = { { clip[0][0], clip[0][1], clip[0][2] }, { clip[1][0], clip[1][1], clip[1][2] }, { clip[3][0], clip[3][1], clip[3][2] } };
		const float b[3] = { -clip[0][3], -clip[1][3], -clip[3][3] };
		auto det3 = [](const float m[3][3]) -> double
		{
			return (double)m[0][0] * ((double)m[1][1] * m[2][2] - (double)m[1][2] * m[2][1]) - (double)m[0][1] * ((double)m[1][0] * m[2][2] - (double)m[1][2] * m[2][0])
				+ (double)m[0][2] * ((double)m[1][0] * m[2][1] - (double)m[1][1] * m[2][0]);
		};
		const double d = det3(a);
		eyeKnown = fabs(d) > 1e-12;
		if (eyeKnown)
		{
			for (int c = 0; c < 3; c++)
			{
				float m[3][3];
				memcpy(m, a, sizeof(m));
				for (int r = 0; r < 3; r++) m[r][c] = b[r];
				eye[c] = (float)(det3(m) / d);
			}
		}
	}
	for (auto &d : depth) d.store(0.f, relaxed);
	any.store(false, relaxed);
}

// a point the clip planes of a line portal or reflective flat leave (what main.vp computes)
bool HWOcclusion::PointDrawn(float x, float y, float z) const
{
	if (clipHeightDir != 0.f) return (z - clipHeight) * clipHeightDir >= 0.f;
	if (clipLine) return -((y - lineY) * lineDX + (lineX - x) * lineDY) >= 0.f;
	return true;
}

// upper, lower and one-sided parts are drawn opaque whatever the texture (HWWall::passflag 1)
static bool ValidTexture(FTextureID id)
{
	auto tex = TexMan.GetGameTexture(id, true);
	return tex && tex->isValid();
}

// The parts of a wall HWWall::Process draws opaque: the full wall of a one-sided line, the upper and lower parts of a
// two-sided one and the solid sides of the back sector's 3D floors. Portals, mirrors, horizons, polyobjects and
// dithered walls are none.
void HWOcclusion::AddWall(seg_t *seg, sector_t *front, sector_t *back)
{
	line_t *line = seg->linedef;
	side_t *side = seg->sidedef;
	if (!line || !side) return;
	if (side->Flags & (WALLF_POLYOBJ | WALLF_DITHERTRANS_MID)) return;
	if (line->special == Line_Horizon || line->special == Line_Mirror || line->isVisualPortal()) return;

	vertex_t *v1, *v2;
	if (side == line->sidedef[0])
	{
		v1 = line->v1;
		v2 = line->v2;
	}
	else
	{
		v1 = line->v2;
		v2 = line->v1;
	}
	float x1 = (float)v1->fX(), y1 = (float)v1->fY();
	float x2 = (float)v2->fX(), y2 = (float)v2->fY();
	float ffh1 = (float)front->floorplane.ZatPoint(v1), ffh2 = (float)front->floorplane.ZatPoint(v2);
	float fch1 = (float)front->ceilingplane.ZatPoint(v1), fch2 = (float)front->ceilingplane.ZatPoint(v2);

	if (!back || !(line->flags & (ML_TWOSIDED | ML_3DMIDTEX)))
	{
		// one-sided: the mid texture from floor to ceiling
		if (line->GetTransferredPortal()) return;
		if (!ValidTexture(side->GetTexture(side_t::mid))) return;
		if (ffh1 <= fch1 && ffh2 <= fch2 && (ffh1 < fch1 || ffh2 < fch2))
			AddQuad(x1, y1, x2, y2, ffh1, fch1, ffh2, fch2);
		return;
	}
	if (back->sectornum == front->sectornum) return;

	float bfh1 = (float)back->floorplane.ZatPoint(v1), bfh2 = (float)back->floorplane.ZatPoint(v2);
	float bch1 = (float)back->ceilingplane.ZatPoint(v1), bch2 = (float)back->ceilingplane.ZatPoint(v2);
	bool frontSkyCeiling = front->GetTexture(sector_t::ceiling) == skyflatnum;
	bool backSkyCeiling = back->GetTexture(sector_t::ceiling) == skyflatnum;
	bool frontSkyFloor = front->GetTexture(sector_t::floor) == skyflatnum;
	bool backSkyFloor = back->GetTexture(sector_t::floor) == skyflatnum;
	bool fullHeight = !!(line->flags & ML_DRAWFULLHEIGHT);

	// upper part: down to the back ceiling, or to the front floor if that is higher (not between two skies)
	if (!(side->Flags & WALLF_DITHERTRANS_TOP) && (!frontSkyCeiling || !backSkyCeiling))
	{
		float b1 = bch1, b2 = bch2;
		if ((!frontSkyFloor || !backSkyFloor) && ffh1 > bch1 && ffh2 > bch2 && !fullHeight)
		{
			b1 = ffh1;
			b2 = ffh2;
		}
		if (b1 <= fch1 && b2 <= fch2 && (b1 < fch1 || b2 < fch2) && ValidTexture(side->GetTexture(side_t::top)))
			AddQuad(x1, y1, x2, y2, b1, fch1, b2, fch2);
	}

	// lower part: up to the back floor, or to the front ceiling if that is lower
	if (!(side->Flags & WALLF_DITHERTRANS_BOTTOM))
	{
		float t1 = bfh1, t2 = bfh2;
		if (fch1 < bfh1 && fch2 < bfh2 && !fullHeight)
		{
			t1 = fch1;
			t2 = fch2;
		}
		if (t1 >= ffh1 && t2 >= ffh2 && (t1 > ffh1 || t2 > ffh2) && ValidTexture(side->GetTexture(side_t::bottom)))
			AddQuad(x1, y1, x2, y2, ffh1, t1, ffh2, t2);
	}

	// the back sector's 3D floors, walked as HWWall::DoFFloorBlocks does
	auto &ffloors = back->e->XFloor.ffloors;
	if (ffloors.Size() == 0) return;

	float top1, top2, bottom1, bottom2;
	if (fch1 < bch1 && fch2 < bch2)
	{
		top1 = fch1;
		top2 = fch2;
	}
	else
	{
		top1 = bch1;
		top2 = bch2;
	}
	if (ffh1 > bfh1 && ffh2 > bfh2)
	{
		bottom1 = ffh1;
		bottom2 = ffh2;
	}
	else
	{
		bottom1 = bfh1;
		bottom2 = bfh2;
	}

	bool rendered = false;
	for (unsigned i = 0; i < ffloors.Size(); i++)
	{
		F3DFloor *rover = ffloors[i];
		if (rover->flags & FF_THISINSIDE) continue;
		if (!(rover->flags & FF_EXISTS)) continue;
		if (!(rover->flags & FF_RENDERSIDES) || (rover->flags & FF_INVERTSIDES)) continue;

		float ft1 = (float)rover->top.plane->ZatPoint(v1), ft2 = (float)rover->top.plane->ZatPoint(v2);
		float fb1 = (float)rover->bottom.plane->ZatPoint(v1), fb2 = (float)rover->bottom.plane->ZatPoint(v2);

		if (ft1 <= bottom1 && ft2 <= bottom2) continue;					// completely below the floor
		if (fb1 > top1 && fb2 > top2 && !rendered) continue;			// completely above the ceiling
		if (ft1 > top1 && ft2 > top2)
		{
			ft1 = top1;
			ft2 = top2;
		}

		if (!(rover->flags & (FF_SWIMMABLE | FF_TRANSLUCENT | FF_ADDITIVETRANS | FF_FOG)))
		{
			FTextureID id = (rover->flags & FF_UPPERTEXTURE) ? side->GetTexture(side_t::top) :
				(rover->flags & FF_LOWERTEXTURE) ? side->GetTexture(side_t::bottom) :
				rover->master->sidedef[0]->GetTexture(side_t::mid);
			auto tex = TexMan.GetGameTexture(id, true);
			// a 3D floor's side is a RENDERWALL_FFBLOCK: masked and translucent textures are not opaque
			if (tex && tex->isValid() && !tex->isMasked() && !tex->GetTranslucency())
			{
				float t1 = std::min(ft1, top1), t2 = std::min(ft2, top2);
				float b1 = std::max(fb1, bottom1), b2 = std::max(fb2, bottom2);
				if (b1 <= t1 && b2 <= t2 && (b1 < t1 || b2 < t2))
					AddQuad(x1, y1, x2, y2, b1, t1, b2, t2);
			}
		}

		top1 = fb1;
		top2 = fb2;
		rendered = true;
		if (top1 <= bottom1 && top2 <= bottom2) break;
	}
}

// The whole line HWWall::Process is about to draw (the linedef, from either side): a vertical quad from the lowest to
// the highest plane of both sectors at its ends (their 3D floors too; a sky or portal plane without limit), which
// holds everything the wall draws. Not tested (kept): portals, mirrors, horizons, sky lines, polyobjects, a mid
// texture between parts of the same sector (drawn by the texture's own extents) and missing upper or lower textures
// on parts that are there (the render hacks fill the hole from other subsectors).
bool HW_LineVisible(const HWFrustum &frustum, seg_t *seg, sector_t *front, sector_t *back)
{
	if (!frustum.valid || (!frustum.cullFrustum && !hwOcclusion.Active())) return true;
	line_t *line = seg->linedef;
	side_t *side = seg->sidedef;
	if (!line || !side || (side->Flags & WALLF_POLYOBJ)) return true;
	if (line->special == Line_Horizon || line->special == Line_Mirror || line->isVisualPortal() || line->GetTransferredPortal()) return true;

	vertex_t *v1 = line->v1, *v2 = line->v2;
	if (side != line->sidedef[0]) std::swap(v1, v2);
	float lo = FLT_MAX, hi = -FLT_MAX;
	auto addPlane = [&](const secplane_t &plane)
	{
		float a = (float)plane.ZatPoint(v1), b = (float)plane.ZatPoint(v2);
		lo = std::min(lo, std::min(a, b));
		hi = std::max(hi, std::max(a, b));
	};
	auto addSector = [&](sector_t *sec)
	{
		addPlane(sec->floorplane);
		addPlane(sec->ceilingplane);
		for (F3DFloor *ff : sec->e->XFloor.ffloors)
		{
			if (!(ff->flags & FF_EXISTS)) continue;
			addPlane(*ff->top.plane);
			addPlane(*ff->bottom.plane);
		}
		if (sec->GetTexture(sector_t::ceiling) == skyflatnum || sec->Portals[sector_t::ceiling] != 0) hi = std::max(hi, UNLIMITED);
		if (sec->GetTexture(sector_t::floor) == skyflatnum || sec->Portals[sector_t::floor] != 0) lo = std::min(lo, -UNLIMITED);
	};
	addSector(front);
	if (back)
	{
		if (back->sectornum == front->sectornum)
		{
			if (ValidTexture(side->GetTexture(side_t::mid))) return true;
		}
		else
		{
			float fc[2] = { (float)front->ceilingplane.ZatPoint(v1), (float)front->ceilingplane.ZatPoint(v2) };
			float ff[2] = { (float)front->floorplane.ZatPoint(v1), (float)front->floorplane.ZatPoint(v2) };
			float bc[2] = { (float)back->ceilingplane.ZatPoint(v1), (float)back->ceilingplane.ZatPoint(v2) };
			float bf[2] = { (float)back->floorplane.ZatPoint(v1), (float)back->floorplane.ZatPoint(v2) };
			bool skyCeilings = front->GetTexture(sector_t::ceiling) == skyflatnum && back->GetTexture(sector_t::ceiling) == skyflatnum;
			bool upper = !skyCeilings && (bc[0] < fc[0] || bc[1] < fc[1]);
			bool lower = bf[0] > ff[0] || bf[1] > ff[1];
			if ((upper && !ValidTexture(side->GetTexture(side_t::top))) || (lower && !ValidTexture(side->GetTexture(side_t::bottom)))) return true;
		}
		addSector(back);
	}

	float x1 = (float)v1->fX(), y1 = (float)v1->fY(), x2 = (float)v2->fX(), y2 = (float)v2->fY();
	const float pts[4][3] = { { x1, y1, lo }, { x1, y1, hi }, { x2, y2, lo }, { x2, y2, hi } };
	hwCullStats.walls.fetch_add(1, relaxed);
	if (frustum.cullFrustum)
	{
		for (auto &pl : frustum.planes)
		{
			bool allOut = true;
			for (auto &p : pts) allOut &= pl[0] * p[0] + pl[1] * p[1] + pl[2] * p[2] + pl[3] < 0.f;
			if (allOut)
			{
				hwCullStats.wallsFrustum.fetch_add(1, relaxed);
				return false;
			}
		}
	}
	const float quad[4][3] = { { x1, y1, lo }, { x1, y1, hi }, { x2, y2, hi }, { x2, y2, lo } };
	if (hwOcclusion.PolygonOccluded(quad, 4))
	{
		hwCullStats.wallsOccluded.fetch_add(1, relaxed);
		return false;
	}
	return true;
}

// a vertical quad from (x1, y1) to (x2, y2), from b to t at each end
void HWOcclusion::AddQuad(float x1, float y1, float x2, float y2, float b1, float t1, float b2, float t2)
{
	// a wall the portal's or mirror's clip plane cuts is not drawn whole
	if (clipLine || clipHeightDir != 0.f)
	{
		if (!PointDrawn(x1, y1, b1) || !PointDrawn(x1, y1, t1) || !PointDrawn(x2, y2, t2) || !PointDrawn(x2, y2, b2)) return;
	}

	const float pts[4][3] = { { x1, y1, b1 }, { x1, y1, t1 }, { x2, y2, t2 }, { x2, y2, b2 } };
	float poly[2][12][3];	// clip x, y, w
	for (int i = 0; i < 4; i++)
	{
		const float *p = pts[i];
		poly[0][i][0] = clip[0][0] * p[0] + clip[0][1] * p[1] + clip[0][2] * p[2] + clip[0][3];
		poly[0][i][1] = clip[1][0] * p[0] + clip[1][1] * p[1] + clip[1][2] * p[2] + clip[1][3];
		poly[0][i][2] = clip[3][0] * p[0] + clip[3][1] * p[1] + clip[3][2] * p[2] + clip[3][3];
	}

	// what is beyond the projection's near plane, inside a guard band around the screen (a part of an occluder is one)
	static constexpr float GUARD = 2.f;
	int n = 4, cur = 0;
	for (int plane = 0; plane < 5 && n >= 3; plane++)
	{
		auto dist = [plane](const float *v) -> float
		{
			switch (plane)
			{
			case 0: return v[2] - HWFrustum::OCCLUDER_NEAR_W;
			case 1: return GUARD * v[2] - v[0];
			case 2: return GUARD * v[2] + v[0];
			case 3: return GUARD * v[2] - v[1];
			default: return GUARD * v[2] + v[1];
			}
		};
		auto &in = poly[cur];
		auto &out = poly[cur ^ 1];
		int m = 0;
		for (int i = 0; i < n; i++)
		{
			const float *a = in[i];
			const float *b = in[(i + 1) % n];
			float da = dist(a), db = dist(b);
			if (da >= 0.f)
			{
				out[m][0] = a[0];
				out[m][1] = a[1];
				out[m][2] = a[2];
				m++;
			}
			if ((da >= 0.f) != (db >= 0.f))
			{
				float t = da / (da - db);
				out[m][0] = a[0] + (b[0] - a[0]) * t;
				out[m][1] = a[1] + (b[1] - a[1]) * t;
				out[m][2] = a[2] + (b[2] - a[2]) * t;
				m++;
			}
		}
		n = m;
		cur ^= 1;
	}
	if (n < 3) return;

	float sx[12], sy[12], iw[12];
	for (int i = 0; i < n; i++)
	{
		float inv = 1.f / poly[cur][i][2];
		sx[i] = (poly[cur][i][0] * inv * 0.5f + 0.5f) * WIDTH;
		sy[i] = (poly[cur][i][1] * inv * 0.5f + 0.5f) * HEIGHT;
		iw[i] = inv;
	}
	Rasterize(sx, sy, iw, n);
	hwCullStats.occluders.fetch_add(1, relaxed);
}

// A convex polygon: only the pixels it covers whole, each with its smallest inverse depth in it
// (1 / w is affine on the screen, so that is at one of the pixel's corners).
void HWOcclusion::Rasterize(const float *sx, const float *sy, const float *iw, int n)
{
	float area = 0.f;
	for (int i = 0; i < n; i++)
	{
		int j = (i + 1) % n;
		area += sx[i] * sy[j] - sx[j] * sy[i];
	}
	if (fabsf(area) < 1.f) return;	// under half a pixel
	float orient = area > 0.f ? 1.f : -1.f;

	// the inverse depth plane, from the vertex triangle spanning the most
	int best = 1;
	float bestArea = 0.f;
	for (int i = 1; i + 1 < n; i++)
	{
		float a = fabsf((sx[i] - sx[0]) * (sy[i + 1] - sy[0]) - (sx[i + 1] - sx[0]) * (sy[i] - sy[0]));
		if (a > bestArea)
		{
			bestArea = a;
			best = i;
		}
	}
	float ax = sx[best] - sx[0], ay = sy[best] - sy[0], aw = iw[best] - iw[0];
	float bx = sx[best + 1] - sx[0], by = sy[best + 1] - sy[0], bw = iw[best + 1] - iw[0];
	float det = ax * by - bx * ay;
	if (fabsf(det) < 1e-4f) return;
	float dA = (aw * by - bw * ay) / det;
	float dB = (bw * ax - aw * bx) / det;
	float dC = iw[0] - dA * sx[0] - dB * sy[0] + std::min(dA, 0.f) + std::min(dB, 0.f);

	// edge functions, inside >= 0, each at the pixel corner where it is lowest and a little inside against rounding
	float eA[12], eB[12], eC[12];
	float minx = FLT_MAX, maxx = -FLT_MAX, miny = FLT_MAX, maxy = -FLT_MAX;
	for (int i = 0; i < n; i++)
	{
		int j = (i + 1) % n;
		float A = -(sy[j] - sy[i]) * orient;
		float B = (sx[j] - sx[i]) * orient;
		float C = -(A * sx[i] + B * sy[i]);
		eA[i] = A;
		eB[i] = B;
		eC[i] = C + std::min(A, 0.f) + std::min(B, 0.f) - 1e-3f * (fabsf(A) + fabsf(B));
		minx = std::min(minx, sx[i]);
		maxx = std::max(maxx, sx[i]);
		miny = std::min(miny, sy[i]);
		maxy = std::max(maxy, sy[i]);
	}

	int x0 = std::max(0, (int)ceilf(minx)), x1 = std::min(WIDTH, (int)floorf(maxx));	// x1, y1 exclusive
	int y0 = std::max(0, (int)ceilf(miny)), y1 = std::min(HEIGHT, (int)floorf(maxy));
	bool wrote = false;
	for (int py = y0; py < y1; py++)
	{
		float lo = (float)x0, hi = (float)(x1 - 1);
		for (int k = 0; k < n && lo <= hi; k++)
		{
			float r = eB[k] * py + eC[k];
			if (eA[k] > 0.f) lo = std::max(lo, ceilf(-r / eA[k]));
			else if (eA[k] < 0.f) hi = std::min(hi, floorf(r / -eA[k]));
			else if (r < 0.f) hi = lo - 1.f;
		}
		if (lo > hi) continue;
		auto *row = &depth[py * WIDTH];
		float rowd = dB * py + dC;
		for (int px = (int)lo, end = (int)hi; px <= end; px++)
		{
			float d = dA * px + rowd;
			if (d > row[px].load(relaxed)) row[px].store(d, relaxed);
		}
		wrote = true;
	}
	if (wrote) any.store(true, relaxed);
}

bool HWOcclusion::BoxOccluded(const float mins[3], const float maxs[3]) const
{
	if (!active || !any.load(relaxed)) return false;
	if (eyeKnown)
	{
		// The faces turned to the eye hold the box's whole outline, in front of the rest of it - unless the box reaches
		// nearer than any occluder: a face the near plane cuts loses the part next to the eye the box is seen through
		// (an eye on a face's plane: the face is cut away, the box was culled while in view - MAP10 on the stand)
		for (int i = 0; i < 8; i++)
		{
			const float x = (i & 1) ? maxs[0] : mins[0], y = (i & 2) ? maxs[1] : mins[1], z = (i & 4) ? maxs[2] : mins[2];
			if (clip[3][0] * x + clip[3][1] * y + clip[3][2] * z + clip[3][3] < HWFrustum::OCCLUDER_NEAR_W) return false;
		}
		bool front = false;
		for (int axis = 0; axis < 3; axis++)
		{
			float at;
			if (eye[axis] < mins[axis]) at = mins[axis];
			else if (eye[axis] > maxs[axis]) at = maxs[axis];
			else continue;
			front = true;
			const int u = (axis + 1) % 3, v = (axis + 2) % 3;
			float face[4][3];
			for (int i = 0; i < 4; i++)
			{
				face[i][axis] = at;
				face[i][u] = (i == 1 || i == 2) ? maxs[u] : mins[u];
				face[i][v] = (i >= 2) ? maxs[v] : mins[v];
			}
			if (!PolygonOccluded(face, 4)) return false;
		}
		return front;	// (the eye inside the box: it is seen)
	}
	float pts[8][3];
	for (int i = 0; i < 8; i++)
	{
		pts[i][0] = (i & 1) ? maxs[0] : mins[0];
		pts[i][1] = (i & 2) ? maxs[1] : mins[1];
		pts[i][2] = (i & 4) ? maxs[2] : mins[2];
	}
	return PointsOccluded(pts, 8);
}

// A convex planar polygon: cut to the near plane and the screen (what is out of those is not drawn), then every pixel
// it touches, even in part, is tested with the polygon's nearest depth in that pixel: 1 / w is affine on the screen, so
// that is its plane's largest value at one of the pixel's corners, never more than its nearest corner's. A polygon seen
// edge on, its plane unknown, is tested with its nearest corner's depth in its whole screen rectangle.
bool HWOcclusion::PolygonOccluded(const float (*pts)[3], int count) const
{
	if (!active || !any.load(relaxed)) return false;
	if (count < 3 || count > 8) return PointsOccluded(pts, count);

	float poly[2][16][3];	// clip x, y, w
	for (int i = 0; i < count; i++)
	{
		const float *p = pts[i];
		poly[0][i][0] = clip[0][0] * p[0] + clip[0][1] * p[1] + clip[0][2] * p[2] + clip[0][3];
		poly[0][i][1] = clip[1][0] * p[0] + clip[1][1] * p[1] + clip[1][2] * p[2] + clip[1][3];
		poly[0][i][2] = clip[3][0] * p[0] + clip[3][1] * p[1] + clip[3][2] * p[2] + clip[3][3];
	}
	int n = count, cur = 0;
	for (int plane = 0; plane < 5 && n >= 3; plane++)
	{
		auto dist = [plane](const float *v) -> float
		{
			switch (plane)
			{
			case 0: return v[2] - HWFrustum::NEAR_W;
			case 1: return v[2] - v[0];
			case 2: return v[2] + v[0];
			case 3: return v[2] - v[1];
			default: return v[2] + v[1];
			}
		};
		auto &in = poly[cur];
		auto &out = poly[cur ^ 1];
		int m = 0;
		for (int i = 0; i < n && m < 15; i++)
		{
			const float *a = in[i];
			const float *b = in[(i + 1) % n];
			float da = dist(a), db = dist(b);
			if (da >= 0.f)
			{
				out[m][0] = a[0];
				out[m][1] = a[1];
				out[m][2] = a[2];
				m++;
			}
			if ((da >= 0.f) != (db >= 0.f))
			{
				float t = da / (da - db);
				out[m][0] = a[0] + (b[0] - a[0]) * t;
				out[m][1] = a[1] + (b[1] - a[1]) * t;
				out[m][2] = a[2] + (b[2] - a[2]) * t;
				m++;
			}
		}
		n = m;
		cur ^= 1;
	}
	if (n < 3) return true;	// nothing of it is drawn
	// a point of it on the screen nearer than every occluder (their parts are from OCCLUDER_NEAR_W on): seen - and the
	// depth plane of a polygon reaching next to the eye is no number to trust (a sprite at the camera was culled)
	for (int i = 0; i < n; i++)
	{
		if (poly[cur][i][2] < HWFrustum::OCCLUDER_NEAR_W) return false;
	}

	float sx[16], sy[16], iw[16];
	float minx = FLT_MAX, maxx = -FLT_MAX, miny = FLT_MAX, maxy = -FLT_MAX, maxiw = 0.f;
	for (int i = 0; i < n; i++)
	{
		const float inv = 1.f / poly[cur][i][2];
		sx[i] = (poly[cur][i][0] * inv * 0.5f + 0.5f) * WIDTH;
		sy[i] = (poly[cur][i][1] * inv * 0.5f + 0.5f) * HEIGHT;
		iw[i] = inv;
		minx = std::min(minx, sx[i]);
		maxx = std::max(maxx, sx[i]);
		miny = std::min(miny, sy[i]);
		maxy = std::max(maxy, sy[i]);
		maxiw = std::max(maxiw, inv);
	}
	const int x0 = std::max(0, (int)floorf(minx)), x1 = std::min(WIDTH - 1, (int)floorf(maxx));
	const int y0 = std::max(0, (int)floorf(miny)), y1 = std::min(HEIGHT - 1, (int)floorf(maxy));
	if (x0 > x1 || y0 > y1) return true;
	const float capTest = maxiw * 1.001f;

	float area = 0.f;
	for (int i = 0; i < n; i++)
	{
		const int j = (i + 1) % n;
		area += sx[i] * sy[j] - sx[j] * sy[i];
	}
	int best = 1;
	float bestArea = 0.f;
	for (int i = 1; i + 1 < n; i++)
	{
		const float a = fabsf((sx[i] - sx[0]) * (sy[i + 1] - sy[0]) - (sx[i + 1] - sx[0]) * (sy[i] - sy[0]));
		if (a > bestArea)
		{
			bestArea = a;
			best = i;
		}
	}
	if (fabsf(area) < 1.f || bestArea < 1.f)
	{
		// edge on: the rectangle at the nearest depth
		for (int py = y0; py <= y1; py++)
		{
			auto *row = &depth[py * WIDTH];
			for (int px = x0; px <= x1; px++)
			{
				if (!(capTest < row[px].load(relaxed))) return false;
			}
		}
		return true;
	}
	const float orient = area > 0.f ? 1.f : -1.f;
	const float ax = sx[best] - sx[0], ay = sy[best] - sy[0], aw = iw[best] - iw[0];
	const float bx = sx[best + 1] - sx[0], by = sy[best + 1] - sy[0], bw = iw[best + 1] - iw[0];
	const float det = ax * by - bx * ay;
	const float dA = (aw * by - bw * ay) / det;
	const float dB = (bw * ax - aw * bx) / det;
	const float dC = iw[0] - dA * sx[0] - dB * sy[0] + std::max(dA, 0.f) + std::max(dB, 0.f);	// at the pixel corner where it is largest

	// edge functions, inside >= 0, each at the pixel corner where it is largest and a little outside against rounding:
	// every pixel the polygon touches
	float eA[16], eB[16], eC[16];
	for (int i = 0; i < n; i++)
	{
		const int j = (i + 1) % n;
		const float A = -(sy[j] - sy[i]) * orient;
		const float B = (sx[j] - sx[i]) * orient;
		const float C = -(A * sx[i] + B * sy[i]);
		eA[i] = A;
		eB[i] = B;
		eC[i] = C + std::max(A, 0.f) + std::max(B, 0.f) + 1e-3f * (fabsf(A) + fabsf(B));
	}
	for (int py = y0; py <= y1; py++)
	{
		float lo = (float)x0, hi = (float)x1;
		for (int k = 0; k < n && lo <= hi; k++)
		{
			const float r = eB[k] * py + eC[k];
			if (eA[k] > 0.f) lo = std::max(lo, ceilf(-r / eA[k]));
			else if (eA[k] < 0.f) hi = std::min(hi, floorf(r / -eA[k]));
			else if (r < 0.f) hi = lo - 1.f;
		}
		if (lo > hi) continue;
		auto *row = &depth[py * WIDTH];
		const float rowd = dB * py + dC;
		for (int px = (int)lo, end = (int)hi; px <= end; px++)
		{
			const float test = std::min((dA * px + rowd) * 1.001f, capTest);
			if (!(test < row[px].load(relaxed))) return false;
		}
	}
	return true;
}

// The convex hull of the points: behind the buffer in every pixel the hull's screen rectangle touches
bool HWOcclusion::PointsOccluded(const float (*pts)[3], int count) const
{
	if (!active || !any.load(relaxed)) return false;

	float minx = FLT_MAX, maxx = -FLT_MAX, miny = FLT_MAX, maxy = -FLT_MAX, maxiw = 0.f;
	for (int i = 0; i < count; i++)
	{
		float x = pts[i][0], y = pts[i][1], z = pts[i][2];
		float w = clip[3][0] * x + clip[3][1] * y + clip[3][2] * z + clip[3][3];
		if (w < HWFrustum::OCCLUDER_NEAR_W) return false;	// reaches nearer than any occluder
		float inv = 1.f / w;
		float sx = ((clip[0][0] * x + clip[0][1] * y + clip[0][2] * z + clip[0][3]) * inv * 0.5f + 0.5f) * WIDTH;
		float sy = ((clip[1][0] * x + clip[1][1] * y + clip[1][2] * z + clip[1][3]) * inv * 0.5f + 0.5f) * HEIGHT;
		minx = std::min(minx, sx);
		maxx = std::max(maxx, sx);
		miny = std::min(miny, sy);
		maxy = std::max(maxy, sy);
		maxiw = std::max(maxiw, inv);	// w is linear: the hull's nearest point is one of the points
	}
	if (maxx < 0.f || maxy < 0.f || minx >= WIDTH || miny >= HEIGHT) return true;	// off the screen

	int x0 = (int)std::max(minx, 0.f), x1 = (int)std::min(maxx, WIDTH - 1.f);
	int y0 = (int)std::max(miny, 0.f), y1 = (int)std::min(maxy, HEIGHT - 1.f);
	float test = maxiw * 1.001f;	// strictly behind, with room for rounding
	for (int py = y0; py <= y1; py++)
	{
		auto *row = &depth[py * WIDTH];
		for (int px = x0; px <= x1; px++)
		{
			if (!(test < row[px].load(relaxed))) return false;
		}
	}
	return true;
}

//==========================================================================
//
// The heights of the BSP
//
//==========================================================================

void HWCullHeights::Update(FLevelLocals *lev, bool refresh)
{
	if (lev != level || lev->nodes.Size() != numNodes || lev->subsectors.Size() != numSubs || lev->sectors.Size() != numSectors ||
		lev->nodes.Data() != nodesData || lev->subsectors.Data() != subsData || lev->sectors.Data() != sectorsData)
	{
		level = lev;
		Rebuild();
		return;
	}
	if (!refresh) return;

	// the sectors that moved, changed their skies, portals, 3D floors or height sectors
	for (unsigned i = 0; i < numSectors; i++)
	{
		Range r = SectorRange(i);
		if (r == sectorRange[i]) continue;
		sectorRange[i] = r;
		for (int k = sectorSubStart[i]; k < sectorSubStart[i + 1]; k++)
		{
			int s = sectorSubList[k];
			Range sr = SubsectorRange(s);
			if (sr == subRange[s]) continue;
			subRange[s] = sr;
			Propagate(subParent[s]);
		}
	}
}

void HWCullHeights::Rebuild()
{
	numNodes = level->nodes.Size();
	numSubs = level->subsectors.Size();
	numSectors = level->sectors.Size();
	nodesData = level->nodes.Data();
	subsData = level->subsectors.Data();
	sectorsData = level->sectors.Data();

	sectorBox.Resize(numSectors * 4);
	for (unsigned i = 0; i < numSectors; i++)
	{
		auto &sec = level->sectors[i];
		float l = FLT_MAX, b = FLT_MAX, r = -FLT_MAX, t = -FLT_MAX;
		for (auto line : sec.Lines)
		{
			for (vertex_t *v : { line->v1, line->v2 })
			{
				l = std::min(l, (float)v->fX());
				r = std::max(r, (float)v->fX());
				b = std::min(b, (float)v->fY());
				t = std::max(t, (float)v->fY());
			}
		}
		if (l > r) l = b = r = t = 0.f;
		sectorBox[i * 4 + 0] = l;
		sectorBox[i * 4 + 1] = b;
		sectorBox[i * 4 + 2] = r;
		sectorBox[i * 4 + 3] = t;
	}
	sectorRange.Resize(numSectors);
	for (unsigned i = 0; i < numSectors; i++) sectorRange[i] = SectorRange(i);

	// the subsectors whose heights each sector's are part of: its own, those it renders the planes of and those
	// across its lines (see SubsectorRange)
	sectorSubStart.Resize(numSectors + 1);
	for (auto &s : sectorSubStart) s = 0;
	TArray<int> deps;
	for (auto &sub : level->subsectors)
	{
		SubsectorSectors(sub, deps);
		for (int s : deps) sectorSubStart[s + 1]++;
	}
	for (unsigned i = 0; i < numSectors; i++) sectorSubStart[i + 1] += sectorSubStart[i];
	sectorSubList.Resize(sectorSubStart[numSectors]);
	TArray<int> fill(numSectors, true);
	for (unsigned i = 0; i < numSectors; i++) fill[i] = sectorSubStart[i];
	for (auto &sub : level->subsectors)
	{
		SubsectorSectors(sub, deps);
		for (int s : deps) sectorSubList[fill[s]++] = sub.Index();
	}

	subRange.Resize(numSubs);
	for (unsigned i = 0; i < numSubs; i++) subRange[i] = SubsectorRange(i);

	// the node heights, children before parents
	nodeParent.Resize(numNodes);
	subParent.Resize(numSubs);
	nodeRange.Resize(numNodes);
	for (auto &p : nodeParent) p = -1;
	for (auto &p : subParent) p = -1;
	for (auto &r : nodeRange) r = { -UNLIMITED, UNLIMITED, true };
	if (numNodes > 0)
	{
		TArray<int> order, stack;
		order.Reserve(0);
		stack.Push(level->HeadNode()->Index());
		while (stack.Size() > 0)
		{
			int n;
			stack.Pop(n);
			order.Push(n);
			node_t &node = level->nodes[n];
			for (int c = 0; c < 2; c++)
			{
				void *child = node.children[c];
				if ((size_t)child & 1)
				{
					subParent[((subsector_t *)((uint8_t *)child - 1))->Index()] = n;
				}
				else
				{
					int cn = ((node_t *)child)->Index();
					nodeParent[cn] = n;
					stack.Push(cn);
				}
			}
		}
		for (int i = (int)order.Size() - 1; i >= 0; i--) nodeRange[order[i]] = NodeRange(order[i]);
	}
}

// from the lowest to the highest plane over the sector, a sky or a portal plane without limit
HWCullHeights::Range HWCullHeights::SectorRange(int index) const
{
	sector_t *sec = &level->sectors[index];
	const float *box = &sectorBox[index * 4];
	float lo = FLT_MAX, hi = -FLT_MAX;
	auto addPlane = [&](const secplane_t &plane)
	{
		if (!plane.isSlope())
		{
			float z = (float)plane.ZatPoint(0., 0.);
			lo = std::min(lo, z);
			hi = std::max(hi, z);
		}
		else for (int c = 0; c < 4; c++)
		{
			float z = (float)plane.ZatPoint((double)box[(c & 1) ? 2 : 0], (double)box[(c & 2) ? 3 : 1]);
			lo = std::min(lo, z);
			hi = std::max(hi, z);
		}
	};
	addPlane(sec->floorplane);
	addPlane(sec->ceilingplane);
	bool up = sec->GetTexture(sector_t::ceiling) == skyflatnum || sec->Portals[sector_t::ceiling] != 0;
	bool down = sec->GetTexture(sector_t::floor) == skyflatnum || sec->Portals[sector_t::floor] != 0;
	for (F3DFloor *ff : sec->e->XFloor.ffloors)
	{
		if (!(ff->flags & FF_EXISTS)) continue;
		addPlane(*ff->top.plane);
		addPlane(*ff->bottom.plane);
	}
	if (sector_t *hs = sec->GetHeightSec())
	{
		// the fake planes hw_FakeFlat makes from it
		addPlane(hs->floorplane);
		addPlane(hs->ceilingplane);
		if (hs->GetTexture(sector_t::ceiling) == skyflatnum || hs->GetTexture(sector_t::floor) == skyflatnum ||
			hs->Portals[sector_t::ceiling] != 0 || hs->Portals[sector_t::floor] != 0)
		{
			up = down = true;
		}
	}
	if (up) hi = std::max(hi, UNLIMITED);
	if (down) lo = std::min(lo, -UNLIMITED);
	return { lo, hi, false };
}

// The sectors whose heights a subsector's surfaces may be drawn with: its own, the one it renders the planes of, and
// those on the other side of its lines (see SubsectorRange).
void HWCullHeights::SubsectorSectors(const subsector_t &sub, TArray<int> &out) const
{
	out.Clear();
	auto add = [&](const sector_t *sec)
	{
		if (!sec) return;
		int s = sec->Index();
		for (int o : out) if (o == s) return;
		out.Push(s);
	};
	add(sub.sector);
	add(sub.render_sector);
	for (uint32_t i = 0; i < sub.numlines; i++) add(sub.firstline[i].backsector);
}

// Its own sector's heights, those of the sector it renders the planes of, and for each line what HWWall::Process
// may draw out of them with the back sector's heights. A wall stays within its front sector unless: a mid texture or
// a fog sheet (they reach to the higher ceiling and the lower floor of both sectors), a line portal (the back
// opening), ML_DRAWFULLHEIGHT, sky ceilings or floors on both sides (the sky wall starts at the back plane), a sloped
// plane crossing the other sector's at one end (no clamping then), the back sector's 3D floor sides or height
// sectors (fake planes): then the back sector's whole range counts. Lines whose missing upper or lower texture starts
// a render hack, and hacked subsectors, make the subsector one never culled.
HWCullHeights::Range HWCullHeights::SubsectorRange(int index) const
{
	subsector_t &sub = level->subsectors[index];
	if (!sub.sector) return { -UNLIMITED, UNLIMITED, true };
	sector_t *front = sub.sector;
	Range r = sectorRange[front->Index()];
	auto add = [&](const Range &rr)
	{
		r.lo = std::min(r.lo, rr.lo);
		r.hi = std::max(r.hi, rr.hi);
		r.always |= rr.always;
	};
	if (sub.render_sector && sub.render_sector != front) add(sectorRange[sub.render_sector->Index()]);
	if (sub.hacked & 1) r.always = true;

	for (uint32_t i = 0; i < sub.numlines; i++)
	{
		seg_t &seg = sub.firstline[i];
		sector_t *back = seg.backsector;
		line_t *line = seg.linedef;
		side_t *side = seg.sidedef;
		if (!back || back == front || !line || !side) continue;

		const Range &backRange = sectorRange[back->Index()];
		if (front->GetHeightSec() || back->GetHeightSec() || line->isVisualPortal() || (line->flags & (ML_DRAWFULLHEIGHT | ML_3DMIDTEX)) ||
			back->e->XFloor.ffloors.Size() > 0 || ValidTexture(side->GetTexture(side_t::mid)) ||
			(front->Colormap.FadeColor.d & 0xffffff) != 0)	// CheckFog draws a fog sheet only from a fogged front sector
		{
			add(backRange);
			continue;
		}

		vertex_t *v[2] = { line->v1, line->v2 };
		float ffh[2], fch[2], bfh[2], bch[2];
		for (int e = 0; e < 2; e++)
		{
			ffh[e] = (float)front->floorplane.ZatPoint(v[e]);
			fch[e] = (float)front->ceilingplane.ZatPoint(v[e]);
			bfh[e] = (float)back->floorplane.ZatPoint(v[e]);
			bch[e] = (float)back->ceilingplane.ZatPoint(v[e]);
		}
		bool skyCeilings = front->GetTexture(sector_t::ceiling) == skyflatnum && back->GetTexture(sector_t::ceiling) == skyflatnum;
		bool skyFloors = front->GetTexture(sector_t::floor) == skyflatnum && back->GetTexture(sector_t::floor) == skyflatnum;
		int ceilingBelowFloor = (bch[0] < ffh[0]) + (bch[1] < ffh[1]);
		int floorAboveCeiling = (bfh[0] > fch[0]) + (bfh[1] > fch[1]);
		if (skyCeilings || skyFloors || ceilingBelowFloor == 1 || floorAboveCeiling == 1)
		{
			add(backRange);
			continue;
		}

		// a missing texture on an upper or lower part that is there: the render hacks fill the hole
		bool upper = !skyCeilings && (bch[0] < fch[0] || bch[1] < fch[1]);
		bool lower = bfh[0] > ffh[0] || bfh[1] > ffh[1];
		if ((upper && !ValidTexture(side->GetTexture(side_t::top))) || (lower && !ValidTexture(side->GetTexture(side_t::bottom))))
			r.always = true;
	}
	return r;
}

HWCullHeights::Range HWCullHeights::Child(void *child) const
{
	if ((size_t)child & 1) return subRange[((subsector_t *)((uint8_t *)child - 1))->Index()];
	return nodeRange[((node_t *)child)->Index()];
}

HWCullHeights::Range HWCullHeights::NodeRange(int index) const
{
	node_t &node = level->nodes[index];
	Range a = Child(node.children[0]);
	Range b = Child(node.children[1]);
	return { std::min(a.lo, b.lo), std::max(a.hi, b.hi), a.always || b.always };
}

void HWCullHeights::Propagate(int node)
{
	while (node >= 0)
	{
		Range r = NodeRange(node);
		if (r == nodeRange[node]) return;
		nodeRange[node] = r;
		node = nodeParent[node];
	}
}

//==========================================================================
//
// The scene's tests
//
//==========================================================================

void HW_BeginCulling(HWFrustum &frustum, FLevelLocals *level, const HWViewpointUniforms &uniforms, bool ortho, bool outOfBounds, bool mainView)
{
	if (mainView)
	{
		hwCullStats.nodes.store(0, relaxed);
		hwCullStats.nodesFrustum.store(0, relaxed);
		hwCullStats.nodesOccluded.store(0, relaxed);
		hwCullStats.subsectors.store(0, relaxed);
		hwCullStats.subsectorsFrustum.store(0, relaxed);
		hwCullStats.subsectorsOccluded.store(0, relaxed);
		hwCullStats.sprites.store(0, relaxed);
		hwCullStats.spritesFrustum.store(0, relaxed);
		hwCullStats.spritesOccluded.store(0, relaxed);
		hwCullStats.lightsCulled.store(0, relaxed);
		hwCullStats.occluders.store(0, relaxed);
		hwCullStats.walls.store(0, relaxed);
		hwCullStats.wallsFrustum.store(0, relaxed);
		hwCullStats.wallsOccluded.store(0, relaxed);
		hwCullStats.wallParts.store(0, relaxed);
		hwCullStats.wallPartsFrustum.store(0, relaxed);
		hwCullStats.wallPartsOccluded.store(0, relaxed);
		hwCullStats.planes.store(0, relaxed);
		hwCullStats.planesFrustum.store(0, relaxed);
		hwCullStats.planesOccluded.store(0, relaxed);
	}

	frustum.valid = frustum.cullFrustum = frustum.cullLights = false;
	hwOcclusion.End();
	// an orthographic projection has no near plane in w, and the out of bounds views have clippers of their own
	if (ortho || outOfBounds || level->subsectors.Size() == 0) return;
	if (!r_cull_frustum && !r_cull_occlusion && !r_cull_lights) return;

	frustum.Setup(uniforms.ProjectionMatrix, uniforms.ViewMatrix);
	frustum.cullFrustum = r_cull_frustum;
	frustum.cullLights = r_cull_lights;
	if (r_cull_frustum || r_cull_occlusion)
	{
		hwCullHeights.Update(level, mainView);
		hwOcclusion.Begin(frustum, uniforms, r_cull_occlusion);
	}
}

void HW_EndCulling()
{
	hwOcclusion.End();
}

static bool BoxCulled(const HWFrustum &frustum, const float mins[3], const float maxs[3], int &mask, std::atomic<unsigned> &frustumStat, std::atomic<unsigned> &occludedStat)
{
	if (frustum.cullFrustum && mask != 0 && !frustum.BoxVisible(mins, maxs, mask))
	{
		frustumStat.fetch_add(1, relaxed);
		return true;
	}
	if (hwOcclusion.BoxOccluded(mins, maxs))
	{
		occludedStat.fetch_add(1, relaxed);
		return true;
	}
	return false;
}

bool HW_NodeChildVisible(const HWFrustum &frustum, void *child, const float *bbox, int &mask)
{
	if (!frustum.valid || (!frustum.cullFrustum && !hwOcclusion.Active())) return true;
	auto r = hwCullHeights.Child(child);
	if (r.always || r.lo > r.hi) return true;
	const float m = HW_CULL_SPRITE_MARGIN;	// the things below it are drawn with it
	const float mins[3] = { bbox[BOXLEFT] - m, bbox[BOXBOTTOM] - m, r.lo - m };
	const float maxs[3] = { bbox[BOXRIGHT] + m, bbox[BOXTOP] + m, r.hi + m };
	hwCullStats.nodes.fetch_add(1, relaxed);
	return !BoxCulled(frustum, mins, maxs, mask, hwCullStats.nodesFrustum, hwCullStats.nodesOccluded);
}

bool HW_SubsectorVisible(const HWFrustum &frustum, subsector_t *sub, float margin, int mask)
{
	if (!frustum.valid || (!frustum.cullFrustum && !hwOcclusion.Active())) return true;
	auto &bb = sub->bbox;
	if (bb.Left() > bb.Right() || bb.Bottom() > bb.Top()) return true;
	auto r = hwCullHeights.Subsector(sub->Index());
	if (r.always || r.lo > r.hi) return true;
	const float mins[3] = { (float)bb.Left() - margin, (float)bb.Bottom() - margin, r.lo - margin };
	const float maxs[3] = { (float)bb.Right() + margin, (float)bb.Top() + margin, r.hi + margin };
	hwCullStats.subsectors.fetch_add(1, relaxed);
	return !BoxCulled(frustum, mins, maxs, mask, hwCullStats.subsectorsFrustum, hwCullStats.subsectorsOccluded);
}

static bool QuadHidden(const HWFrustum &frustum, const float (*q)[3], std::atomic<unsigned> &frustumStat, std::atomic<unsigned> &occludedStat)
{
	if (frustum.cullFrustum)
	{
		for (auto &pl : frustum.planes)
		{
			bool allOut = true;
			for (int i = 0; i < 4; i++) allOut &= pl[0] * q[i][0] + pl[1] * q[i][1] + pl[2] * q[i][2] + pl[3] < 0.f;
			if (allOut)
			{
				frustumStat.fetch_add(1, relaxed);
				return true;
			}
		}
	}
	if (hwOcclusion.PolygonOccluded(q, 4))
	{
		occludedStat.fetch_add(1, relaxed);
		return true;
	}
	return false;
}

bool HW_WallPartHidden(const HWFrustum &frustum, float x1, float y1, float x2, float y2, const float ztop[2], const float zbottom[2])
{
	if (!frustum.valid || (!frustum.cullFrustum && !hwOcclusion.Active())) return false;
	if (!(ztop[0] >= zbottom[0] && ztop[1] >= zbottom[1])) return false;	// (crossed: not a convex quad)
	const float q[4][3] = { { x1, y1, zbottom[0] }, { x1, y1, ztop[0] }, { x2, y2, ztop[1] }, { x2, y2, zbottom[1] } };
	hwCullStats.wallParts.fetch_add(1, relaxed);
	return QuadHidden(frustum, q, hwCullStats.wallPartsFrustum, hwCullStats.wallPartsOccluded);
}

bool HW_PlaneHidden(const HWFrustum &frustum, const BoundingRect &bounds, const secplane_t &plane)
{
	if (!frustum.valid || (!frustum.cullFrustum && !hwOcclusion.Active())) return false;
	const double xl = std::min(bounds.left, bounds.right), xh = std::max(bounds.left, bounds.right);
	const double yl = std::min(bounds.top, bounds.bottom), yh = std::max(bounds.top, bounds.bottom);
	if (!(xl <= xh && yl <= yh) || xh - xl > 65536. || yh - yl > 65536.) return false;	// (empty)
	// the plane over the bounds: a convex quad on it holding the section's flat
	const float q[4][3] = {
		{ (float)xl, (float)yl, (float)plane.ZatPoint(xl, yl) },
		{ (float)xh, (float)yl, (float)plane.ZatPoint(xh, yl) },
		{ (float)xh, (float)yh, (float)plane.ZatPoint(xh, yh) },
		{ (float)xl, (float)yh, (float)plane.ZatPoint(xl, yh) } };
	hwCullStats.planes.fetch_add(1, relaxed);
	return QuadHidden(frustum, q, hwCullStats.planesFrustum, hwCullStats.planesOccluded);
}

bool HW_SpriteVisible(const HWFrustum &frustum, float x1, float y1, float z1, float x2, float y2, float z2, float px, float py, float pz, float offx, float offy, bool plainQuad)
{
	if (!frustum.valid || (!frustum.cullFrustum && !hwOcclusion.Active())) return true;
	float eye[3];
	if (plainQuad && hwOcclusion.Eye(eye))
	{
		// The quad itself (2026-12-18: the sphere bound below is several times the sprite, it kept most of those behind
		// walls), moved 16 units to the eye: sprites are drawn with a depth bias to it (-1, -128)
		float q[4][3] = { { x1, y1, z1 }, { x2, y2, z1 }, { x2, y2, z2 }, { x1, y1, z2 } };
		hwCullStats.sprites.fetch_add(1, relaxed);
		if (frustum.cullFrustum)
		{
			for (auto &pl : frustum.planes)
			{
				bool allOut = true;
				for (auto &p : q) allOut &= pl[0] * p[0] + pl[1] * p[1] + pl[2] * p[2] + pl[3] < 0.f;
				if (allOut)
				{
					hwCullStats.spritesFrustum.fetch_add(1, relaxed);
					return false;
				}
			}
		}
		// the eye within those 16 units of the quad's plane: moved, the quad leaves what it covers next to the eye (a
		// thing at the camera: its quad through the eye, drawn over the whole screen with depth clamping)
		{
			const float ax = q[1][0] - q[0][0], ay = q[1][1] - q[0][1], az = q[1][2] - q[0][2];
			const float bx = q[3][0] - q[0][0], by = q[3][1] - q[0][1], bz = q[3][2] - q[0][2];
			const float nx = ay * bz - az * by, ny = az * bx - ax * bz, nz = ax * by - ay * bx;
			const float nlen = sqrtf(nx * nx + ny * ny + nz * nz);
			if (!(nlen > 0.f)) return true;
			const float dist = fabsf(nx * (eye[0] - q[0][0]) + ny * (eye[1] - q[0][1]) + nz * (eye[2] - q[0][2])) / nlen;
			if (dist <= 16.f) return true;
		}
		for (auto &p : q)
		{
			const float dx = eye[0] - p[0], dy = eye[1] - p[1], dz = eye[2] - p[2];
			const float len = sqrtf(dx * dx + dy * dy + dz * dz);
			if (len <= 16.f) return true;	// (at the eye)
			const float k = 16.f / len;
			p[0] += dx * k;
			p[1] += dy * k;
			p[2] += dz * k;
		}
		if (hwOcclusion.PolygonOccluded(q, 4))
		{
			hwCullStats.spritesOccluded.fetch_add(1, relaxed);
			return false;
		}
		return true;
	}
	// CalculateVertices turns the quad (billboarding, roll, pitch, flat and wall sprites) about the thing's position
	// p and about a centre of the sprite and moves it by the sprite offsets: a corner stays within a diagonal,
	// 3 |p - c| and twice the offsets of its centre c
	float cx = (x1 + x2) * 0.5f, cy = (y1 + y2) * 0.5f, cz = (z1 + z2) * 0.5f;
	float dx = x2 - x1, dy = y2 - y1, dz = z2 - z1;
	float ox = px - cx, oy = py - cy, oz = pz - cz;
	float radius = sqrtf(dx * dx + dy * dy + dz * dz) + 3.f * sqrtf(ox * ox + oy * oy + oz * oz) + 2.f * sqrtf(offx * offx + offy * offy) + 16.f;
	hwCullStats.sprites.fetch_add(1, relaxed);
	if (frustum.cullFrustum && !frustum.SphereVisible(cx, cy, cz, radius))
	{
		hwCullStats.spritesFrustum.fetch_add(1, relaxed);
		return false;
	}
	const float mins[3] = { cx - radius, cy - radius, cz - radius };
	const float maxs[3] = { cx + radius, cy + radius, cz + radius };
	if (hwOcclusion.BoxOccluded(mins, maxs))
	{
		hwCullStats.spritesOccluded.fetch_add(1, relaxed);
		return false;
	}
	return true;
}

ADD_STAT(culling)
{
	FString out;
	out.Format("Culling (r_cull_frustum %d, r_cull_occlusion %d, r_cull_lights %d), last view:\n"
		"BSP nodes %u: %u out of the frustum, %u occluded\n"
		"Subsectors %u: %u out of the frustum, %u occluded\n"
		"Sprites %u: %u out of the frustum, %u occluded\n"
		"Lines %u: %u out of the frustum, %u occluded\n"
		"Wall parts %u: %u out of the frustum, %u occluded\n"
		"Planes %u: %u out of the frustum, %u occluded\n"
		"Light list entries culled %u, occluders %u",
		*r_cull_frustum ? 1 : 0, *r_cull_occlusion ? 1 : 0, *r_cull_lights ? 1 : 0,
		hwCullStats.nodes.load(relaxed), hwCullStats.nodesFrustum.load(relaxed), hwCullStats.nodesOccluded.load(relaxed),
		hwCullStats.subsectors.load(relaxed), hwCullStats.subsectorsFrustum.load(relaxed), hwCullStats.subsectorsOccluded.load(relaxed),
		hwCullStats.sprites.load(relaxed), hwCullStats.spritesFrustum.load(relaxed), hwCullStats.spritesOccluded.load(relaxed),
		hwCullStats.walls.load(relaxed), hwCullStats.wallsFrustum.load(relaxed), hwCullStats.wallsOccluded.load(relaxed),
		hwCullStats.wallParts.load(relaxed), hwCullStats.wallPartsFrustum.load(relaxed), hwCullStats.wallPartsOccluded.load(relaxed),
		hwCullStats.planes.load(relaxed), hwCullStats.planesFrustum.load(relaxed), hwCullStats.planesOccluded.load(relaxed),
		hwCullStats.lightsCulled.load(relaxed), hwCullStats.occluders.load(relaxed));
	return out;
}
