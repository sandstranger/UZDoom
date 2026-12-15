/*
** hw_shadowmap.h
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

#pragma once

#include "hw_aabbtree.h"
#include "stats.h"
#include <memory>
#include <functional>

class IDataBuffer;

class IShadowMap
{
public:
	IShadowMap() { }
	virtual ~IShadowMap();

	void Reset();

	// Test if a world position is in shadow relative to the specified light and returns false if it is
	bool ShadowTest(const DVector3 &lpos, const DVector3 &pos);

	static cycle_t UpdateCycles;
	static int LightsProcessed;
	static int LightsShadowmapped;
	static int LightsCulled;	// in the frustum, but reaching no sector the main view sees (gl_shadowmap_cull)
	static int RowsTraced;		// the dirty rows of the update
	static int Draws;			// the draws that traced them (the texture path)

	bool PerformUpdate();
	void FinishUpdate()
	{
		UpdateCycles.Unclock();
	}

	unsigned int NodesCount() const
	{
		assert(mAABBTree);
		return mAABBTree->NodesCount();
	}

	void SetAABBTree(hwrenderer::LevelAABBTree* tree)
	{
		if (mAABBTree != tree)
		{
			mAABBTree = tree;
			mNewTree = true;
		}
	}

	void SetCollectLights(std::function<void()> func)
	{
		CollectLights = std::move(func);
	}

	void SetLight(int index, float x, float y, float z, float r)
	{
		index *= 4;
		mLights[index] = x;
		mLights[index + 1] = y;
		mLights[index + 2] = z;
		mLights[index + 3] = r;
	}

	bool Enabled() const
	{
		return mAABBTree != nullptr;
	}

	// The rows (lights) of the shadow map. CollectLights offers the lights in view with BeginLights, AddLightCandidate
	// (priority: lower first, the distance to the viewer) and EndLights: the first Rows() of them get a row and keep it
	// while they stay in view. A row is traced again only when its light is new, moved, or got a larger radius than
	// the row was traced with (a hit distance holds for any smaller radius), or the level's lines changed: DirtyRows().
	// The storage buffer path (desktop GL 4.3+, Vulkan) uploads every row and traces them all, as before; the texture
	// path (GLES 3.2 and the GLES renderer: no storage buffers, made for tilers) uploads the tree as textures when it
	// changes and draws only the dirty rows.
	void SetRows(int rows) { if (rows != mRows) { mRows = rows; mRowState.Clear(); } }
	void InvalidateRows() { mRowState.Clear(); }	// the backend's shadow map is new: trace every row again
	void InvalidateTree() { mNewTree = true; }		// upload the tree again (the backend switched between its paths)
	int Rows() const { return mRows; }
	void SetStorageBuffers(bool on) { mStorageBuffers = on; }
	void BeginLights();
	int AddLightCandidate(const void *key, float x, float y, float z, float radius, float priority);
	void EndLights();
	int CandidateRow(int index) const { return mCandidates[index].row; }	// after EndLights: the row or -1
	const TArray<int> &DirtyRows() const { return mDirtyRows; }
	bool TreeChanged() const { return mTreeChanged; }
	const float *LightData() const { return mLights.Data(); }	// Rows() x (x, y, z, traced radius); radius 0: empty
	const hwrenderer::LevelAABBTree *Tree() const { return mAABBTree; }

protected:
	// Upload the AABB-tree to the GPU
	void UploadAABBTree();
	void UploadLights();

	struct Candidate { const void *key; float x, y, z, radius, priority; int row; };
	struct RowState { const void *key = nullptr; float x = 0, y = 0, tracedRadius = 0; };
	TArray<Candidate> mCandidates;
	TArray<int> mOrder;
	TArray<RowState> mRowState;
	TArray<int> mDirtyRows;
	int mRows = 1024;
	bool mStorageBuffers = true;
	bool mTreeChanged = false;

	// Working buffer for creating the list of lights. Stored here to avoid allocating memory each frame
	TArray<float> mLights;

	// AABB-tree of the level, used for ray tests, owned by the playsim, not the renderer.
	hwrenderer::LevelAABBTree* mAABBTree = nullptr;
	bool mNewTree = false;

	IShadowMap(const IShadowMap &) = delete;
	IShadowMap &operator=(IShadowMap &) = delete;

	// OpenGL storage buffer with the list of lights in the shadow map texture
	// These buffers need to be accessed by the OpenGL backend directly so that they can be bound.
public:
	IDataBuffer *mLightList = nullptr;

	// OpenGL storage buffers for the AABB tree
	IDataBuffer *mNodesBuffer = nullptr;
	IDataBuffer *mLinesBuffer = nullptr;

	std::function<void()> CollectLights = nullptr;

};
