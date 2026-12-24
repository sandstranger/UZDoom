/*
** gles_buffers.cpp
**
** Low level vertex buffer class
**
**---------------------------------------------------------------------------
**
** Copyright 2018-2020 Christoph Oelckers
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

#include <algorithm>
#include "gles_system.h"
#include "gles_buffers.h"
#include "gles_renderstate.h"
#include "v_video.h"
#include "flatvertices.h"
#include "hw_batching.h"

EXTERN_CVAR(Bool, gl_es_persistent_buffers)

namespace OpenGLESRenderer
{

//==========================================================================
//
// basic buffer implementation
//
//==========================================================================

static inline void InvalidateBufferState()
{
	gl_RenderState.ResetVertexBuffer();	// force rebinding of buffers on next Apply call.
}

GLBuffer::GLBuffer(int usetype)
	: mUseType(usetype)
{
	if ((usetype == GL_ARRAY_BUFFER) || (usetype == GL_ELEMENT_ARRAY_BUFFER))
	{
		glGenBuffers(1, &mBufferId);
		isData = false;
	}
	else
	{
		isData = true;
	}
}

GLBuffer::~GLBuffer()
{
	if (mGLSync != nullptr) glDeleteSync(mGLSync);
	if (mBufferId != 0)
	{
		if (mMapped)
		{
			glBindBuffer(mUseType, mBufferId);
			glUnmapBuffer(mUseType);
		}
		glBindBuffer(mUseType, 0);
		glDeleteBuffers(1, &mBufferId);
	}

	if (memory)
		delete[] memory;
}

void GLBuffer::Bind()
{
	if (!isData)
	{
		glBindBuffer(mUseType, mBufferId);
	}
}


//===========================================================================
//
// Staged vertex data: the CPU writes into a staging copy shared by the flat
// vertex data's pipeline buffers, Upload records the written ranges and Unmap
// copies them in (unsynchronized range mappings on GLES 3.0: the frames take
// turns over the pipeline's buffers and one the GPU still reads gets new
// storage, GPUOrphan; glBufferSubData on GLES 2.0). The GPU storage grows with what
// the frames use instead of being allocated at the full logical size, and
// there is no per-buffer CPU copy. The mappings do not depend on
// gles_use_mapped_buffer (whole-buffer mappings, off): a portal's view writes
// its vertices in the middle of the scene's render pass, and glBufferSubData
// into the buffer that pass reads is a GPU copy that ends it under ANGLE (the
// scene stored and loaded again, five times a frame with a mirror, a portal
// and a sky box in view).
//
//===========================================================================

static const size_t StagedMinCapacity = size_t(1) << 20;

bool GLBuffer::SetStaging(void *staging)
{
	if (staging == nullptr || isData || mUseType != GL_ARRAY_BUFFER) return false;
	mStaging = (char*)staging;
	return true;
}

// A staged buffer's storage on GL_EXT_buffer_storage (as the GL renderer's): a new buffer object each time, mapped for
// good, written ranges flushed explicitly; the pipeline's buffers take turns frame by frame as before
bool GLBuffer::AllocateStagedPersistent(size_t capacity)
{
	glBindBuffer(mUseType, 0);
	glDeleteBuffers(1, &mBufferId);
	glGenBuffers(1, &mBufferId);
	mStagedMap = nullptr;
	mStagedImmutable = false;
	Bind();
	while (glGetError() != GL_NO_ERROR) {}
	typedef void (APIENTRY *BUFFERSTORAGE)(GLenum, GLsizeiptr, const void *, GLbitfield);
	((BUFFERSTORAGE)gles.pBufferStorage)(mUseType, (GLsizeiptr)capacity, nullptr, GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT);
	if (glGetError() == GL_NO_ERROR)
		mStagedMap = (char *)glMapBufferRange(mUseType, 0, (GLsizeiptr)capacity, GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_FLUSH_EXPLICIT_BIT);
	if (mStagedMap == nullptr)
	{
		glBindBuffer(mUseType, 0);
		glDeleteBuffers(1, &mBufferId);
		glGenBuffers(1, &mBufferId);
		Bind();
		mStagedPersistentFailed = true;
		return false;
	}
	mStagedImmutable = true;
	return true;
}

void GLBuffer::FlushStaged()
{
	std::vector<std::pair<size_t, size_t>> dirty;
	{
		std::lock_guard<std::mutex> lock(mDirtyLock);
		dirty.swap(mDirty);
	}
	if (dirty.empty()) return;

	size_t end = 0;
	for (auto &range : dirty) end = std::max(end, range.first + range.second);
	end = std::min(end, buffersize);

	// GPUOrphan: the GPU keeps the storage it still reads, this upload and the kept data go into new storage
	const bool orphan = mStagedOrphan && mCapacity != 0;
	mStagedOrphan = false;
	if (orphan) end = std::max(end, std::min(mStagedKeep, buffersize));

	Bind();
	if (end > mCapacity || orphan)
	{
		size_t capacity = end > mCapacity ? std::max(std::max(end, mCapacity * 2), StagedMinCapacity) : mCapacity;
		capacity = std::min((capacity + 0xffff) & ~size_t(0xffff), buffersize);
		const bool persistent = gles.bufferStorage && gl_es_persistent_buffers && !mStagedPersistentFailed;
		if (!persistent || !AllocateStagedPersistent(capacity))
		{
			if (mStagedImmutable)
			{
				glBindBuffer(mUseType, 0);
				glDeleteBuffers(1, &mBufferId);
				glGenBuffers(1, &mBufferId);
				Bind();
				mStagedMap = nullptr;
				mStagedImmutable = false;
			}
			glBufferData(mUseType, capacity, nullptr, GL_DYNAMIC_DRAW);
		}
		mCapacity = capacity;
		// New storage holds nothing: all of it up to this upload goes in (the level geometry and
		// what the frame has written so far). Draws issued before keep the old storage.
		dirty.clear();
		dirty.push_back({ 0, end });
	}
	for (auto &range : dirty)
	{
		const size_t start = std::min(range.first, end);
		const size_t size = std::min(range.second, end - start);
		if (size == 0) continue;
		if (mStagedMap != nullptr)
		{
			memcpy(mStagedMap + start, mStaging + start, size);
			glFlushMappedBufferRange(mUseType, (GLintptr)start, (GLsizeiptr)size);
			continue;
		}
		void *p = gles.useMappedBuffers || gles.mapRanges ? glMapBufferRange(mUseType, start, size, GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT) : nullptr;
		if (p)
		{
			memcpy(p, mStaging + start, size);
			glUnmapBuffer(mUseType);
		}
		else
		{
			glBufferSubData(mUseType, start, size, mStaging + start);
		}
	}
	InvalidateBufferState();
}

void GLBuffer::SetData(size_t size, const void* data, BufferUsageType usage)
{
	if (mStaging)
	{
		// the logical size; GPU storage is allocated by the uploads (FlushStaged)
		map = mStaging;
		buffersize = size;
		{
			std::lock_guard<std::mutex> lock(mDirtyLock);
			mDirty.clear();
			if (data)
			{
				memcpy(mStaging, data, size);
				mDirty.push_back({ 0, size });
			}
		}
		FlushStaged();
		InvalidateBufferState();
		return;
	}
	bool staticdata = (usage == BufferUsageType::Static || usage == BufferUsageType::Mappable);
	if (isData || !gles.useMappedBuffers)
	{
		if (memory)
			delete[] memory;

		memory = (char*)(new uint64_t[size / 8 + 16]);

		if (data)
			memcpy(memory, data, size);
	}

	if (!isData)
	{
		Bind();
		glBufferData(mUseType, size, data, staticdata ? GL_STATIC_DRAW : GL_STREAM_DRAW);
	}

	if (!isData && gles.useMappedBuffers)
	{
		map = 0;
	}
	else
	{
		map = memory;
	}

	buffersize = size;
	InvalidateBufferState();
}

void GLBuffer::SetSubData(size_t offset, size_t size, const void *data)
{
	Bind();

	memcpy(memory + offset, data, size);

	if (!isData)
	{
		glBufferSubData(mUseType, offset, size, data);
	}
}

void GLBuffer::Upload(size_t start, size_t size)
{
	// Data buffers (lights, bones, viewpoints) are CPU memory here, read by the render state: the
	// written ranges they report are nothing to upload (and they have no GL buffer storage).
	if (isData) return;
	if (mStaging)
	{
		if (size == 0) return;
		std::lock_guard<std::mutex> lock(mDirtyLock);	// plane updates may come from other threads
		mDirty.push_back({ start, size });
		return;
	}
	if (!gles.useMappedBuffers)
	{
		Bind();

		if(size)
			glBufferSubData(mUseType, start, size, memory + start);
	}
}

void GLBuffer::Map()
{
	if (mStaging)
	{
		map = mStaging;
		return;
	}
	if (!isData && gles.useMappedBuffers)
	{
		Bind();
		map = (FFlatVertex*)glMapBufferRange(mUseType, 0, buffersize, GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
		mMapped = map != nullptr;
	}
	else
	{
		map = memory;
	}
	InvalidateBufferState();
}

void GLBuffer::Unmap()
{
	if (mStaging)
	{
		FlushStaged();
		return;
	}
	if (!isData && gles.useMappedBuffers && mMapped)
	{
		Bind();
		glUnmapBuffer(mUseType);
		mMapped = false;
		InvalidateBufferState();
	}
}

void *GLBuffer::Lock(unsigned int size)
{
	// This initializes this buffer as a static object with no data.
	SetData(size, nullptr, BufferUsageType::Mappable);
	if (!isData && gles.useMappedBuffers)
	{
		void *p = glMapBufferRange(mUseType, 0, size, GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
		mMapped = p != nullptr;
		return p;
	}
	else
	{
		return map;
	}
}

void GLBuffer::Unlock()
{
	if (!isData)
	{
		if (gles.useMappedBuffers)
		{
			Bind();
			if (mMapped) glUnmapBuffer(mUseType);
			mMapped = false;
			InvalidateBufferState();
		}
		else
		{
			Bind();
			glBufferData(mUseType, buffersize, map, GL_STATIC_DRAW);
			InvalidateBufferState();
		}
	}
}

void GLBuffer::Resize(size_t newsize)
{
	if (newsize > buffersize)
	{
		if (isData)
		{
			// Create new bigger memory
			char* memoryNew = (char*)(new uint64_t[newsize / 8 + 16]);

			// Copy old data
			memcpy(memoryNew, memory, buffersize);

			// Delete old memory
			delete[] memory;

			memory = memoryNew;

			buffersize = newsize;
		}
		else
		{
			// TODO
		}
	}
}

// The frame fences of the pipeline buffers (FFlatVertexBuffer), for tile GPUs: nothing here waits for the GPU, flushes
// the context or ends a render pass. The pipeline's buffers are the staged ones: their uploads are unsynchronized or
// persistent mappings whatever gles_use_mapped_buffer says, so the fences don't depend on it either.

// Right after the swap, where no render pass is open: the fence of the frame that was just shown. The next swap sends
// it to the GPU, nobody asks for it before.
void GLBuffer::GPUDropSync()
{
	if (gles.syncObjects && !isData)
	{
		if (mGLSync != NULL)
		{
			glDeleteSync(mGLSync);
		}

		mGLSync = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	}
}

// One question: no timeout, so the call returns at once, and no GL_SYNC_FLUSH_COMMANDS_BIT, so it sends nothing. A
// fence the GPU has not passed is asked again in the next frame.
bool GLBuffer::GPUSyncDone()
{
	if (mGLSync == NULL) return true;
	const GLenum status = glClientWaitSync(mGLSync, 0, 0);
	if (status != GL_ALREADY_SIGNALED && status != GL_CONDITION_SATISFIED) return false;
	glDeleteSync(mGLSync);
	mGLSync = NULL;
	return true;
}

// The GPU still reads this buffer and a frame is about to write it: no wait, the frame gets storage of its own and the
// old one lives on until the draws that read it are done.
void GLBuffer::GPUOrphan(size_t keepBytes)
{
	// Only the staged buffers hold a frame's data on the GPU here: the data buffers (lights, bones, viewpoints) are CPU
	// memory the render state reads.
	if (mStaging)
	{
		// the next upload makes the storage and fills it from the CPU copy (FlushStaged)
		mStagedOrphan = true;
		mStagedKeep = keepBytes;
	}
}


//===========================================================================
//
// Vertex buffer implementation
//
//===========================================================================

void GLVertexBuffer::SetFormat(int numBindingPoints, int numAttributes, size_t stride, const FVertexBufferAttribute *attrs)
{
	static int VFmtToGLFmt[] = { GL_FLOAT, GL_FLOAT, GL_FLOAT, GL_FLOAT, GL_UNSIGNED_BYTE, GL_INT_2_10_10_10_REV, GL_UNSIGNED_BYTE }; // TODO Fix last entry GL_INT_2_10_10_10_REV, normals for models will be broken
	static uint8_t VFmtToSize[] = {4, 3, 2, 1, 4, 4, 4};
	static bool VFmtToNormalize[] = { false, false, false, false, true, true, false };
	static bool VFmtToIntegerType[] = { false, false, false, false, false, false, true };

	mStride = stride;
	mNumBindingPoints = numBindingPoints;

	for(int i = 0; i < numAttributes; i++)
	{
		if (attrs[i].location >= 0 && attrs[i].location < VATTR_MAX)
		{
			auto & attrinf = mAttributeInfo[attrs[i].location];
			attrinf.format = VFmtToGLFmt[attrs[i].format];
			attrinf.size = VFmtToSize[attrs[i].format];
			attrinf.offset = attrs[i].offset;
			attrinf.bindingpoint = attrs[i].binding;
			attrinf.normalize = VFmtToNormalize[attrs[i].format];
			attrinf.integerType = VFmtToIntegerType[attrs[i].format];
		}
	}
}

GLVertexBuffer::GLVertexBufferAttribute GLVertexBuffer::sFormatted[VATTR_MAX];
bool GLVertexBuffer::sFormattedValid = false;
bool GLVertexBuffer::sColorTaken = false;
bool GLVertexBuffer::sInstanceFormatsSet = false;

void GLVertexBuffer::ResetBindingState()
{
	sFormattedValid = false;
	sColorTaken = false;
	sInstanceFormatsSet = false;
}

// One attribute's format and binding point (GLES 3.2 vertex attrib binding), or off: a disabled attribute reads
// the current value glVertexAttrib4f set
static void GLES32_SetVertexAttribute(int i, int size, int format, bool normalize, bool integerType, int offset, int bindingpoint)
{
	if (size == 0)
	{
		glDisableVertexAttribArray(i);
		return;
	}
	glEnableVertexAttribArray(i);
	if (!integerType)
		glVertexAttribFormat(i, size, format, normalize, offset);
	else
		glVertexAttribIFormat(i, size, format, offset);
	glVertexAttribBinding(i, bindingpoint);
}

void GLVertexBuffer::RestoreColorAttribute()
{
	if (!sColorTaken) return;
	const auto &color = sFormatted[VATTR_COLOR];
	GLES32_SetVertexAttribute(VATTR_COLOR, color.size, color.format, color.normalize, color.integerType, color.offset, color.bindingpoint);
	sColorTaken = false;
}

void GLVertexBuffer::InstanceStreamGone()
{
	if (sInstanceFormatsSet)
	{
		for (GLuint loc = VATTR_INSTANCE0; loc <= VATTR_INSTANCE_LAST; loc++) glDisableVertexAttribArray(loc);
		sInstanceFormatsSet = false;
	}
	RestoreColorAttribute();
}

void GLVertexBuffer::BindInstances(unsigned int buffer, size_t offset, size_t stride, size_t colorOffset)
{
	if (!sInstanceFormatsSet)
	{
		// FInstanceGPU: xform rows 9..12, lightAttr 13, dynLight 14 (vec4), the colours 15 (uvec4); kept enabled - the
		// shaders of the regular draws have no attributes at these locations
		for (GLuint loc = VATTR_INSTANCE0; loc <= VATTR_INSTANCE_LAST; loc++)
		{
			const GLuint field = (GLuint)(offsetof(FInstanceGPU, xform) + (loc - VATTR_INSTANCE0) * 4 * sizeof(float));
			if (loc == VATTR_INSTANCE_LIGHT)
				glVertexAttribFormat(loc, 4, GL_FLOAT, GL_FALSE, (GLuint)offsetof(FInstanceGPU, lightAttr));
			else if (loc == VATTR_INSTANCE_DYNLIGHT)
				glVertexAttribFormat(loc, 4, GL_FLOAT, GL_FALSE, (GLuint)offsetof(FInstanceGPU, dynLight));
			else if (loc == VATTR_INSTANCE_COLORS)
				glVertexAttribIFormat(loc, 4, GL_UNSIGNED_INT, (GLuint)offsetof(FInstanceGPU, objectColor));
			else
				glVertexAttribFormat(loc, 4, GL_FLOAT, GL_FALSE, field);
			glVertexAttribBinding(loc, GLES32_INSTANCE_BINDING);
			glEnableVertexAttribArray(loc);
		}
		glVertexBindingDivisor(GLES32_INSTANCE_BINDING, 1);
		sInstanceFormatsSet = true;
	}
	if (!sColorTaken)
	{
		glVertexAttribFormat(VATTR_COLOR, 4, GL_FLOAT, GL_FALSE, (GLuint)colorOffset);
		glVertexAttribBinding(VATTR_COLOR, GLES32_INSTANCE_BINDING);
		glEnableVertexAttribArray(VATTR_COLOR);
		sColorTaken = true;
	}
	glBindVertexBuffer(GLES32_INSTANCE_BINDING, buffer, (GLintptr)offset, (GLsizei)stride);
}

void GLVertexBuffer::Bind(int *offsets, bool forInstances)
{
	int i = 0;

	if (gles.attribBinding)
	{
		// GLES 3.2: the attributes' formats only when another layout is in place (vertex attrib binding), then a
		// glBindVertexBuffer for each binding point - a model frame's interpolation offsets change no format, where
		// every attribute was pointed again before
		if (!sFormattedValid || memcmp(sFormatted, mAttributeInfo, sizeof(mAttributeInfo)) != 0)
		{
			for (auto &attrinf : mAttributeInfo)
			{
				GLES32_SetVertexAttribute(i, attrinf.size, attrinf.format, attrinf.normalize, attrinf.integerType, attrinf.offset, attrinf.bindingpoint);
				i++;
			}
			memcpy(sFormatted, mAttributeInfo, sizeof(mAttributeInfo));
			sFormattedValid = true;
			sColorTaken = false;
		}
		else if (!forInstances)
		{
			RestoreColorAttribute();
		}
		for (int bp = 0; bp < mNumBindingPoints; bp++)
		{
			const size_t ofs = offsets == nullptr ? 0 : mStride * offsets[bp];
			glBindVertexBuffer(bp, mBufferId, (GLintptr)ofs, (GLsizei)mStride);
		}
		return;
	}

	// This is what gets called from RenderState.Apply. It shouldn't be called anywhere else if the render state is in use
	GLBuffer::Bind();
	for(auto &attrinf : mAttributeInfo)
	{
		if (attrinf.size == 0)
		{
			glDisableVertexAttribArray(i);
		}
		else
		{
			glEnableVertexAttribArray(i);
			size_t ofs = offsets == nullptr ? attrinf.offset : attrinf.offset + mStride * offsets[attrinf.bindingpoint];
			if (!attrinf.integerType)
				glVertexAttribPointer(i, attrinf.size, attrinf.format, attrinf.normalize, (GLsizei)mStride, (void*)(intptr_t)ofs);
			else
			{
				if (gles.integerAttribs)
					glVertexAttribIPointer(i, attrinf.size, attrinf.format, (GLsizei)mStride, (void*)(intptr_t)ofs);
			}
		}
		i++;
	}
}

void GLDataBuffer::BindRange(FRenderState *state, size_t start, size_t length)
{
	if (mBindingPoint == 3)// VIEWPOINT_BINDINGPOINT
	{
		static_cast<FGLRenderState*>(state)->ApplyViewport(memory + start);
	}
}

void GLDataBuffer::BindBase()
{

}


GLVertexBuffer::GLVertexBuffer() : GLBuffer(GL_ARRAY_BUFFER) {}
GLIndexBuffer::GLIndexBuffer() : GLBuffer(GL_ELEMENT_ARRAY_BUFFER) {}
GLDataBuffer::GLDataBuffer(int bindingpoint, bool is_ssbo) : GLBuffer(0), mBindingPoint(bindingpoint) {}

}
