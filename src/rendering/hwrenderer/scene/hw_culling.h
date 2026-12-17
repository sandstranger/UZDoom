#pragma once

/*
** hw_culling.h
** Frustum, occlusion and light culling of the hardware renderers' scenes (on the CPU, made for Android's GPUs).
**
** The BSP traversal culls with the angular clipper: what one-sided walls and closed lines hide horizontally, and
** the horizontal part of the view cone, which takes in everything around the viewer once the view tilts more than
** 46 degrees. This adds, for every scene (each viewpoint, portal, mirror and eye of its own):
**   - the view frustum in 3D (its side planes and a near plane, from the scene's matrices): BSP nodes by their boxes
**     with the heights below them (all floors, ceilings and 3D floors; a sky or a portal plane without limit),
**     subsectors (their walls, flats and particles), sprites and the dynamic lights of every lit surface. The BSP is
**     the hierarchy: a node out of the frustum takes its whole subtree with it, and the planes a node is wholly
**     inside of are not tested again below it (a plane mask passed down the traversal);
**   - occlusion by a coarse depth buffer (256 x 128) the traversal fills front to back with what is drawn opaque:
**     one-sided walls, the upper and lower parts of two-sided lines (lintels, windows, steps, ledges) and solid
**     3D floor sides, each rasterized conservatively (only pixels it covers whole, at its farthest depth in each).
**     BSP nodes, subsectors, lines and sprites wholly behind it are left out: the walls behind steps, above lintels
**     and below window sills, things below a ledge - all of which the angular clipper lets through. Lines are tested
**     one by one (their whole quad), as a subsector's box from floor to ceiling is rarely hidden whole in Doom maps.
**     A line's quad and the faces of a box turned to the viewer are tested as polygons: every pixel they touch with
**     their own nearest depth in it, the part in front of the near plane cut off (2026-12-18: the test of a whole
**     screen rectangle at the nearest point's depth kept every box reaching the viewer and most oblique walls).
**   - lights: a light whose sphere is out of the frustum lights nothing that can be seen, so the walls, flats and
**     models leave it out of their light lists (less work in every lit pixel's light loop).
** Everything is conservative: what may be visible is drawn. GPU occlusion queries are not used: a tiler gives their
** answers frames late, and every query breaks its render pass.
*/

#include <atomic>
#include <stdint.h>
#include "tarray.h"

struct node_t;
struct subsector_t;
struct secplane_t;
struct BoundingRect;
struct sector_t;
struct seg_t;
struct FDynamicLight;
struct FLevelLocals;
struct HWViewpointUniforms;
class VSMatrix;

// The frustum of one scene, kept with its HWDrawInfo: the walls and flats of a scene may set up their lights when
// they are drawn, after the scenes of its portals were set up.
struct HWFrustum
{
	// The frustum's near plane is the eye's: the GLES renderer clamps depth (EXT_depth_clamp), with no near plane
	// clipping everything in front of the eye is drawn, up to a quad through the eye covering the screen (a thing at
	// the camera). Tested polygons are cut just in front of it (NEAR_W), and what goes into the depth buffer as an
	// occluder only from the projection's near plane (FrameBuffer::GetZNear): nearer is drawn only with depth clamping,
	// and whatever reaches nearer than that is seen. (2026-12-18: one near plane at 1 for all of them)
	static constexpr float FRUSTUM_NEAR_W = 0.f;
	static constexpr float NEAR_W = 0.001f;
	static constexpr float OCCLUDER_NEAR_W = 5.f;

	bool valid = false;		// the planes are set up (not for orthographic and out of bounds views)
	bool cullFrustum = false;	// BSP nodes, subsectors and sprites (r_cull_frustum)
	bool cullLights = false;	// the lights of the walls, flats and models (r_cull_lights)
	float clip[4][4];		// a map point (x, y, z height, 1) to clip coordinates: clip[row] . point
	float planes[5][4];		// left, right, bottom, top, near; normalized, inside where >= 0

