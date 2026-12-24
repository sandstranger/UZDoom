/*
** gl_renderstate.h
**
**
**
**---------------------------------------------------------------------------
**
** Copyright 2009-2016 Christoph Oelckers
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
*/

#ifndef __GL_RENDERSTATE_H
#define __GL_RENDERSTATE_H

#include <algorithm>
#include <string.h>
#include "gl_interface.h"
#include "matrix.h"
#include "hw_renderstate.h"
#include "hw_material.h"
#include "c_cvars.h"

namespace OpenGLRenderer
{

class FShader;
struct HWSectorPlane;

class FGLRenderState final : public FRenderState
{
	uint8_t mLastDepthClamp : 1;

	float mGlossiness, mSpecularLevel;
	float mShaderTimer;

	int mEffectState;
	int mTempTM = TM_NORMAL;

	FRenderStyle stRenderStyle;
	int stSrcBlend, stDstBlend;
	bool stAlphaTest;
	bool stSplitEnabled;
	int stBlendEquation;

	FShader *activeShader;

	int mNumDrawBuffers = 1;

	bool ApplyShader();
	void ApplyState();

	// Texture binding state
	FMaterial *lastMaterial = nullptr;
	int lastClamp = 0;
	int lastTranslation = 0;
	int maxBoundMaterial = -1;
	size_t mLastMappedLightIndex = SIZE_MAX;
	size_t mLastMappedBoneIndexBase = SIZE_MAX;

	IVertexBuffer *mCurrentVertexBuffer;
	int mCurrentVertexOffsets[2];	// one per binding point
	IIndexBuffer *mCurrentIndexBuffer;

	// Depth function and culling are applied with the next draw, so that the models of a
	// batch (BeginDrawModel/EndDrawModel toggle them per actor) don't end the batch.
	int mDepthFunc = DF_Less;
	int mCullMode = Cull_None;
	bool mDepthFuncDirty = true;
	bool mCullDirty = true;
	void ApplyDepthAndCulling();

	// Draw batching / instancing (hw_batching.cpp)
	struct StreamBuffer
	{
		unsigned int id = 0;
		size_t capacity = 0;
		size_t pos = 0;
		// GL_EXT_buffer_storage (OpenGL ES): one persistent, non-coherent mapping split into
		// STREAM_FRAMES regions, one per frame in flight (see StreamRegionFree)
		unsigned int persistentId = 0;
		char *persistentMap = nullptr;
		size_t regionSize = 0;
		size_t regionPos = 0;
		bool persistentFailed = false;
	};
	// four regions, as the pipeline buffers (HW_MAX_PIPELINE_BUFFERS): with a triple buffered swap chain the GPU can
	// still read a frame three frames back, a third region's fence not signalled yet sent the frame's streams
	// through the orphaned buffers
	static constexpr int STREAM_FRAMES = 4;
	int64_t mStreamRegionFrame[STREAM_FRAMES] = { -1, -1, -1, -1 };	// the frame that last wrote each region, -1: none
	int mStreamFrame = 0;
	bool mStreamFrameWritten = false;
	bool mStreamFrameAsked = false;			// this frame's region was asked for
	bool mStreamFrameUsable = true;			// and is free: the GPU is done with the frame that wrote it last
	bool StreamRegionFree();
	bool PersistentStreamsAvailable();
	size_t UploadPersistentStream(StreamBuffer &buf, unsigned int target, size_t regionSize, const void *data, size_t bytes);
	StreamBuffer mInstanceStream, mIndexStream, mIndirectStream;
	TArray<uint8_t> mCommandBytes;		// a multi draw's indirect commands (DrawMultiCommands)
	// the batch's items as glMultiDraw*IndirectEXT commands (instanced: each its own base instance), in their order
	bool DrawMultiCommands(FDrawBatch &batch, bool instanced);
	int mBatchCaps = -1;				// bit 0: merged draws, bit 1: instancing; -1 = not probed yet
	FShader *mInstancedShader = nullptr;	// overrides the shader selection in ApplyShader
	bool mClipPlane0 = false;			// the viewpoint has a portal/mirror clip plane (EnableClipDistance(0))
	// OpenGL ES without EXT_clip_cull_distance: whether the shaders must emulate a clip plane (see FShader::GetClipVariant)
	bool ClipEmulationActive() const;
	TArray<uint32_t> mMergedIndices;
	size_t UploadStream(StreamBuffer &buf, unsigned int target, size_t maxCapacity, size_t regionSize, const void *data, size_t bytes, unsigned int &bufferId);
	void FlushForImmediate()
	{
		if (mPendingBatches && !mFlushingBatch) FlushBatches(BB_Immediate);
	}

protected:
	bool BatchingSupported(EBatchKind kind) override;
	bool DrawInstancedBatch(FDrawBatch &batch) override;
	bool DrawMergedBatch(FDrawBatch &batch) override;
	bool InstanceLightIndexSupported() override;
	uint32_t GetBackendState() const override { return uint32_t(mDepthFunc) | (uint32_t(mCullMode) << 4); }
	void SetBackendState(uint32_t state) override
	{
		mDepthFunc = state & 15;
		mCullMode = (state >> 4) & 15;
		mDepthFuncDirty = mCullDirty = true;
	}

public:
	// GL objects of the batching code; called while the context is still alive.
	void ReleaseBatchResources();
	// Frame boundaries for the instance/index stream regions: around the buffer swap.
	void BeginStreamFrame();


	FGLRenderState()
	{
		Reset();
	}

	void Reset();

	void ClearLastMaterial()
	{
		lastMaterial = nullptr;
	}

	void ApplyMaterial();

	void Apply();
	void ApplyBuffers();
	void ApplyBlendMode();

	void ResetVertexBuffer()
	{
		// forces rebinding with the next 'apply' call.
		mCurrentVertexBuffer = nullptr;
		mCurrentIndexBuffer = nullptr;
	}

	void SetSpecular(float glossiness, float specularLevel)
	{
		mGlossiness = glossiness;
		mSpecularLevel = specularLevel;
	}

	void EnableDrawBuffers(int count, bool apply = false) override
	{
		FlushForImmediate();
		count = min(count, 3);
		if (mNumDrawBuffers != count)
		{
			static GLenum buffers[] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2 };
			glDrawBuffers(count, buffers);
			mNumDrawBuffers = count;
		}
		if (apply) Apply();
	}

	void ToggleState(int state, bool on);

	void ClearScreen() override;
	void Draw(int dt, int index, int count, bool apply = true) override;
	void DrawIndexed(int dt, int index, int count, bool apply = true) override;

	bool SetDepthClamp(bool on) override;
	void SetDepthMask(bool on) override;
	void SetDepthFunc(int func) override;
	void SetDepthRange(float min, float max) override;
	void SetColorMask(bool r, bool g, bool b, bool a) override;
	void SetStencil(int offs, int op, int flags) override;
	void SetCulling(int mode) override;
	void EnableClipDistance(int num, bool state) override;
	void Clear(int targets) override;
	void EnableStencil(bool on) override;
	void SetScissor(int x, int y, int w, int h) override;
	void SetViewport(int x, int y, int w, int h) override;
	void EnableDepthTest(bool on) override;
	void EnableMultisampling(bool on) override;
	void EnableLineSmooth(bool on) override;


};

extern FGLRenderState gl_RenderState;

}

#endif
