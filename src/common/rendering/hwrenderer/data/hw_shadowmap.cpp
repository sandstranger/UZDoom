/*
** hw_shadowmap.cpp
**
** 1D dynamic shadow maps (API independent part)
**
**---------------------------------------------------------------------------
**
** Copyright 2017 Magnus Norddahl
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
*/

#include <algorithm>
#include <string.h>
#include <unordered_map>
#include "hw_shadowmap.h"
#include "hw_cvars.h"
#include "hw_dynlightdata.h"
#include "buffers.h"
#include "shaderuniforms.h"
#include "hwrenderer/postprocessing/hw_postprocess.h"

/*
	The 1D shadow maps are stored in a 1024x1024 texture as float depth values (R32F).

	Each line in the texture is assigned to a single light. For example, to grab depth values for light 20
	the fragment shader (main.fp) needs to sample from row 20. That is, the V texture coordinate needs
	to be 20.5/1024.

	The texel row for each light is split into four parts. One for each direction, like a cube texture,
	but then only in 2D where this reduces itself to a square. When main.fp samples from the shadow map
	it first decides in which direction the fragment is (relative to the light), like cubemap sampling does
	for 3D, but once again just for the 2D case.

	Texels 0-255 is Y positive, 256-511 is X positive, 512-767 is Y negative and 768-1023 is X negative.

	Generating the shadow map itself is done by FShadowMap::Update(). The shadow map texture's FBO is
	bound and then a screen quad is drawn to make a fragment shader cover all texels. For each fragment
	it shoots a ray and collects the distance to what it hit.

	The shadowmap.fp shader knows which light and texel it is processing by mapping gl_FragCoord.y back
	to the light index, and it knows which direction to ray trace by looking at gl_FragCoord.x. For
	example, if gl_FragCoord.y is 20.5, then it knows its processing light 20, and if gl_FragCoord.x is
	127.5, then it knows we are shooting straight ahead for the Y positive direction.

	Ray testing is done by uploading two GPU storage buffers - one holding AABB tree nodes, and one with
	the line segments at the leaf nodes of the tree. The fragment shader then performs a test same way
	as on the CPU, except everything uses indexes as pointers are not allowed in GLSL.
*/

cycle_t IShadowMap::UpdateCycles;
int IShadowMap::LightsProcessed;
int IShadowMap::LightsShadowmapped;
int IShadowMap::LightsCulled;
int IShadowMap::RowsTraced;
int IShadowMap::Draws;