	static constexpr int ALL_PLANES = 31;

	void Setup(const VSMatrix &projection, const VSMatrix &view);
	// mask: the planes to test; those the box is wholly inside of are taken out of it
	bool BoxVisible(const float mins[3], const float maxs[3], int &mask) const;
	bool BoxVisible(const float mins[3], const float maxs[3]) const { int mask = ALL_PLANES; return BoxVisible(mins, maxs, mask); }
	bool SphereVisible(float x, float y, float z, float radius) const;
	// a dynamic light lighting a surface of the given portal group: may it light something in the frustum?
	bool LightVisible(FDynamicLight *light, int portalgroup, double ticFrac) const;
};

// The coarse depth buffer of the scene being set up. One for all: the scenes are set up one after the other,
// and nothing reads it after its scene's traversal. Written by the traversal, read by it and by the worker thread's
// sprite jobs: its values only grow, so relaxed atomics and stale reads only ever make it see less occlusion.
class HWOcclusion
{
public:
	static constexpr int WIDTH = 256;
	static constexpr int HEIGHT = 128;

	void Begin(const HWFrustum &frustum, const HWViewpointUniforms &uniforms, bool enable);
	void End() { active = false; }
	bool Active() const { return active; }

	// the opaque parts of a wall about to be drawn (the traversal thread)
	void AddWall(seg_t *seg, sector_t *front, sector_t *back);
	bool BoxOccluded(const float mins[3], const float maxs[3]) const;
	bool PointsOccluded(const float (*pts)[3], int count) const;
	// a convex planar polygon (at most 8 corners): each pixel it touches tested with its own nearest depth there
	bool PolygonOccluded(const float (*pts)[3], int count) const;
	// the scene's centre of projection, false: not known
	bool Eye(float out[3]) const { if (eyeKnown) { out[0] = eye[0]; out[1] = eye[1]; out[2] = eye[2]; } return eyeKnown; }

private:
	bool active = false;
	std::atomic<bool> any{ false };
	float clip[4][4];
	float eye[3];			// the scene's centre of projection (where clip x, y and w are 0), for a box's front faces
	bool eyeKnown = false;
	bool clipLine = false;
	float lineX = 0, lineY = 0, lineDX = 0, lineDY = 0;	// a line portal's clip line: only what is behind it is drawn
	float clipHeight = 0, clipHeightDir = 0;	// a reflective flat's clip plane
	std::atomic<float> depth[WIDTH * HEIGHT];	// inverse view distance (1 / w) of the nearest occluder's farthest point in the pixel, 0 none

	bool PointDrawn(float x, float y, float z) const;
	void AddQuad(float x1, float y1, float x2, float y2, float b1, float t1, float b2, float t2);
	void Rasterize(const float *sx, const float *sy, const float *iw, int count);
};

// The heights of the BSP: for every node and subsector the lowest and highest point drawn below it. Kept up to date
// incrementally: per frame the sectors' heights are compared, and the subsectors and nodes above a moved one updated.
// 'always': never culled - a subsector whose walls start the render hacks (missing upper and lower textures fill the
// hole from neighbouring subsectors, hacked subsectors draw other sectors' planes), and every node above one.
// A subsector's walls may take the back sector's heights (see SubsectorRange). Subsectors holding polyobjects are
// never culled either (DoSubsector): those move, and two-sided ones are drawn with their own sector's heights.
class HWCullHeights
{
public:
	struct Range
	{
		float lo, hi;
		bool always;
		bool operator==(const Range &o) const { return lo == o.lo && hi == o.hi && always == o.always; }
	};

	void Update(FLevelLocals *level, bool refresh);
	Range Child(void *child) const;				// a node's child: a node or a subsector (bit 0 set)
	Range Subsector(int index) const { return subRange[index]; }

private:
	FLevelLocals *level = nullptr;
	const void *nodesData = nullptr, *subsData = nullptr, *sectorsData = nullptr;
	unsigned numNodes = 0, numSubs = 0, numSectors = 0;

