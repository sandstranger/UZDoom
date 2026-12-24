/*
** gl_buffers.cpp
**
** Low level vertex buffer class
**
**---------------------------------------------------------------------------
**
** Copyright 2018-2020 Christoph Oelckers
** Copyright 2018-2025 GZDoom Maintainers and Contributors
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
#include "gl_load.h"
#include "gl_buffers.h"
#include "gl_renderstate.h"
#include "v_video.h"
#include "flatvertices.h"
#include "gl_interface.h"
#include "c_cvars.h"
#include "hw_batching.h"

// OpenGL ES: map the dynamic buffers (lights, bones, viewpoints) once with GL_EXT_buffer_storage
// when the driver has it. Takes effect when the renderer starts.
CVAR(Bool, gl_es_persistent_buffers, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)

namespace OpenGLRenderer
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

size_t GLBuffer::sLiveBuffers = 0;
size_t GLBuffer::sBufferBytes = 0;

GLBuffer::GLBuffer(int usetype)
	: mUseType(usetype)
{
	glGenBuffers(1, &mBufferId);
	sLiveBuffers++;
}

GLBuffer::~GLBuffer()
{
	sLiveBuffers--;
	TrackStorage(0);
	if (mGLSync != nullptr) glDeleteSync(mGLSync);
	if (mBufferId != 0)
	{
		// glUnmapBuffer on a buffer that is not mapped is GL_INVALID_OPERATION (the 2D drawer's
		// temporary buffers raised it every frame): only a mapped one is released first. A staged
		// buffer's 'map' is its CPU copy, its GL buffer is not mapped.
		SetPersistentRegistered(false);
		if (mPersistentMap != nullptr || (map != nullptr && !mStaging))
		{
			glBindBuffer(mUseType, mBufferId);
			glUnmapBuffer(mUseType);
			glBindBuffer(mUseType, 0);
		}
		glDeleteBuffers(1, &mBufferId);
	}
}

void GLBuffer::Bind()
{
	glBindBuffer(mUseType, mBufferId);
}


//===========================================================================
//
// Staged vertex data (OpenGL ES, no persistent mapping): the CPU writes into a
// staging copy shared by the flat vertex data's pipeline buffers, Upload
// records the written ranges and Unmap copies them in - through unsynchronized
// range mappings, like the full-buffer mapping this replaces (the pipeline
// frames take turns over them, and one the GPU still reads gets new storage:
// GPUOrphan). The GPU storage grows with what the frames use instead of being
// allocated at the full logical size.
//
//===========================================================================

static const size_t StagedMinCapacity = size_t(1) << 20;

bool GLBuffer::SetStaging(void *staging)
{
	if (staging == nullptr || mUseType != GL_ARRAY_BUFFER || screen->BuffersArePersistent()) return false;
	mStaging = (char*)staging;
	return true;
}

void GLBuffer::Upload(size_t start, size_t size)
{
	if (!mStaging && !mExplicitFlush) return;
	std::lock_guard<std::mutex> lock(mDirtyLock);	// plane updates may come from other threads
	if (mExplicitFlush) mRangesReported = true;	// even if empty: nothing to flush then
	if (size == 0) return;
	mDirty.push_back({ start, size });
	if (mPersistentMap != nullptr) sWritesPending.store(true, std::memory_order_release);
}

//===========================================================================
//
// Persistently mapped buffers that may have reported writes not flushed yet
// (all created and destroyed on the render thread).
//
//===========================================================================

std::atomic<bool> GLBuffer::sWritesPending(false);
static std::vector<GLBuffer *> PersistentBuffers;

void GLBuffer::SetPersistentRegistered(bool on)
{
	auto it = std::find(PersistentBuffers.begin(), PersistentBuffers.end(), this);
	if (on && it == PersistentBuffers.end()) PersistentBuffers.push_back(this);
	else if (!on && it != PersistentBuffers.end()) PersistentBuffers.erase(it);
}

void GLBuffer::FlushPendingWritesSlow()
{
	if (!sWritesPending.exchange(false, std::memory_order_acq_rel)) return;
	for (GLBuffer *buffer : PersistentBuffers)
	{
		if (buffer->mPersistentMap != nullptr) buffer->FlushWritten(false);
	}
}

//===========================================================================
//
// Explicitly flushed mappings (OpenGL ES): makes the written ranges visible
// to the GPU. Must be called while the buffer is mapped. Without coherent
// mappings this is what publishes the CPU writes - drivers with non-coherent
// CPU caches (Mali) need the flush, a coherent mapping does not get it right
// there. Users that do not report what they wrote get all of the buffer
// flushed (the cost the plain glUnmapBuffer of a whole-buffer mapping had).
//
//===========================================================================

void GLBuffer::FlushWritten(bool atUnmap)
{
	std::vector<std::pair<size_t, size_t>> ranges;
	bool reported;
	{
		std::lock_guard<std::mutex> lock(mDirtyLock);
		if (mDirty.empty() && !atUnmap) return;
		ranges.swap(mDirty);
		reported = mRangesReported;
		if (atUnmap) mRangesReported = false;
	}
	if (atUnmap && !reported)
	{
		ranges.clear();
		ranges.push_back({ 0, buffersize });
	}
	if (ranges.empty()) return;

	// in order and merged: one flush per contiguous range
	std::sort(ranges.begin(), ranges.end());
	Bind();
	size_t curStart = 0, curEnd = 0;
	bool open = false;
	auto flush = [&]()
	{
		if (open && curEnd > curStart) glFlushMappedBufferRange(mUseType, (GLintptr)curStart, (GLsizeiptr)(curEnd - curStart));
	};
	for (auto &range : ranges)
	{
		const size_t start = std::min(range.first, buffersize);
		const size_t end = std::min(range.first + range.second, buffersize);
		if (end <= start) continue;
		if (open && start <= curEnd)
		{
			curEnd = std::max(curEnd, end);
		}
		else
		{
			flush();
			curStart = start;
			curEnd = end;
			open = true;
		}
	}
	flush();
	// Only a vertex buffer binding is tracked by the render state; rebinding the uniform/storage
	// buffer target does not disturb a draw that is being set up.
	if (mUseType == GL_ARRAY_BUFFER) InvalidateBufferState();
}

void GLBuffer::ReleaseImmutableStorage()
{
	// Storage made by glBufferStorage cannot be respecified: the buffer object is replaced.
	if (!mImmutable) return;
	Bind();
	if (mPersistentMap != nullptr) glUnmapBuffer(mUseType);
	mPersistentMap = nullptr;
	SetPersistentRegistered(false);
	glBindBuffer(mUseType, 0);
	glDeleteBuffers(1, &mBufferId);
	glGenBuffers(1, &mBufferId);
	mImmutable = false;
	map = nullptr;
	std::lock_guard<std::mutex> lock(mDirtyLock);
	mDirty.clear();
	mRangesReported = false;
}

// A staged buffer's storage on GL_EXT_buffer_storage: a new buffer object each time (immutable storage cannot grow; the
// draws issued before keep the old one), mapped for good, written ranges flushed explicitly. The pipeline's buffers
// take turns frame by frame as before, so a write lands where no queued draw reads, as the unsynchronized maps did.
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
	((BUFFERSTORAGE)gl.pBufferStorage)(mUseType, (GLsizeiptr)capacity, nullptr, GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT);
	if (glGetError() == GL_NO_ERROR)
		mStagedMap = (char *)glMapBufferRange(mUseType, 0, (GLsizeiptr)capacity, GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_FLUSH_EXPLICIT_BIT);
	if (mStagedMap == nullptr)
	{
		// refused: a plain buffer object, mapped per upload from now on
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
		const bool persistent = gl.esversion > 0 && gl.bufferstorage && gl_es_persistent_buffers && !mStagedPersistentFailed;
		if (!persistent || !AllocateStagedPersistent(capacity))
		{
			if (mStagedImmutable)
			{
				// (from immutable storage back to a plain one: a new buffer object)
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
		TrackStorage(capacity);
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
		void *p = glMapBufferRange(mUseType, start, size, GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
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

void GLBuffer::SetData(size_t size, const void *data, BufferUsageType usage)
{
	if (mStaging)
	{
		// the logical size; GPU storage is allocated by the uploads (FlushStaged)
		mPersistent = false;
		nomap = false;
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
	ReleaseImmutableStorage();
	mExplicitFlush = false;
	Bind();
	if (usage == BufferUsageType::Static)
	{
		glBufferData(mUseType, size, data, GL_STATIC_DRAW);
	}
	else if (usage == BufferUsageType::Stream)
	{
		glBufferData(mUseType, size, data, GL_STREAM_DRAW);
	}
	else if (usage == BufferUsageType::Persistent)
	{
		mPersistent = screen->BuffersArePersistent();
		if (mPersistent)
		{
			glBufferStorage(mUseType, size, nullptr, GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT);
			map = glMapBufferRange(mUseType, 0, size, GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT);
		}
		else if (gl.esversion > 0)
		{
			// OpenGL ES: written between Map and Unmap, flushed explicitly at Unmap (FlushWritten).
			// With GL_EXT_buffer_storage: one persistent, non-coherent mapping for the buffer's lifetime
			// (no glMapBufferRange/glUnmapBuffer per use); otherwise a mapping per use.
			mExplicitFlush = true;
			map = nullptr;
			if (gl.bufferstorage && gl_es_persistent_buffers)
			{
				typedef void (APIENTRY *BUFFERSTORAGE)(GLenum, GLsizeiptr, const void *, GLbitfield);
				((BUFFERSTORAGE)gl.pBufferStorage)(mUseType, (GLsizeiptr)size, nullptr, GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT);
				mImmutable = true;
				mPersistentMap = glMapBufferRange(mUseType, 0, size, GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_FLUSH_EXPLICIT_BIT);
				if (mPersistentMap != nullptr)
				{
					SetPersistentRegistered(true);
				}
				else
				{
					// the storage could not be mapped (address space...): a plain buffer, mapped per use
					ReleaseImmutableStorage();
					Bind();
					glBufferData(mUseType, size, nullptr, GL_STREAM_DRAW);
				}
			}
			else
			{
				glBufferData(mUseType, size, nullptr, GL_STREAM_DRAW);
			}
		}
		else
		{
			glBufferData(mUseType, size, nullptr, GL_STREAM_DRAW);
			map = nullptr;
		}
		nomap = false;
	}
	else if (usage == BufferUsageType::Mappable)
	{
		glBufferData(mUseType, size, nullptr, GL_STREAM_DRAW);
		map = nullptr;
	}
	buffersize = size;
	TrackStorage(size);
	InvalidateBufferState();
}

void GLBuffer::SetSubData(size_t offset, size_t size, const void *data)
{
	Bind();
	glBufferSubData(mUseType, offset, size, data);
}

void GLBuffer::Map()
{
	if (mStaging)
	{
		map = mStaging;
		return;
	}
	assert(nomap == false);	// do not allow mapping of static buffers. Vulkan cannot do that so it should be blocked in OpenGL, too.
	if (mPersistentMap != nullptr)
	{
		// mapped for good; 'map' is only handed out between Map and Unmap, like a mapping per use,
		// so that nothing is written where it would not be flushed
		map = mPersistentMap;
		return;
	}
	if (!mPersistent && !nomap)
	{
		Bind();
		GLbitfield access = GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT;
		if (mExplicitFlush) access |= GL_MAP_FLUSH_EXPLICIT_BIT;
		map = (FFlatVertex*)glMapBufferRange(mUseType, 0, buffersize, access);
		InvalidateBufferState();
	}
}

void GLBuffer::Unmap()
{
	if (mStaging)
	{
		FlushStaged();
		return;
	}
	assert(nomap == false);
	if (mPersistentMap != nullptr)
	{
		if (map != nullptr) FlushWritten(true);
		map = nullptr;
		return;
	}
	if (!mPersistent && map != nullptr)
	{
		Bind();
		if (mExplicitFlush) FlushWritten(true);
		glUnmapBuffer(mUseType);
		InvalidateBufferState();
		map = nullptr;
	}
}

void *GLBuffer::Lock(unsigned int size)
{
	// This initializes this buffer as a static object with no data.
	SetData(size, nullptr, BufferUsageType::Mappable);
	map = glMapBufferRange(mUseType, 0, size, GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
	return map;
}

void GLBuffer::Unlock()
{
	Bind();
	glUnmapBuffer(mUseType);
	map = nullptr;
	InvalidateBufferState();
}

void GLBuffer::Resize(size_t newsize)
{
	assert(!nomap);	// only mappable buffers can be resized.
	if (newsize > buffersize && !nomap)
	{
		// reallocate the buffer with twice the size
		unsigned int oldbuffer = mBufferId;
		size_t oldsize = buffersize;

		// first unmap the old buffer (if it is mapped at all: non-persistent buffers mostly aren't)
		Bind();
		if (mPersistentMap != nullptr) glUnmapBuffer(mUseType);
		else if (map != nullptr) glUnmapBuffer(mUseType);
		mPersistentMap = nullptr;
		SetPersistentRegistered(false);
		mImmutable = false;	// the old buffer object is deleted below, the new one has no storage yet
		map = nullptr;
		{
			std::lock_guard<std::mutex> lock(mDirtyLock);
			mDirty.clear();
			mRangesReported = false;
		}

		glGenBuffers(1, &mBufferId);
		SetData(newsize, nullptr, BufferUsageType::Persistent);
		glBindBuffer(GL_COPY_READ_BUFFER, oldbuffer);

		// copy contents and delete the old buffer.
		// SetData already changed buffersize to the new size, which is more than the old buffer holds.
		glCopyBufferSubData(GL_COPY_READ_BUFFER, mUseType, 0, 0, oldsize);
		glBindBuffer(GL_COPY_READ_BUFFER, 0);
		glDeleteBuffers(1, &oldbuffer);
		buffersize = newsize;
		InvalidateBufferState();
	}
}

// The frame fences of the pipeline buffers (FFlatVertexBuffer), for tile GPUs: nothing here waits for the GPU, flushes
// the context or ends a render pass.

// Right after the swap, where no render pass is open: the fence of the frame that was just shown. The next swap sends
// it to the GPU, nobody asks for it before.
void GLBuffer::GPUDropSync()
{
	if (mGLSync != nullptr)
	{
		glDeleteSync(mGLSync);
	}

	mGLSync = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
}

// One question: no timeout, so the call returns at once, and no GL_SYNC_FLUSH_COMMANDS_BIT, so it sends nothing. A
// fence the GPU has not passed is asked again in the next frame.
bool GLBuffer::GPUSyncDone()
{
	if (mGLSync == nullptr) return true;
	const GLenum status = glClientWaitSync(mGLSync, 0, 0);
	if (status != GL_ALREADY_SIGNALED && status != GL_CONDITION_SATISFIED) return false;
	glDeleteSync(mGLSync);
	mGLSync = nullptr;
	return true;
}

// The GPU still reads this buffer and a frame is about to write it: no wait, the frame gets storage of its own and the
// old one lives on until the draws that read it are done (the GL keeps a deleted or respecified buffer's storage for
// them).
void GLBuffer::GPUOrphan(size_t keepBytes)
{
	if (mStaging)
	{
		// the next upload makes the storage and fills it from the CPU copy (FlushStaged)
		mStagedOrphan = true;
		mStagedKeep = keepBytes;
		return;
	}
	if (mBufferId == 0 || buffersize == 0 || nomap) return;
	if (mPersistent)
	{
#ifndef __ANDROID__
		// Desktop OpenGL only (GL_ARB_buffer_storage, no such buffer on OpenGL ES): coherent storage that holds the
		// level's geometry and that its users keep pointers into, it can't be replaced here. The GPU gets 50 ms.
		if (mGLSync != nullptr) glClientWaitSync(mGLSync, 0, 50 * 1000 * 1000);
#endif
		return;
	}
	if (mImmutable)
	{
		// glBufferStorage storage can't be respecified: a new buffer object, mapped for good like the old one
		SetData(buffersize, nullptr, BufferUsageType::Persistent);
	}
	else if (map == nullptr)
	{
		Bind();
		glBufferData(mUseType, buffersize, nullptr, GL_STREAM_DRAW);
		InvalidateBufferState();
	}
}

//===========================================================================
//
// Vertex buffer implementation
//
//===========================================================================

void GLVertexBuffer::SetFormat(int numBindingPoints, int numAttributes, size_t stride, const FVertexBufferAttribute *attrs)
{
	static int VFmtToGLFmt[] = { GL_FLOAT, GL_FLOAT, GL_FLOAT, GL_FLOAT, GL_UNSIGNED_BYTE, GL_INT_2_10_10_10_REV, GL_UNSIGNED_BYTE };
	static uint8_t VFmtToSize[] = { 4, 3, 2, 1, 4, 4, 4 };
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

// One attribute's format and binding point (OpenGL ES 3.2 vertex attrib binding), or off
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

	if (gl.esversion > 0)
	{
		// OpenGL ES 3.2: the attributes' formats only when another layout is in place (vertex attrib binding), then a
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
				glVertexAttribIPointer(i, attrinf.size, attrinf.format, (GLsizei)mStride, (void*)(intptr_t)ofs);
		}
		i++;
	}
}

void GLDataBuffer::BindRange(FRenderState *state, size_t start, size_t length)
{
	glBindBufferRange(mUseType, mBindingPoint, mBufferId, start, length);
}

void GLDataBuffer::BindBase()
{
	glBindBufferBase(mUseType, mBindingPoint, mBufferId);
}


GLVertexBuffer::GLVertexBuffer() : GLBuffer(GL_ARRAY_BUFFER) {}
GLIndexBuffer::GLIndexBuffer() : GLBuffer(GL_ELEMENT_ARRAY_BUFFER) {}
GLDataBuffer::GLDataBuffer(int bindingpoint, bool is_ssbo) : GLBuffer(is_ssbo ? GL_SHADER_STORAGE_BUFFER : GL_UNIFORM_BUFFER), mBindingPoint(bindingpoint) {}

}
