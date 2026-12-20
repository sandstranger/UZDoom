/*
** flatvertices.h
**
** Creates flat vertex data for hardware rendering.
**
**---------------------------------------------------------------------------
**
** Copyright 2010-2020 Christoph Oelckers
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
** Code written prior to 2026 is also licensed under:
**
** SPDX-License-Identifier: BSD-3-Clause
**
**---------------------------------------------------------------------------
**
*/

#ifndef _HW__VERTEXBUFFER_H
#define _HW__VERTEXBUFFER_H

#include "tarray.h"
#include "hwrenderer/data/buffers.h"
#include <atomic>
#include <mutex>

class FRenderState;
struct secplane_t;

struct FFlatVertex
{
	float x, z, y;	// world position
	float u, v;		// texture coordinates
	float lu, lv;	// lightmap texture coordinates
	float lindex;	// lightmap texture index

	void Set(float xx, float zz, float yy, float uu, float vv)
	{
		x = xx;
		z = zz;
		y = yy;
		u = uu;
		v = vv;
		lindex = -1.0f;
	}

	void Set(float xx, float zz, float yy, float uu, float vv, float llu, float llv, float llindex)
	{
		x = xx;
		z = zz;
		y = yy;
		u = uu;
		v = vv;
		lu = llu;
		lv = llv;
		lindex = llindex;
	}

	void SetVertex(float _x, float _y, float _z = 0)
	{
		x = _x;
		z = _y;
		y = _z;
	}

	void SetTexCoord(float _u = 0, float _v = 0)
	{
		u = _u;
		v = _v;
	}

};

class FFlatVertexBuffer
{
public:
	TArray<FFlatVertex> vbo_shadowdata;
	TArray<uint32_t> ibo_data;

	int mPipelineNbr;
	int mPipelinePos = 0;

	// The frames as the pipeline counts them (one a swap: NextPipelineBuffer) and the frame whose fence each pipeline
	// buffer holds (GPUDropSync before its swap; -1 once waited for). The light, bone and viewpoint buffers turn slots
	// of their own and wait here for the frame that last wrote the slot they take (WaitForFrame, HW_TakePipelineSlot).
	int64_t mFrameSerial = 0;
	int64_t mFenceFrame[HW_MAX_PIPELINE_BUFFERS];

	IVertexBuffer* mVertexBuffer;
	IVertexBuffer *mVertexBufferPipeline[HW_MAX_PIPELINE_BUFFERS];
	IIndexBuffer *mIndexBuffer;



	unsigned int mIndex;
	std::atomic<unsigned int> mCurIndex;
	unsigned int mNumReserved;

	unsigned int mMapStart;

	// CPU copy of the vertex data shared by all pipeline buffers on backends that stage their
	// uploads (IBuffer::SetStaging); only the pages that are written get committed.
	void *mStaging = nullptr;

	static const unsigned int BUFFER_SIZE = 2000000;
	static const unsigned int BUFFER_SIZE_TO_USE = BUFFER_SIZE-500;

public:
	enum
	{
		QUAD_INDEX = 0,
		FULLSCREEN_INDEX = 4,
		PRESENT_INDEX = 8,
		STENCILTOP_INDEX = 12,
		STENCILBOTTOM_INDEX = 16,

		NUM_RESERVED = 20
	};

	FFlatVertexBuffer(int width, int height, int pipelineNbr = 1);
	~FFlatVertexBuffer();

	void OutputResized(int width, int height);
	std::pair<IVertexBuffer *, IIndexBuffer *> GetBufferObjects() const
	{
		return std::make_pair(mVertexBuffer, mIndexBuffer);
	}

	void Copy(int start, int count);

	FFlatVertex *GetBuffer(int index) const
	{
		FFlatVertex *ff = (FFlatVertex*)mVertexBuffer->Memory();
		return &ff[index];
	}

	FFlatVertex *GetBuffer() const
	{
		return GetBuffer(mCurIndex);
	}

	std::pair<FFlatVertex *, unsigned int> AllocVertices(unsigned int count);

	void Reset()
	{
		mCurIndex = mIndex;
	}

	void NextPipelineBuffer()
	{
		mFrameSerial++;
		mPipelinePos++;
		mPipelinePos %= mPipelineNbr;

		mVertexBuffer = mVertexBufferPipeline[mPipelinePos];
	}

	void Map()
	{
		mMapStart = mCurIndex;
		mVertexBuffer->Map();
	}

	void Unmap()
	{
		// the written range first: a staged buffer copies it to the GPU when it is unmapped
		mVertexBuffer->Upload(mMapStart * sizeof(FFlatVertex), (mCurIndex - mMapStart) * sizeof(FFlatVertex));
		mVertexBuffer->Unmap();
	}

	void DropSync()
	{
		mVertexBuffer->GPUDropSync();
		mFenceFrame[mPipelinePos] = mFrameSerial;
	}

	void WaitSync()
	{
		mVertexBuffer->GPUWaitSync();
		mFenceFrame[mPipelinePos] = -1;
	}

	int64_t FrameSerial() const
	{
		return mFrameSerial;
	}

	// Until the GPU is done with 'frame' (and the frames before it): the fences of the pipeline buffers of those frames
	// still pending. Their swaps sent them, the wait flushes nothing. The frame in progress has no fence yet.
	void WaitForFrame(int64_t frame)
	{
		for (int n = 0; n < mPipelineNbr; n++)
		{
			if (mFenceFrame[n] >= 0 && mFenceFrame[n] <= frame)
			{
				mVertexBufferPipeline[n]->GPUWaitSync();
				mFenceFrame[n] = -1;
			}
		}
	}

	// every pipeline buffer's last frame done on the GPU: their fences went out with those frames' swaps, waiting on
	// them flushes nothing (WaitForCommands on Android, in place of a glFinish)
	void WaitAllSyncs()
	{
		for (int n = 0; n < mPipelineNbr; n++)
		{
			mVertexBufferPipeline[n]->GPUWaitSync();
			mFenceFrame[n] = -1;
		}
	}

	int GetPipelinePos()
	{
		return mPipelinePos;
	}
};

// A light, bone or viewpoint buffer takes the slot whose frame is 'slotFrame' (the frame that last wrote it, -1 for
// none) for the frame in progress: waits for that frame when the GPU may still read it, then marks the slot with the
// frame in progress. They turn a slot each Clear: once a frame the slot's frame is done (the swap waited for it), a
// second Clear in a frame (a save picture, the lightmap slices) would otherwise take a slot a frame still in flight reads.
void HW_TakePipelineSlot(int64_t &slotFrame);

#endif
