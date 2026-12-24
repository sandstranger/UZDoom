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

	// The frames the GPU is done with, for everything a frame writes that earlier frames may still read: these pipeline
	// buffers, the light, bone and viewpoint buffers (HW_TakePipelineSlot) and the render state's stream regions.
	// Written for tile GPUs: nothing ends a render pass, flushes or waits.
	// - Presented(), right after the swap where no pass is open: the fence of the frame that was just shown (held by the
	//   pipeline buffer it wrote), then the next frame and its buffer.
	// - The fences are asked once a frame, at the first question of that frame (FrameDone), which is before its first
	//   pass: oldest first, with no timeout and no flush.
	// - What the GPU may still read is neither written nor waited for: it gets fresh storage (IBuffer::GPUOrphan) or
	//   the frame takes another path (the stream regions).
	int64_t mFrameSerial = 0;							// the frame being recorded, one a swap
	int64_t mDoneFrame = -1;							// the GPU is done with the frames up to this one
	int64_t mPolledFrame = -1;							// the frame that asked the fences last
	int64_t mFenceFrame[HW_MAX_PIPELINE_BUFFERS];		// the frame whose fence each pipeline buffer holds, -1: none
	int64_t mBufferFrame[HW_MAX_PIPELINE_BUFFERS];		// the frame that last wrote each pipeline buffer, -1: none
	// a pipeline buffer got fresh storage: what the level keeps about its contents (the plane heights) is void
	void (*mPipelineBufferReset)(int pipelinePos) = nullptr;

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

	void Map()
	{
		TakeBuffer();
		mMapStart = mCurIndex;
		mVertexBuffer->Map();
	}

	void Unmap()
	{
		// the written range first: a staged buffer copies it to the GPU when it is unmapped
		mVertexBuffer->Upload(mMapStart * sizeof(FFlatVertex), (mCurIndex - mMapStart) * sizeof(FFlatVertex));
		mVertexBuffer->Unmap();
	}

	int64_t FrameSerial() const
	{
		return mFrameSerial;
	}

	// Right after the swap, no render pass open: the frame that was shown gets its fence, the next one its buffer
	void Presented()
	{
		mVertexBuffer->GPUDropSync();
		mFenceFrame[mPipelinePos] = mFrameSerial;

		mFrameSerial++;
		mPipelinePos++;
		mPipelinePos %= mPipelineNbr;
		mVertexBuffer = mVertexBufferPipeline[mPipelinePos];
	}

	// The GPU is done with 'frame' and the frames before it. The fences are asked at the first call of a frame only:
	// each pending one once, oldest first up to the first the GPU has not passed, no timeout, no flush.
	bool FrameDone(int64_t frame)
	{
		if (mPolledFrame != mFrameSerial)
		{
			mPolledFrame = mFrameSerial;
			for (int i = 0; i < mPipelineNbr; i++)
			{
				const int n = (mPipelinePos + i) % mPipelineNbr;	// the buffer of the oldest frame first
				if (mFenceFrame[n] < 0) continue;
				if (!mVertexBufferPipeline[n]->GPUSyncDone()) break;
				if (mFenceFrame[n] > mDoneFrame) mDoneFrame = mFenceFrame[n];
				mFenceFrame[n] = -1;
			}
		}
		return frame <= mDoneFrame;
	}

	// Before the frame's first write into its pipeline buffer: the GPU still on the frame that wrote it last (it is
	// several frames behind) - no wait, the buffer gets fresh storage and the old one stays the GPU's.
	void TakeBuffer()
	{
		if (mBufferFrame[mPipelinePos] == mFrameSerial) return;
		if (mBufferFrame[mPipelinePos] >= 0 && !FrameDone(mBufferFrame[mPipelinePos])) OrphanBuffer(mPipelinePos);
		mBufferFrame[mPipelinePos] = mFrameSerial;
	}

	// Every pipeline buffer the GPU may still read gets fresh storage, this frame's own included once it was written:
	// before a write into all of them (a level's geometry, the resized quads) and before a second scene in a frame
	// (the save picture). The desktop's glFinish is for this; here nothing waits and nothing is flushed.
	void ReleaseBusyBuffers()
	{
		for (int n = 0; n < mPipelineNbr; n++)
		{
			if (mBufferFrame[n] >= 0 && !FrameDone(mBufferFrame[n])) OrphanBuffer(n);
		}
	}

private:
	void OrphanBuffer(int n)
	{
		// all the vertices so far are kept: the level's and what this frame has written
		mVertexBufferPipeline[n]->GPUOrphan(mCurIndex * sizeof(FFlatVertex));
		mBufferFrame[n] = -1;
		if (mPipelineBufferReset != nullptr) mPipelineBufferReset(n);
	}

public:
	int GetPipelinePos()
	{
		return mPipelinePos;
	}
};

// A light, bone or viewpoint buffer takes the slot whose frame is 'slotFrame' (the frame that last wrote it, -1 for
// none) for the frame in progress and marks it with that frame. True: the GPU may still read what the slot holds - an
// earlier frame it is not done with, or this frame's own draws when the slot comes round again within the frame
// ('turned': the buffer moved on to this slot; a save picture and the lightmap slices clear more than once a frame).
// The caller then gives the slot's buffer fresh storage (IBuffer::GPUOrphan), nothing waits for the GPU.
bool HW_TakePipelineSlot(int64_t &slotFrame, bool turned);

#endif
