/*
** gles_buffers.h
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

#pragma once

#include <mutex>
#include <vector>
#include "buffers.h"

#ifdef _MSC_VER
// silence bogus warning C4250: 'GLVertexBuffer': inherits 'GLBuffer::GLBuffer::SetData' via dominance
// According to internet infos, the warning is erroneously emitted in this case.
#pragma warning(disable:4250)
#endif

namespace OpenGLESRenderer
{

class GLBuffer : virtual public IBuffer
{
protected:
	const int mUseType;
	unsigned int mBufferId = 0;
	int mAllocationSize = 0;
	bool mPersistent = false;
	bool nomap = true;
	GLsync mGLSync = 0;

	bool isData = false;
	char *memory = nullptr;
	bool mMapped = false;	// glUnmapBuffer on a buffer that is not mapped is GL_INVALID_OPERATION

	// staged vertex data (IBuffer::SetStaging)
	char *mStaging = nullptr;
	size_t mCapacity = 0;	// GPU storage of a staged buffer
	// GL_EXT_buffer_storage: a staged buffer's storage mapped for good, its uploads a memcpy and an explicit flush
	// (FlushStaged); refused once, the upload per range as before
	char *mStagedMap = nullptr;
	bool mStagedImmutable = false;
	bool mStagedPersistentFailed = false;
	bool AllocateStagedPersistent(size_t capacity);
	// GPUOrphan: the next upload goes into new storage, with the first mStagedKeep bytes of the CPU copy
	bool mStagedOrphan = false;
	size_t mStagedKeep = 0;
	std::mutex mDirtyLock;
	std::vector<std::pair<size_t, size_t>> mDirty;	// written ranges not on the GPU yet
	void FlushStaged();

	GLBuffer(int usetype);
	~GLBuffer();
	bool SetStaging(void *staging) override;
	void SetData(size_t size, const void *data, BufferUsageType usage) override;
	void SetSubData(size_t offset, size_t size, const void *data) override;
	void Map() override;
	void Unmap() override;
	void Resize(size_t newsize) override;
	void *Lock(unsigned int size) override;
	void Unlock() override;

	void GPUDropSync() override;
	bool GPUSyncDone() override;
	void GPUOrphan(size_t keepBytes) override;
public:
	void Bind();
	void Upload(size_t start, size_t end) override;
};


class GLVertexBuffer : public IVertexBuffer, public GLBuffer
{
	// If this could use the modern (since GL 4.3) binding system, things would be simpler... :(
	struct GLVertexBufferAttribute
	{
		int bindingpoint;
		int format;
		bool normalize;
		bool integerType;
		int size;
		int offset;
	};

	int mNumBindingPoints;
	GLVertexBufferAttribute mAttributeInfo[VATTR_MAX] = {};	// Thanks to OpenGL's state system this needs to contain info about every attribute that may ever be in use throughout the entire renderer.
	size_t mStride = 0;

	// GLES 3.2 mode (gles.attribBinding): the layout whose attribute formats the vertex array object holds
	static GLVertexBufferAttribute sFormatted[VATTR_MAX];
	static bool sFormattedValid;
	static bool sColorTaken;
	static bool sInstanceFormatsSet;

public:
	GLVertexBuffer();
	void SetFormat(int numBindingPoints, int numAttributes, size_t stride, const FVertexBufferAttribute *attrs) override;
	// forInstances: an instanced draw follows, the colour attribute may keep reading the instances
	void Bind(int *offsets, bool forInstances = false);
	bool HasAttribute(int location) const { return location >= 0 && location < VATTR_MAX && mAttributeInfo[location].size != 0; }

	// GLES 3.2 mode: a new vertex array object holds no formats yet
	static void ResetBindingState();
	// GLES 3.2 mode: the instance attributes read binding point GLES32_INSTANCE_BINDING (divisor 1), their formats
	// set once; the colour attribute (per vertex otherwise) is switched to it for instanced draws
	static void BindInstances(unsigned int buffer, size_t offset, size_t stride, size_t colorOffset);
	static bool ColorAttributeTaken() { return sColorTaken; }
	static void RestoreColorAttribute();
	// the instance stream buffer is deleted: its attributes are switched off until the next BindInstances
	static void InstanceStreamGone();
};

// GLES 3.2 mode: the vertex buffer binding point of the instance stream (the vertex layouts use 0 and 1)
enum { GLES32_INSTANCE_BINDING = 8 };

class GLIndexBuffer : public IIndexBuffer, public GLBuffer
{
public:

	GLIndexBuffer();
};

class GLDataBuffer : public IDataBuffer, public GLBuffer
{
	int mBindingPoint;
public:
	GLDataBuffer(int bindingpoint, bool is_ssbo);
	void BindRange(FRenderState* state, size_t start, size_t length);
	void BindBase();
};

}