	TArray<Range> sectorRange, subRange, nodeRange;
	TArray<float> sectorBox;					// left, bottom, right, top of every sector, for its slopes
	TArray<int> nodeParent, subParent;
	TArray<int> sectorSubStart, sectorSubList;	// the subsectors of every sector (and those it renders the planes of)

	void Rebuild();
	void SubsectorSectors(const subsector_t &sub, TArray<int> &out) const;
	Range SectorRange(int index) const;
	Range SubsectorRange(int index) const;
	Range NodeRange(int index) const;
	void Propagate(int node);
};

struct HWCullStats
{
	std::atomic<unsigned> nodes{}, nodesFrustum{}, nodesOccluded{};
	std::atomic<unsigned> subsectors{}, subsectorsFrustum{}, subsectorsOccluded{};
	std::atomic<unsigned> sprites{}, spritesFrustum{}, spritesOccluded{};
	std::atomic<unsigned> lightsCulled{};
	std::atomic<unsigned> occluders{};
	std::atomic<unsigned> walls{}, wallsFrustum{}, wallsOccluded{};
	std::atomic<unsigned> wallParts{}, wallPartsFrustum{}, wallPartsOccluded{};
	std::atomic<unsigned> planes{}, planesFrustum{}, planesOccluded{};
};

extern HWOcclusion hwOcclusion;
extern HWCullHeights hwCullHeights;
extern HWCullStats hwCullStats;

// begins a scene's culling (HWDrawInfo::CreateScene); mainView: a view of its own, not a portal (heights refresh)
void HW_BeginCulling(HWFrustum &frustum, FLevelLocals *level, const HWViewpointUniforms &uniforms, bool ortho, bool outOfBounds, bool mainView);
void HW_EndCulling();
// a BSP node's child box (bbox: top, bottom, left, right) with the heights below it, grown by the sprite margin;
// mask: the frustum planes its parent is not wholly inside of, narrowed to the child's
bool HW_NodeChildVisible(const HWFrustum &frustum, void *child, const float *bbox, int &mask);
// a subsector's box (margin: grown for the sprites and particles reaching out of it); mask: its node's planes
bool HW_SubsectorVisible(const HWFrustum &frustum, subsector_t *sub, float margin, int mask = HWFrustum::ALL_PLANES);
// a line about to be drawn whole from seg's side (AddLine): out of the frustum or wholly behind the depth buffer?
bool HW_LineVisible(const HWFrustum &frustum, seg_t *seg, sector_t *front, sector_t *back);
// A wall part about to be drawn (HWWall::PutWall), its quad from (x1, y1) to (x2, y2) and from zbottom to ztop at each
// end, and a section's floor or ceiling plane over the section's bounds (HWFlat::ProcessSector): out of the frustum
// or wholly behind the depth buffer? A line is tested whole first, its quad reaching the highest plane of both
// sectors - a sky one without limit -, which kept the parts the view cannot see; a subsector's box from its lowest
// floor to its highest ceiling (or the sky) kept its flats (2026-12-18)
bool HW_WallPartHidden(const HWFrustum &frustum, float x1, float y1, float x2, float y2, const float ztop[2], const float zbottom[2]);
bool HW_PlaneHidden(const HWFrustum &frustum, const BoundingRect &bounds, const secplane_t &plane);
// a sprite's quad corners (x1, y1, z1) and (x2, y2, z2), turned about the thing's position (px, py, pz) and its
// centre, moved by its sprite offsets (offx, offy); plainQuad: drawn as those corners (HWSprite::CalculateVertices'
// plain Y billboard: no roll, offsets, XY or camera facing billboard, flat, wall or isometric sprite)
bool HW_SpriteVisible(const HWFrustum &frustum, float x1, float y1, float z1, float x2, float y2, float z2, float px, float py, float pz, float offx, float offy, bool plainQuad = false);

constexpr float HW_CULL_SPRITE_MARGIN = 64.f;	// how far a sprite may reach out of the sectors its radius touches
