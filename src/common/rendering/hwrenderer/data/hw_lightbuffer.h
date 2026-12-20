/*
** hw_lightbuffer.h
**
** Buffer data maintenance for dynamic lights
**
**---------------------------------------------------------------------------
**
** Copyright 2014-2016 Christoph Oelckers
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
*/

#ifndef __GL_LIGHTBUFFER_H
#define __GL_LIGHTBUFFER_H

#include "tarray.h"
#include "hw_dynlightdata.h"
#include "hwrenderer/data/buffers.h"
#include <atomic>
#include <mutex>

class FRenderState;

class FLightBuffer
{
	IDataBuffer *mBuffer;
	IDataBuffer* mBufferPipeline[HW_MAX_PIPELINE_BUFFERS];
	int mPipelineNbr;
	int mPipelinePos = 0;
	int64_t mSlotFrame[HW_MAX_PIPELINE_BUFFERS] = {};	// the frame that last wrote each slot (HW_TakePipelineSlot)

	bool mBufferType;
	std::atomic<unsigned int> mIndex;
	std::atomic<unsigned int> mGeneration{ 0 };	// Clear: the lists of the frame before are gone (UploadLights' reuse)
	unsigned int mMapStart = 0;	// mIndex at Map: what is written up to Unmap is reported to the backend
	unsigned int mBlockAlign;
	unsigned int mBlockSize;
	unsigned int mBufferSize;
	unsigned int mByteSize;
	unsigned int mMaxUploadSize;
	uint16_t *mUploadSizes = nullptr;	// the size (vec4s) of the upload that starts at each index, for this frame's
										// instanced draws (FRenderState: their light block window); CPU side, never read back from GPU memory

	void CheckSize();

public:

	FLightBuffer(int pipelineNbr = 1);
	~FLightBuffer();
	void Clear();
	int UploadLights(FDynLightData &data);
	void Map();
	void Unmap();
	unsigned int GetBlockSize() const { return mBlockSize; }
	unsigned int GetBlockAlign() const { return mBlockAlign; }
	unsigned int GetBufferElements() const { return mBufferSize; }
	// the vec4s of the light list UploadLights returned the index of (this frame)
	int GetUploadSize(int index) const { return (mUploadSizes && index >= 0 && unsigned(index) < mBufferSize) ? mUploadSizes[index] : 0; }
	bool GetBufferType() const { return mBufferType; }
	int GetBinding(unsigned int index, size_t* pOffset, size_t* pSize);

	// OpenGL needs the buffer to mess around with the binding.
	IDataBuffer* GetBuffer() const
	{
		return mBuffer;
	}

};


#endif