CVAR(Bool, gl_light_shadowmap, false, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
// the texture path (GLES 3.2, the GLES renderer) traces its dirty rows in one instanced draw, not one draw per run of rows
CVAR(Bool, gl_shadowmap_instancing, true, CVAR_GLOBALCONFIG)
// only the lights that reach a sector the main view sees get a row (and a trace), not every light in its frustum
CVAR(Bool, gl_shadowmap_cull, true, CVAR_GLOBALCONFIG)

ADD_STAT(shadowmap)
{
	FString out;
	out.Format("upload=%04.2f ms  lights=%d  shadowmapped=%d  culled=%d  traced=%d  draws=%d", IShadowMap::UpdateCycles.TimeMS(), IShadowMap::LightsProcessed,
		IShadowMap::LightsShadowmapped, IShadowMap::LightsCulled, IShadowMap::RowsTraced, IShadowMap::Draws);
	return out;
}

CUSTOM_CVAR(Int, gl_shadowmap_quality, 256, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
{
	switch (self)
	{
	case 2<<6: // 128
	case 2<<7: // 256
	case 2<<8: // 512
	case 2<<9: // 1024
	case 2<<10: // 2048
	case 2<<11: // 4096
	case 2<<12: // 8192
		break;
	default:
		self = 128;
		break;
	}
}

bool IShadowMap::ShadowTest(const DVector3 &lpos, const DVector3 &pos)
{
	if (mAABBTree && gl_light_shadowmap)
		return mAABBTree->RayTest(lpos, pos) >= 1.0f;
	else
		return true;
}

bool IShadowMap::PerformUpdate()
{
	UpdateCycles.Reset();

	LightsProcessed = 0;
	LightsShadowmapped = 0;
	LightsCulled = 0;
	RowsTraced = 0;
	Draws = 0;

	// CollectLights will be null if the calling code decides that shadowmaps are not needed.
	if (CollectLights != nullptr)
	{
		UpdateCycles.Clock();
		UploadAABBTree();
		UploadLights();
		return true;
	}
	return false;
}

void IShadowMap::UploadLights()
{
	mLights.Resize(mRows * 4);
	CollectLights();

	if (!mStorageBuffers) return;	// the backend uploads the dirty rows itself

	if (mLightList == nullptr)
		mLightList = screen->CreateDataBuffer(LIGHTLIST_BINDINGPOINT, true, false);

	mLightList->SetData(sizeof(float) * mLights.Size(), &mLights[0], BufferUsageType::Stream);
}


void IShadowMap::UploadAABBTree()
{
	mTreeChanged = false;
	if (mNewTree)
	{
		mNewTree = false;
		mTreeChanged = true;
		if (!mStorageBuffers) return;

		if (!mNodesBuffer)
			mNodesBuffer = screen->CreateDataBuffer(LIGHTNODES_BINDINGPOINT, true, false);
		mNodesBuffer->SetData(mAABBTree->NodesSize(), mAABBTree->Nodes(), BufferUsageType::Static);

		if (!mLinesBuffer)
			mLinesBuffer = screen->CreateDataBuffer(LIGHTLINES_BINDINGPOINT, true, false);
		mLinesBuffer->SetData(mAABBTree->LinesSize(), mAABBTree->Lines(), BufferUsageType::Static);
	}
	else if (mAABBTree->Update())
	{
		// polyobject lines moved
		mTreeChanged = true;
		if (!mStorageBuffers) return;
		mNodesBuffer->SetSubData(mAABBTree->DynamicNodesOffset(), mAABBTree->DynamicNodesSize(), mAABBTree->DynamicNodes());
		mLinesBuffer->SetSubData(mAABBTree->DynamicLinesOffset(), mAABBTree->DynamicLinesSize(), mAABBTree->DynamicLines());
	}
}

void IShadowMap::BeginLights()
{
	mCandidates.Clear();
}

int IShadowMap::AddLightCandidate(const void *key, float x, float y, float z, float radius, float priority)
{
	mCandidates.Push({ key, x, y, z, radius, priority, -1 });
	return mCandidates.Size() - 1;
}

void IShadowMap::EndLights()
{
	if (mRowState.Size() != (unsigned)mRows)
	{
		mRowState.Clear();
		mRowState.Resize(mRows);
	}
	mLights.Resize(mRows * 4);
	mDirtyRows.Clear();

	// the nearest lights get the rows
	mOrder.Resize(mCandidates.Size());
	for (unsigned i = 0; i < mCandidates.Size(); i++) mOrder[i] = i;
	if (mCandidates.Size() > (unsigned)mRows)
	{
		std::nth_element(mOrder.Data(), mOrder.Data() + mRows, mOrder.Data() + mOrder.Size(),
			[&](int a, int b) { return mCandidates[a].priority < mCandidates[b].priority; });
		mOrder.Resize(mRows);
	}

	// those already in a row keep it, the others take the rows left free
	std::unordered_map<const void *, int> rowOf;
	rowOf.reserve(mRows * 2);
	for (int r = 0; r < mRows; r++) if (mRowState[r].key) rowOf[mRowState[r].key] = r;
	TArray<uint8_t> used(mRows, true);
	memset(used.Data(), 0, mRows);
	for (int i : mOrder)
	{
		auto it = rowOf.find(mCandidates[i].key);
		if (it != rowOf.end())
		{
			mCandidates[i].row = it->second;
			used[it->second] = 1;
		}
	}
	int freeRow = 0;
	for (int i : mOrder)
	{
		if (mCandidates[i].row >= 0) continue;
		while (used[freeRow]) freeRow++;
		mCandidates[i].row = freeRow;
		used[freeRow] = 1;
		mRowState[freeRow].key = nullptr;	// a new light for this row
	}

	for (int r = 0; r < mRows; r++)
	{
		if (!used[r])
		{
			mRowState[r] = {};
			SetLight(r, 0, 0, 0, 0);
		}
	}
	for (int i : mOrder)
	{
		const auto &c = mCandidates[i];
		auto &row = mRowState[c.row];
		bool dirty = mTreeChanged || row.key != c.key || row.x != c.x || row.y != c.y || c.radius > row.tracedRadius;
		if (dirty)
		{
			// a moved light is traced with its own radius again, an unmoved one keeps the larger one
			float radius = (row.key == c.key && row.x == c.x && row.y == c.y) ? std::max(c.radius, row.tracedRadius) : c.radius;
			row.key = c.key;
			row.x = c.x;
			row.y = c.y;
			row.tracedRadius = radius;
			mDirtyRows.Push(c.row);
		}
		SetLight(c.row, c.x, c.y, c.z, row.tracedRadius);
	}
	LightsShadowmapped = mOrder.Size();
	RowsTraced = mDirtyRows.Size();
}

void IShadowMap::Reset()
{
	delete mLightList; mLightList = nullptr;
	delete mNodesBuffer; mNodesBuffer = nullptr;
	delete mLinesBuffer; mLinesBuffer = nullptr;
}

IShadowMap::~IShadowMap()
{
	Reset();
}
