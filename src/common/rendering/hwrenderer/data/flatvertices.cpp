/*
** flatvertices.cpp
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

#include "c_cvars.h"
#include "flatvertices.h"
#include "v_video.h"
#include "cmdlib.h"
#include "printf.h"
#include "hwrenderer/data/buffers.h"

//==========================================================================
//
//
//
//==========================================================================

FFlatVertexBuffer::FFlatVertexBuffer(int width, int height, int pipelineNbr):
	mPipelineNbr(pipelineNbr)
{
	for (int n = 0; n < HW_MAX_PIPELINE_BUFFERS; n++) mFenceFrame[n] = mBufferFrame[n] = -1;
	vbo_shadowdata.Resize(NUM_RESERVED);

	// the first quad is reserved for handling coordinates through uniforms.
	vbo_shadowdata[0].Set(0, 0, 0, 0, 0);
	vbo_shadowdata[1].Set(1, 0, 0, 0, 0);
	vbo_shadowdata[2].Set(2, 0, 0, 0, 0);
	vbo_shadowdata[3].Set(3, 0, 0, 0, 0);

	// and the second one for the fullscreen quad used for blend overlays.
	vbo_shadowdata[4].Set(0, 0, 0, 0, 0);
	vbo_shadowdata[5].Set(0, (float)height, 0, 0, 1);
	vbo_shadowdata[6].Set((float)width, 0, 0, 1, 0);
	vbo_shadowdata[7].Set((float)width, (float)height, 0, 1, 1);

	// and this is for the postprocessing copy operation
	vbo_shadowdata[8].Set(-1.0f, -1.0f, 0, 0.0f, 0.0f);
	vbo_shadowdata[9].Set(3.0f, -1.0f, 0, 2.f, 0.0f);
	vbo_shadowdata[10].Set(-1.0f, 3.0f, 0, 0.0f, 2.f);
	vbo_shadowdata[11].Set(3.0f, 3.0f, 0, 2.f, 2.f); // Note: not used anymore

	// The next two are the stencil caps.
	vbo_shadowdata[12].Set(-32767.0f, 32767.0f, -32767.0f, 0, 0);
	vbo_shadowdata[13].Set(-32767.0f, 32767.0f, 32767.0f, 0, 0);
	vbo_shadowdata[14].Set(32767.0f, 32767.0f, 32767.0f, 0, 0);
	vbo_shadowdata[15].Set(32767.0f, 32767.0f, -32767.0f, 0, 0);

	vbo_shadowdata[16].Set(-32767.0f, -32767.0f, -32767.0f, 0, 0);
	vbo_shadowdata[17].Set(-32767.0f, -32767.0f, 32767.0f, 0, 0);
	vbo_shadowdata[18].Set(32767.0f, -32767.0f, 32767.0f, 0, 0);
	vbo_shadowdata[19].Set(32767.0f, -32767.0f, -32767.0f, 0, 0);

	mIndexBuffer = screen->CreateIndexBuffer();
	int data[4] = {};
	mIndexBuffer->SetData(4, data, BufferUsageType::Static); // On Vulkan this may not be empty, so set some dummy defaults to avoid crashes.


	const unsigned int bytesize = BUFFER_SIZE * sizeof(FFlatVertex);

	// Backends without persistent mapping (OpenGL ES) stage the vertex data in one CPU copy for
	// all pipeline buffers and give each GPU buffer only what the frames use. Otherwise every
	// pipeline buffer is BUFFER_SIZE vertices of GPU memory: 64 MB each, 256 MB with 4 of them.
	mStaging = malloc(bytesize);	// a large allocation: pages are committed when written

	for (int n = 0; n < mPipelineNbr; n++)
	{
		mVertexBufferPipeline[n] = screen->CreateVertexBuffer();

		if (mStaging && !mVertexBufferPipeline[n]->SetStaging(mStaging))
		{
			free(mStaging);	// the backend keeps its own scheme (persistent mapping)
			mStaging = nullptr;
		}
		mVertexBufferPipeline[n]->SetData(bytesize, nullptr, BufferUsageType::Persistent);

		static const FVertexBufferAttribute format[] = {
			{ 0, VATTR_VERTEX, VFmt_Float3, (int)myoffsetof(FFlatVertex, x) },
			{ 0, VATTR_TEXCOORD, VFmt_Float2, (int)myoffsetof(FFlatVertex, u) },
			{ 0, VATTR_LIGHTMAP, VFmt_Float3, (int)myoffsetof(FFlatVertex, lu) },
		};

		mVertexBufferPipeline[n]->SetFormat(1, 3, sizeof(FFlatVertex), format);
	}

	mVertexBuffer = mVertexBufferPipeline[mPipelinePos];

	mIndex = mCurIndex = NUM_RESERVED;
	mNumReserved = NUM_RESERVED;
	Copy(0, NUM_RESERVED);
}

//==========================================================================
//
//
//
//==========================================================================

bool HW_TakePipelineSlot(int64_t &slotFrame, bool turned)
{
	FFlatVertexBuffer *vertexData = screen != nullptr ? screen->mVertexData : nullptr;
	if (vertexData == nullptr)
	{
		slotFrame = -1;
		return false;
	}
	const int64_t frame = vertexData->FrameSerial();
	const bool busy = slotFrame >= 0 && (slotFrame == frame ? turned : !vertexData->FrameDone(slotFrame));
	slotFrame = frame;
	return busy;
}

FFlatVertexBuffer::~FFlatVertexBuffer()
{
	for (int n = 0; n < mPipelineNbr; n++)
	{
		delete mVertexBufferPipeline[n];
	}

	delete mIndexBuffer;
	mIndexBuffer = nullptr;
	mVertexBuffer = nullptr;
	free(mStaging);
	mStaging = nullptr;
}

//==========================================================================
//
//
//
//==========================================================================

void FFlatVertexBuffer::OutputResized(int width, int height)
{
	vbo_shadowdata[4].Set(0, 0, 0, 0, 0);
	vbo_shadowdata[5].Set(0, (float)height, 0, 0, 1);
	vbo_shadowdata[6].Set((float)width, 0, 0, 1, 0);
	vbo_shadowdata[7].Set((float)width, (float)height, 0, 1, 1);
	Copy(4, 4);
}

//==========================================================================
//
//
//
//==========================================================================

std::pair<FFlatVertex *, unsigned int> FFlatVertexBuffer::AllocVertices(unsigned int count)
{
	// Reserve first, then address the reserved range: reading mCurIndex separately would hand
	// two threads allocating at the same time the same memory.
	auto index = mCurIndex.fetch_add(count);
	FFlatVertex *p = GetBuffer(index);
	if (index + count >= BUFFER_SIZE_TO_USE)
	{
		// If a single scene needs 2'000'000 vertices there must be something very wrong.
		I_FatalError("Out of vertex memory. Tried to allocate more than %u vertices for a single frame", index + count);
	}
	return std::make_pair(p, index);
}

//==========================================================================
//
//
//
//==========================================================================

void FFlatVertexBuffer::Copy(int start, int count)
{
	// This writes into every pipeline buffer, including those of frames the GPU may still be drawing
	// (level load, output resize), and their mappings aren't synchronized: the desktop finishes the GPU's
	// work first, a tile GPU is not waited for - the buffers it still reads get fresh storage
	// (WaitForCommands there is ReleaseBusyBuffers).
	if (mPipelineNbr > 1) screen->WaitForCommands(false);

	for (int n = 0; n < mPipelineNbr; n++)
	{
		// the buffer itself, not Map()/Unmap(): those are the frame's writes into its own buffer
		IVertexBuffer *buffer = mVertexBufferPipeline[n];
		buffer->Map();
		// [start], not [0]: OutputResized (Copy(4, 4)) wrote the uniform quad over the fullscreen
		// quad, which left ClearScreen drawing nothing after the first resize
		memcpy((FFlatVertex*)buffer->Memory() + start, &vbo_shadowdata[start], count * sizeof(FFlatVertex));
		buffer->Upload(start * sizeof(FFlatVertex), count * sizeof(FFlatVertex));
		buffer->Unmap();
	}
}
