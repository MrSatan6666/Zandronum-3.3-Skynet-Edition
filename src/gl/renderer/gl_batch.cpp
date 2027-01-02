/*
** gl_batch.cpp
** Combines primitives with the same render state into a single draw call
**
**---------------------------------------------------------------------------
** Redistribution and use in source and binary forms, with or without
** modification, are permitted provided that the following conditions
** are met:
**
** 1. Redistributions of source code must retain the above copyright
**    notice, this list of conditions and the following disclaimer.
** 2. Redistributions in binary form must reproduce the above copyright
**    notice, this list of conditions and the following disclaimer in the
**    documentation and/or other materials provided with the distribution.
** 3. The name of the author may not be used to endorse or promote products
**    derived from this software without specific prior written permission.
** 4. When not used as part of GZDoom or a GZDoom derivative, this code will be
**    covered by the terms of the GNU Lesser General Public License as published
**    by the Free Software Foundation; either version 2.1 of the License, or (at
**    your option) any later version.
** 5. Full disclosure of the entire project's source code, except for third
**    party libraries is mandatory. (NOTE: This clause is non-negotiable!)
**
** THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
** IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
** OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
** IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
** INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
** NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
** DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
** THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
** (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
** THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
**---------------------------------------------------------------------------
**
*/

#include "gl/system/gl_system.h"
#include "prefetch.h"
#include "gl/system/gl_interface.h"
#include "gl/data/gl_vertexbuffer.h"
#include "gl/renderer/gl_batch.h"
#include "gl/renderer/gl_renderer.h"
#include "gl/renderer/gl_renderstate.h"
#include "gl/shaders/gl_shader.h"
#include "gl/dynlights/gl_lightbuffer.h"
#include "gl/vulkan/vk_renderer.h"
#include "gl/scene/gl_drawinfo.h"
#include "gl/utility/gl_clock.h"

// This can be turned off in case there are problems with a driver.
CVAR(Bool, gl_batching, true, CVAR_ARCHIVE|CVAR_GLOBALCONFIG)

FRenderBatch gl_Batch;

// Statistics
int batch_drawcalls, batch_primitives, batch_cached;

#define BVO ((FBatchVertex*)NULL)

//==========================================================================
//
//
//
//==========================================================================

FRenderBatch::FRenderBatch()
{
	mActive = mArraysBound = false;
	mVertexBuffer = mIndexBuffer = mQuadIndexBuffer = 0;
	mVertexPos = mIndexPos = 0;
	mVertexCount = mIndexCount = 0;
	mPrimType = 0;
	mPrimStart = 0;
	mBatchBase = 0;
	mGeneration = 1;
	mCacheSlot = NULL;
	mAttrKeyValid = false;
	mLastKeyValid = false;
	mLastType = 0;
	mGroupSlot = NULL;
	mGroupStartIndex = mGroupGeneration = mGroupFlushCount = mFlushCount = 0;
	mStaticVertexBuffer = mStaticIndexBuffer = 0;
	mStaticVertexCapacity = mStaticIndexCapacity = mStaticVertexUsed = mStaticIndexUsed = 0;
	mStaticWanted = 0;
	mStaticGeneration = 1;
	mStaticResetPending = false;
	mStaticCapture = NULL;
	mStaticStartVertex = mStaticStartIndex = mStaticFlushCount = mStaticCacheGeneration = 0;
	mWallSlotsUsed = mWallSlotsWanted = 0;
	mStaticMarked = false;
	mLastWallSlot = NULL;
	mMarkVertex = mMarkIndex = mMarkFlushCount = mMarkGeneration = 0;

	memset(mMappedVertices, 0, sizeof(mMappedVertices));
	memset(mMappedIndices, 0, sizeof(mMappedIndices));

	memset(&mCurrent, 0, sizeof(mCurrent));
	mCurrent.color[0] = mCurrent.color[1] = mCurrent.color[2] = mCurrent.color[3] = 1.f;
	mCurrent.lightindex = -1.f;

	// These are the same values as in OpenGLFrameBuffer::InitializeState.
	mBlend.SrcBlend = GL_SRC_ALPHA;
	mBlend.DstBlend = GL_ONE_MINUS_SRC_ALPHA;
	mBlend.BlendEquation = GL_FUNC_ADD;
	mBlend.AlphaFunc = GL_GEQUAL;
	mBlend.AlphaThreshold = 0.5f;
	mBlend.AlphaTest = true;
	mAppliedBlend = mBlend;
}

//==========================================================================
//
// Both buffers are written to from start to end. Once the end is reached
// they get replaced by new ones so that it's never necessary to wait until
// the driver is done with the old contents.
//
//==========================================================================

void FRenderBatch::CreateBuffers()
{
	mActive = mArraysBound = false;
	mVertexCount = mIndexCount = 0;
	mVertexBuffer = mIndexBuffer = mQuadIndexBuffer = 0;
	mCacheSlot = NULL;
	InvalidateCache();

	if (gl.vulkan)
	{
		mMappedVertices[0].buffer = mVertexBuffer = vk->NewStreamBuffer(FVulkanRenderer::BUF_VERTEX, VERTEX_BUFFER_SIZE, 0, mMappedVertices[0].map);
		mMappedIndices[0].buffer = mIndexBuffer = vk->NewStreamBuffer(FVulkanRenderer::BUF_INDEX, INDEX_BUFFER_SIZE, 0, mMappedIndices[0].map);
		mVertexPos = mIndexPos = 0;
		mAppliedBlend.SrcBlend = -1;
		return;
	}

	// The attributes for fog and light only exist in the shaders for shader model 4.
	if (gl.shadermodel == 4 && (gl.flags & RFL_VBO))
	{
		if ((gl.flags & RFL_BUFFER_STORAGE) && CreateMappedBuffers(GL_ARRAY_BUFFER, VERTEX_BUFFER_SIZE, mMappedVertices))
		{
			if (CreateMappedBuffers(GL_ELEMENT_ARRAY_BUFFER, INDEX_BUFFER_SIZE, mMappedIndices))
			{
				mVertexBuffer = mMappedVertices[0].buffer;
				mIndexBuffer = mMappedIndices[0].buffer;
				mVertexPos = mIndexPos = 0;
				return;
			}
			DeleteMappedBuffers(mMappedVertices);
		}
		glGenBuffers(1, &mVertexBuffer);
		glGenBuffers(1, &mIndexBuffer);
		// Allocate the buffers before they are used for the first time.
		mVertexPos = VERTEX_BUFFER_SIZE;
		mIndexPos = INDEX_BUFFER_SIZE;
	}
}

bool FRenderBatch::CreateMappedBuffers(unsigned int target, unsigned int size, FMappedBuffer *buffers)
{
	const GLbitfield flags = GL_MAP_WRITE_BIT|GL_MAP_PERSISTENT_BIT|GL_MAP_COHERENT_BIT;
	for (int i = 0; i < 2; i++)
	{
		glGenBuffers(1, &buffers[i].buffer);
		glBindBuffer(target, buffers[i].buffer);
		glBufferStorage(target, size, NULL, flags);
		buffers[i].map = (char *)glMapBufferRange(target, 0, size, flags);
		buffers[i].fence = NULL;
	}
	glBindBuffer(target, 0);
	if (buffers[0].map != NULL && buffers[1].map != NULL) return true;
	DeleteMappedBuffers(buffers);
	return false;
}

void FRenderBatch::DeleteMappedBuffers(FMappedBuffer *buffers)
{
	for (int i = 0; i < 2; i++)
	{
		if (buffers[i].fence != NULL) glDeleteSync(buffers[i].fence);
		if (buffers[i].buffer != 0) glDeleteBuffers(1, &buffers[i].buffer);
		buffers[i].buffer = 0;
		buffers[i].map = NULL;
		buffers[i].fence = NULL;
	}
}

// The bound buffer is full, so continue at the start of one that isn't used by any draw call that isn't done yet.
void FRenderBatch::RestartBuffer(unsigned int target)
{
	const bool vertices = target == GL_ARRAY_BUFFER;
	FMappedBuffer *buffers = vertices ? mMappedVertices : mMappedIndices;
	if (vertices) mVertexPos = 0;
	else mIndexPos = 0;

	if (gl.vulkan)
	{
		const FVulkanRenderer::EBufferKind kind = vertices ? FVulkanRenderer::BUF_VERTEX : FVulkanRenderer::BUF_INDEX;
		buffers[0].buffer = vk->NewStreamBuffer(kind, vertices ? VERTEX_BUFFER_SIZE : INDEX_BUFFER_SIZE, buffers[0].buffer, buffers[0].map);
		(vertices ? mVertexBuffer : mIndexBuffer) = buffers[0].buffer;
		return;
	}

	if (buffers[0].map == NULL)
	{
		glBufferData(target, vertices ? VERTEX_BUFFER_SIZE : INDEX_BUFFER_SIZE, NULL, GL_STREAM_DRAW);
		return;
	}

	buffers[0].fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	swapvalues(buffers[0], buffers[1]);
	if (buffers[0].fence != NULL)
	{
		GLenum result;
		do
		{
			result = glClientWaitSync(buffers[0].fence, GL_SYNC_FLUSH_COMMANDS_BIT, 100000000);
		}
		while (result == GL_TIMEOUT_EXPIRED);
		glDeleteSync(buffers[0].fence);
		buffers[0].fence = NULL;
	}
	glBindBuffer(target, buffers[0].buffer);
	if (vertices)
	{
		mVertexBuffer = buffers[0].buffer;
		SetArrayPointers();
	}
	else mIndexBuffer = buffers[0].buffer;
}

void FRenderBatch::DeleteBuffers()
{
	if (gl.vulkan)
	{
		vk->DeleteBuffer(mVertexBuffer);
		vk->DeleteBuffer(mIndexBuffer);
		vk->DeleteBuffer(mStaticVertexBuffer);
		vk->DeleteBuffer(mStaticIndexBuffer);
		memset(mMappedVertices, 0, sizeof(mMappedVertices));
		memset(mMappedIndices, 0, sizeof(mMappedIndices));
		mVertexBuffer = mIndexBuffer = mStaticVertexBuffer = mStaticIndexBuffer = 0;
	}
	if (mMappedVertices[0].map != NULL)
	{
		DeleteMappedBuffers(mMappedVertices);
		DeleteMappedBuffers(mMappedIndices);
		mVertexBuffer = mIndexBuffer = 0;
	}
	if (mVertexBuffer != 0) glDeleteBuffers(1, &mVertexBuffer);
	if (mIndexBuffer != 0) glDeleteBuffers(1, &mIndexBuffer);
	if (mQuadIndexBuffer != 0) glDeleteBuffers(1, &mQuadIndexBuffer);
	mVertexBuffer = mIndexBuffer = mQuadIndexBuffer = 0;
	if (mStaticVertexBuffer != 0) glDeleteBuffers(1, &mStaticVertexBuffer);
	if (mStaticIndexBuffer != 0) glDeleteBuffers(1, &mStaticIndexBuffer);
	mStaticVertexBuffer = mStaticIndexBuffer = 0;
	mStaticVertexCapacity = mStaticIndexCapacity = mStaticVertexUsed = mStaticIndexUsed = 0;
	if (++mStaticGeneration == 0) mStaticGeneration = 1;
	mStaticCounts.Clear();
	mStaticOffsets.Clear();
	mStaticResetPending = true;	// the buffers must be created again
	InvalidateCache();
}

//==========================================================================
//
// Geometry cache
//
//==========================================================================

void FRenderBatch::InvalidateCache()
{
	if (++mGeneration == 0) mGeneration = 1;
	mGroupIndices.Clear();
}

//==========================================================================
//
// The new vertices of a batch get absolute indices so that cached and new
// primitives can be mixed. So there must be enough space left for them before
// the first one is added. If the buffer is full, everything in it is thrown
// away and the cache starts over.
//
//==========================================================================

void FRenderBatch::PrepareVertexSpace()
{
	if (mVertexPos + RESERVED_VERTICES * sizeof(FBatchVertex) > VERTEX_BUFFER_SIZE)
	{
		// Cached primitives in this batch use the old buffer contents.
		if (mIndexCount > 0) DoFlush();
		RestartVertexBuffer();
	}
	mBatchBase = mVertexPos / sizeof(FBatchVertex);
}

void FRenderBatch::RestartVertexBuffer()
{
	BindArrays();
	RestartBuffer(GL_ARRAY_BUFFER);
	InvalidateCache();
}

void FRenderBatch::AddIndices(unsigned int first, unsigned int count)
{
	const unsigned int needed = mPrimType == GL_TRIANGLES ? count : (count - 2) * 3;
	if (mIndexCount + needed > mIndices.Size()) mIndices.Reserve(MAX(4096u, mIndices.Size() + needed));

	unsigned int *index = &mIndices[mIndexCount];
	if (mPrimType == GL_TRIANGLE_STRIP)
	{
		for (unsigned int i = 2; i < count; i++)
		{
			// Every second triangle must be flipped to preserve the orientation
			*index++ = first + i - 2 + (i & 1);
			*index++ = first + i - 1 - (i & 1);
			*index++ = first + i;
		}
	}
	else if (mPrimType == GL_TRIANGLES)
	{
		for (unsigned int i = 0; i < count; i++) *index++ = first + i;
	}
	else
	{
		for (unsigned int i = 2; i < count; i++)
		{
			*index++ = first;
			*index++ = first + i - 1;
			*index++ = first + i;
		}
	}
	mIndexCount += needed;
	batch_primitives++;
}

//==========================================================================
//
//
//
//==========================================================================

void FRenderBatch::Begin()
{
	if (gl_batching && mVertexBuffer != 0 && mIndexBuffer != 0)
	{
		Resume();
	}
}

void FRenderBatch::Resume()
{
	mActive = true;
	// Uniforms and the active shader may have been changed by somebody else.
	gl_RenderState.InvalidateBatchState();
}

//==========================================================================
//
// Draws everything that's left and makes sure that OpenGL's state is what
// the rest of the renderer expects it to be.
//
//==========================================================================

void FRenderBatch::End()
{
	if (!mActive) return;

	Flush();
	UnbindArrays();
	ApplyBlendState();
	mActive = false;
	if (gl.vulkan) return;

	// The current attributes are undefined after drawing with arrays enabled.
	glColor4fv(mCurrent.color);
	glVertexAttrib1f(VATTR_LIGHTLEVEL, mCurrent.lightlevel);
	glVertexAttrib1f(VATTR_LIGHTINDEX, mCurrent.lightindex);
	// Things drawn without the batch may use lights that haven't been sent yet.
	if (GLRenderer->mLightBuffer != NULL) GLRenderer->mLightBuffer->Upload();
	glVertexAttrib4f(VATTR_FOGPARAMS, mCurrent.fogparams[0], mCurrent.fogparams[1], mCurrent.fogparams[2], 0);
}

//==========================================================================
//
//
//
//==========================================================================

void FRenderBatch::ApplyBlendState()
{
	if (gl.vulkan)
	{
		vk->SetBlend(mBlend.SrcBlend, mBlend.DstBlend, mBlend.BlendEquation, mBlend.AlphaTest ? mBlend.AlphaFunc : 0);
		vk->mParams.alphathreshold = mBlend.AlphaThreshold;
		mAppliedBlend = mBlend;
		return;
	}
	if (mBlend.SrcBlend != mAppliedBlend.SrcBlend || mBlend.DstBlend != mAppliedBlend.DstBlend)
	{
		glBlendFunc(mBlend.SrcBlend, mBlend.DstBlend);
	}
	if (mBlend.BlendEquation != mAppliedBlend.BlendEquation)
	{
		glBlendEquation(mBlend.BlendEquation);
	}
	if (mBlend.AlphaFunc != mAppliedBlend.AlphaFunc || mBlend.AlphaThreshold != mAppliedBlend.AlphaThreshold)
	{
		glAlphaFunc(mBlend.AlphaFunc, mBlend.AlphaThreshold);
	}
	if (mBlend.AlphaTest != mAppliedBlend.AlphaTest)
	{
		if (mBlend.AlphaTest) glEnable(GL_ALPHA_TEST);
		else glDisable(GL_ALPHA_TEST);
	}
	mAppliedBlend = mBlend;
}

//==========================================================================
//
//
//
//==========================================================================

void FRenderBatch::BindArrays()
{
	if (mArraysBound || gl.vulkan) return;
	mArraysBound = true;

	glBindBuffer(GL_ARRAY_BUFFER, mVertexBuffer);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mIndexBuffer);
	SetArrayPointers();

	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glEnableVertexAttribArray(VATTR_FOGPARAMS);
	glEnableVertexAttribArray(VATTR_LIGHTLEVEL);
	glEnableVertexAttribArray(VATTR_GLOWDISTANCE);
	glEnableVertexAttribArray(VATTR_LIGHTINDEX);
}

// The pointers refer to the buffer that is bound to GL_ARRAY_BUFFER when they are set.
void FRenderBatch::SetArrayPointers()
{
	glVertexPointer(3, GL_FLOAT, sizeof(FBatchVertex), &BVO->x);
	glTexCoordPointer(2, GL_FLOAT, sizeof(FBatchVertex), &BVO->u);
	glColorPointer(4, GL_FLOAT, sizeof(FBatchVertex), &BVO->color);
	glVertexAttribPointer(VATTR_FOGPARAMS, 3, GL_FLOAT, GL_FALSE, sizeof(FBatchVertex), &BVO->fogparams);
	glVertexAttribPointer(VATTR_LIGHTLEVEL, 1, GL_FLOAT, GL_FALSE, sizeof(FBatchVertex), &BVO->lightlevel);
	glVertexAttribPointer(VATTR_GLOWDISTANCE, 2, GL_FLOAT, GL_FALSE, sizeof(FBatchVertex), &BVO->glowdist);
	glVertexAttribPointer(VATTR_LIGHTINDEX, 1, GL_FLOAT, GL_FALSE, sizeof(FBatchVertex), &BVO->lightindex);
}

void FRenderBatch::UnbindArrays()
{
	if (!mArraysBound) return;
	mArraysBound = false;

	glDisableClientState(GL_VERTEX_ARRAY);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableVertexAttribArray(VATTR_FOGPARAMS);
	glDisableVertexAttribArray(VATTR_LIGHTLEVEL);
	glDisableVertexAttribArray(VATTR_GLOWDISTANCE);
	glDisableVertexAttribArray(VATTR_LIGHTINDEX);

	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);

	// This is expected to be active all the time if it's being used.
	GLRenderer->mVBO->BindVBO();
}

//==========================================================================
//
//
//
//==========================================================================

void FRenderBatch::Upload(unsigned int target, unsigned int offset, unsigned int size, const void *data)
{
	if (mMappedVertices[0].map != NULL)
	{
		memcpy((target == GL_ARRAY_BUFFER ? mMappedVertices : mMappedIndices)[0].map + offset, data, size);
		return;
	}
	if (gl.flags & RFL_MAP_BUFFER_RANGE)
	{
		// This part of the buffer has never been used, so there's no need to synchronize.
		void *map = glMapBufferRange(target, offset, size, GL_MAP_WRITE_BIT|GL_MAP_INVALIDATE_RANGE_BIT|GL_MAP_UNSYNCHRONIZED_BIT);
		if (map != NULL)
		{
			memcpy(map, data, size);
			glUnmapBuffer(target);
			return;
		}
	}
	glBufferSubData(target, offset, size, data);
}

//==========================================================================
//
// Draw the collected primitives.
//
//==========================================================================

void FRenderBatch::DoFlush()
{
	if (mIndexCount > 0) DoFlushStream();
	if (mStaticCounts.Size() > 0) DrawStatic();
}

void FRenderBatch::DoFlushStream()
{
	const unsigned int vertexsize = mVertexCount * sizeof(FBatchVertex);
	const unsigned int indexsize = mIndexCount * sizeof(unsigned int);

	mFlushCount++;
	BindArrays();

	if (mIndexPos + indexsize > INDEX_BUFFER_SIZE)
	{
		RestartBuffer(GL_ELEMENT_ARRAY_BUFFER);
	}

	// The indices are already absolute. PrepareVertexSpace made sure that the
	// new vertices fit at mVertexPos, which is where mBatchBase points to.
	if (vertexsize > 0) Upload(GL_ARRAY_BUFFER, mVertexPos, vertexsize, &mVertices[0]);
	Upload(GL_ELEMENT_ARRAY_BUFFER, mIndexPos, indexsize, &mIndices[0]);
	// The lights these primitives use must be in the GL buffer.
	if (GLRenderer->mLightBuffer != NULL) GLRenderer->mLightBuffer->Upload();
	DrawIndices(GL_TRIANGLES, mIndexCount);

	mVertexPos += vertexsize;
	mIndexPos += indexsize;
	mVertexCount = mIndexCount = 0;
	batch_drawcalls++;
}

void FRenderBatch::DrawIndices(int type, int count)
{
	const void *offset = (const char *)NULL + mIndexPos;
	if (gl.vulkan) vk->Draw(type, mVertexBuffer, mIndexBuffer, &count, &offset, 1);
	else glDrawElements(type, count, GL_UNSIGNED_INT, offset);
}

enum { GROUP_TYPE = 0x7fffffff };	// not a real primitive type, keeps the keys apart

//==========================================================================
//
// Static floors and ceilings (see gl_batch.h)
//
//==========================================================================

CVAR(Bool, gl_staticflats, true, CVAR_ARCHIVE|CVAR_GLOBALCONFIG)
CVAR(Bool, gl_staticwalls, true, CVAR_ARCHIVE|CVAR_GLOBALCONFIG)
extern long gl_frameCount;

enum
{
	STATIC_STABLE_FRAMES = 30,			// how long a changed plane must stay the same before it's stored again
	STATIC_MAX_VERTICES = 1536*1024,	// 96 MB
	STATIC_MAX_WALLSLOTS = 1024*1024,	// 48 MB
	STATIC_MAX_RANGES = 32,				// more than this many and the indices are sent instead
};

void FRenderBatch::ResetStatic(unsigned int vertices, unsigned int walls)
{
	// The GL buffers are only touched when the next frame is drawn.
	// Most walls have 4 vertices, a few more if they are split at a neighbour's floor or ceiling.
	mStaticWanted = MIN<unsigned int>(MAX<unsigned int>(vertices + walls * 6, 16384), STATIC_MAX_VERTICES);
	mWallSlotsWanted = walls * 2;
	mStaticMarked = false;
	mLastWallSlot = NULL;
	mStaticResetPending = true;
	if (++mStaticGeneration == 0) mStaticGeneration = 1;
	mStaticCapture = NULL;
}

void FRenderBatch::PrepareStatic()
{
	mStaticResetPending = false;
	mStaticVertexUsed = mStaticIndexUsed = 0;
	mStaticCounts.Clear();
	mStaticOffsets.Clear();
	mStaticNewVertices.Clear();
	mStaticNewIndices.Clear();
	mStaticVertexUploads.Clear();
	mStaticIndexUploads.Clear();
	mStaticIndexCopy.Clear();

	// Hash table for the walls, at most half full
	unsigned int slots = 1024;
	while (slots < mWallSlotsWanted * 2 && slots < STATIC_MAX_WALLSLOTS) slots <<= 1;
	mWallSlots.Resize(slots);
	memset(&mWallSlots[0], 0, slots * sizeof(FBatchWallSlot));
	mWallSlotsUsed = 0;

	// Every triangle fan of n vertices needs (n-2)*3 indices, so 3 per vertex is enough.
	const unsigned int vertices = mStaticWanted;
	const unsigned int indices = vertices * 3;
	if (gl.vulkan)
	{
		if (vertices != mStaticVertexCapacity)
		{
			vk->DeleteBuffer(mStaticVertexBuffer);
			vk->DeleteBuffer(mStaticIndexBuffer);
			mStaticVertexBuffer = vk->CreateBuffer(FVulkanRenderer::BUF_VERTEX, vertices * sizeof(FBatchVertex));
			mStaticIndexBuffer = vk->CreateBuffer(FVulkanRenderer::BUF_INDEX, indices * sizeof(unsigned int));
			mStaticVertexCapacity = vertices;
			mStaticIndexCapacity = indices;
		}
		return;
	}
	if (mStaticVertexBuffer == 0) glGenBuffers(1, &mStaticVertexBuffer);
	if (mStaticIndexBuffer == 0) glGenBuffers(1, &mStaticIndexBuffer);
	if (vertices != mStaticVertexCapacity)
	{
		glBindBuffer(GL_ARRAY_BUFFER, mStaticVertexBuffer);
		glBufferData(GL_ARRAY_BUFFER, vertices * sizeof(FBatchVertex), NULL, GL_STATIC_DRAW);
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mStaticIndexBuffer);
		glBufferData(GL_ELEMENT_ARRAY_BUFFER, indices * sizeof(unsigned int), NULL, GL_STATIC_DRAW);
		mStaticVertexCapacity = vertices;
		mStaticIndexCapacity = indices;
		glBindBuffer(GL_ARRAY_BUFFER, mArraysBound ? mVertexBuffer : 0);
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mArraysBound ? mIndexBuffer : 0);
	}
}

int FRenderBatch::BeginStaticGroup(const FBatchKey &inkey, FBatchStaticSlot &slot, bool queue, bool owner)
{
	mStaticCapture = NULL;
	if (!mActive || !gl_staticflats || mVertexBuffer == 0 || mStaticWanted == 0) return STATIC_NONE;
	// The light buffer is filled per view, so its indices can't be stored.
	if (mCurrent.lightindex >= 0) return STATIC_NONE;
	if (mStaticResetPending) PrepareStatic();

	if (!(mBlend == mAppliedBlend))
	{
		Flush();
		ApplyBlendState();
	}

	const FBatchKey &key = FinishKey(inkey, GROUP_TYPE);
	if (slot.generation != mStaticGeneration)
	{
		// First time in this level: store it right away.
		memset(&slot, 0, sizeof(slot));
		slot.generation = mStaticGeneration;
		slot.seena = key.a;
		slot.seenb = key.b;
		slot.lastchange = gl_frameCount - STATIC_STABLE_FRAMES;
	}
	else if (slot.stored && slot.a == key.a && slot.b == key.b)
	{
		if (queue) QueueStatic(slot);
		return STATIC_DRAWN;
	}
	else if (slot.locked && !owner)
	{
		return STATIC_NONE;
	}
	else if (slot.seena != key.a || slot.seenb != key.b)
	{
		slot.seena = key.a;
		slot.seenb = key.b;
		slot.lastchange = gl_frameCount;
	}

	// Something that changes all the time stays in the streaming buffer.
	if (gl_frameCount - slot.lastchange < STATIC_STABLE_FRAMES) return STATIC_NONE;

	if (mVertexCount == 0) PrepareVertexSpace();
	mStaticCapture = &slot;
	mStaticKey = key;
	mStaticStartVertex = mVertexCount;
	mStaticStartIndex = mIndexCount;
	mStaticFlushCount = mFlushCount;
	mStaticCacheGeneration = mGeneration;
	return STATIC_RECORD;
}

bool FRenderBatch::ReserveBatch(unsigned int vertices)
{
	if (vertices >= MAX_BATCH_VERTICES || vertices * 3 >= MAX_BATCH_INDICES) return false;
	if (mVertexCount + vertices >= MAX_BATCH_VERTICES || mIndexCount + vertices * 3 >= MAX_BATCH_INDICES) Flush();
	return true;
}

bool FRenderBatch::EndStaticGroup(bool queue)
{
	FBatchStaticSlot *slot = mStaticCapture;
	mStaticCapture = NULL;
	if (slot == NULL) return false;

	// If the batch was drawn in between, the primitives are already on the screen.
	if (mFlushCount != mStaticFlushCount || mGeneration != mStaticCacheGeneration ||
		mIndexCount <= mStaticStartIndex || mVertexCount <= mStaticStartVertex) return false;

	const unsigned int vcount = mVertexCount - mStaticStartVertex;
	const unsigned int icount = mIndexCount - mStaticStartIndex;
	const bool moved = slot->vcount != vcount || slot->icount != icount;
	if (moved)
	{
		// If it's full, it stays in the streaming buffer.
		if (!AllocateStatic(vcount, icount, slot->vfirst, slot->ifirst))
		{
			if (!queue)
			{
				mVertexCount = mStaticStartVertex;
				mIndexCount = mStaticStartIndex;
			}
			return false;
		}
		slot->vcount = vcount;
		slot->icount = icount;
	}
	StoreStatic(slot->vfirst, slot->ifirst, moved || !slot->stored);

	slot->a = mStaticKey.a;
	slot->b = mStaticKey.b;
	slot->stored = true;

	// Draw it from the static buffer, too.
	mVertexCount = mStaticStartVertex;
	mIndexCount = mStaticStartIndex;
	if (queue) QueueStatic(*slot);
	return true;
}

bool FRenderBatch::AllocateStatic(unsigned int vcount, unsigned int icount, unsigned int &vfirst, unsigned int &ifirst)
{
	if (mStaticVertexUsed + vcount > mStaticVertexCapacity || mStaticIndexUsed + icount > mStaticIndexCapacity) return false;
	vfirst = mStaticVertexUsed;
	ifirst = mStaticIndexUsed;
	mStaticVertexUsed += vcount;
	mStaticIndexUsed += icount;
	return true;
}

//==========================================================================
//
// Moves what was added to the batch since mStaticStartVertex and
// mStaticStartIndex to the static buffer. The indices only have to be sent if
// the place is new, they are the same for the same vertex count otherwise.
//
//==========================================================================

void FRenderBatch::StoreStatic(unsigned int vfirst, unsigned int ifirst, bool indices)
{
	const unsigned int vcount = mVertexCount - mStaticStartVertex;
	const unsigned int icount = mIndexCount - mStaticStartIndex;
	{
		FBatchStaticUpload up = { vfirst, vcount };
		const unsigned int first = mStaticNewVertices.Reserve(vcount);
		memcpy(&mStaticNewVertices[first], &mVertices[mStaticStartVertex], vcount * sizeof(FBatchVertex));
		mStaticVertexUploads.Push(up);
	}
	if (indices)
	{
		// The indices of the streaming batch point to where the vertices would have gone there.
		FBatchStaticUpload up = { ifirst, icount };
		const unsigned int base = mBatchBase + mStaticStartVertex;
		const unsigned int first = mStaticNewIndices.Reserve(icount);
		for (unsigned int i = 0; i < icount; i++) mStaticNewIndices[first + i] = mIndices[mStaticStartIndex + i] - base + vfirst;
		mStaticIndexUploads.Push(up);
	}
}

void FRenderBatch::QueueStaticRange(unsigned int ifirst, unsigned int icount)
{
	const char *offset = (const char *)NULL + ifirst * sizeof(unsigned int);
	const unsigned int last = mStaticCounts.Size() - 1;
	if (mStaticCounts.Size() > 0 && (const char *)mStaticOffsets[last] + mStaticCounts[last] * sizeof(unsigned int) == offset)
	{
		// Directly after the last one, e.g. both planes of a sector.
		mStaticCounts[last] += icount;
	}
	else
	{
		mStaticCounts.Push(icount);
		mStaticOffsets.Push(offset);
	}
	batch_primitives++;
	batch_cached++;
}

//==========================================================================
//
// Static walls
//
//==========================================================================

static inline unsigned int WallSlotHash(unsigned int id, unsigned int piece)
{
	return ((id + piece * 0x85EBCA77u) * 0x9E3779B1u) >> 8;
}

void FRenderBatch::PrefetchStatic(unsigned int id) const
{
	if (mWallSlots.Size() != 0) PREFETCH_MEMORY(&mWallSlots[WallSlotHash(id, 0) & (mWallSlots.Size() - 1)]);
}

FBatchWallSlot *FRenderBatch::FindWallSlot(unsigned int id, unsigned int piece)
{
	const unsigned int mask = mWallSlots.Size() - 1;
	unsigned int i = WallSlotHash(id, piece) & mask;
	while (true)
	{
		FBatchWallSlot &slot = mWallSlots[i];
		if (slot.id == id && slot.piece == piece) return &slot;
		if (slot.id == 0)
		{
			if (mWallSlotsUsed * 2 >= mWallSlots.Size()) return NULL;	// full
			mWallSlotsUsed++;
			slot.id = id;
			slot.piece = piece;
			slot.lastchange = gl_frameCount;
			slot.lastframe = gl_frameCount - 1;
			return &slot;
		}
		i = (i + 1) & mask;
	}
}

void FRenderBatch::MarkStaticPrimitive()
{
	mStaticMarked = false;
	mLastWallSlot = NULL;
	if (!mActive || !gl_staticwalls || mVertexBuffer == 0 || mStaticWanted == 0 || mCurrent.lightindex >= 0) return;
	if (mStaticResetPending) PrepareStatic();
	if (mWallSlots.Size() == 0) return;

	// BeginPrimitive must not draw the batch before the wall is added.
	if (!(mBlend == mAppliedBlend))
	{
		Flush();
		ApplyBlendState();
	}
	if (mVertexCount == 0) PrepareVertexSpace();
	mMarkVertex = mVertexCount;
	mMarkIndex = mIndexCount;
	mMarkFlushCount = mFlushCount;
	mMarkGeneration = mGeneration;
	mStaticMarked = true;
}

static inline unsigned long long RotL(unsigned long long v, int n)
{
	return (v << n) | (v >> (64 - n));
}

bool FRenderBatch::LockStaticWall(unsigned int &ifirst, unsigned int &icount)
{
	if (mLastWallSlot == NULL) return false;
	mLastWallSlot->locked = true;
	ifirst = mLastWallSlot->ifirst;
	icount = mLastWallSlot->icount;
	return true;
}

void FRenderBatch::EndStaticPrimitive(unsigned int id, bool owner)
{
	if (!mStaticMarked) return;
	mStaticMarked = false;
	mLastWallSlot = NULL;
	if (mFlushCount != mMarkFlushCount || mGeneration != mMarkGeneration ||
		mVertexCount <= mMarkVertex || mIndexCount <= mMarkIndex) return;
	const unsigned int vcount = mVertexCount - mMarkVertex;
	const unsigned int icount = mIndexCount - mMarkIndex;
	if (vcount > 0xffff || icount > 0xffff) return;

	// A wall can come in several pieces with the same id, e.g. when 3D floors split
	// it. They are drawn in the same order every frame, so the n-th one this frame
	// gets the n-th slot.
	FBatchWallSlot *slot;
	for (unsigned int piece = 0; ; piece++)
	{
		slot = FindWallSlot(id, piece);
		if (slot == NULL || slot->lastframe != gl_frameCount) break;
		if (piece == 15) return;
	}
	if (slot == NULL) return;
	slot->lastframe = gl_frameCount;

	static_assert(sizeof(FBatchVertex) == 64, "the hash below expects 8 words per vertex");
	// A 64 bit hash of the vertices. Four independent lanes, so the processor can
	// work on them at the same time; each vertex is 8 words, so every lane gets 2.
	const unsigned long long *data = (const unsigned long long *)&mVertices[mMarkVertex];
	unsigned long long h0 = 0x9E3779B97F4A7C15ull ^ vcount, h1 = 0xC2B2AE3D27D4EB4Full ^ icount;
	unsigned long long h2 = 0x165667B19E3779F9ull, h3 = 0x85EBCA77C2B2AE63ull;
	for (unsigned int v = 0; v < vcount; v++, data += 8)
	{
		h0 = (h0 ^ data[0]) * 0x100000001B3ull ^ data[4];
		h1 = (h1 ^ data[1]) * 0xC2B2AE3D27D4EB4Full ^ data[5];
		h2 = (h2 ^ data[2]) * 0x9E3779B97F4A7C15ull ^ data[6];
		h3 = (h3 ^ data[3]) * 0x165667B19E3779F9ull ^ data[7];
		h0 = RotL(h0, 29) * 0x85EBCA77C2B2AE63ull;
		h1 = RotL(h1, 31) * 0x27D4EB2F165667C5ull;
		h2 = RotL(h2, 27) * 0x94D049BB133111EBull;
		h3 = RotL(h3, 33) * 0xBF58476D1CE4E5B9ull;
	}
	const unsigned long long hash = ((h0 ^ RotL(h2, 17)) * 0x9E3779B97F4A7C15ull) ^ ((h1 ^ RotL(h3, 23)) * 0xC2B2AE3D27D4EB4Full);

	if (slot->vcount == vcount && slot->icount == icount && slot->hash == hash)
	{
		// Unchanged: drop it from the batch and draw it from the static buffer.
		mVertexCount = mMarkVertex;
		mIndexCount = mMarkIndex;
		QueueStaticRange(slot->ifirst, icount);
		mLastWallSlot = slot;
		return;
	}
	if (slot->locked && !owner) return;

	// Something that changes all the time stays in the streaming buffer.
	if ((unsigned int)hash != slot->seen)
	{
		slot->seen = (unsigned int)hash;
		slot->lastchange = gl_frameCount;
		return;
	}
	if (gl_frameCount - slot->lastchange < STATIC_STABLE_FRAMES) return;

	const bool moved = slot->vcount != vcount || slot->icount != icount;
	if (moved)
	{
		if (!AllocateStatic(vcount, icount, slot->vfirst, slot->ifirst)) return;
		slot->vcount = vcount;
		slot->icount = icount;
	}
	mStaticStartVertex = mMarkVertex;
	mStaticStartIndex = mMarkIndex;
	StoreStatic(slot->vfirst, slot->ifirst, moved);
	slot->hash = hash;
	mVertexCount = mMarkVertex;
	mIndexCount = mMarkIndex;
	QueueStaticRange(slot->ifirst, icount);
	mLastWallSlot = slot;
}

// Contiguous uploads become one.
template<class T> static void UploadRuns(unsigned int target, unsigned int buffer, TArray<T> &data, TArray<FBatchStaticUpload> &uploads)
{
	unsigned int src = 0;
	for (unsigned int i = 0; i < uploads.Size(); )
	{
		const unsigned int dest = uploads[i].dest;
		unsigned int count = uploads[i].count;
		unsigned int j = i + 1;
		while (j < uploads.Size() && uploads[j].dest == dest + count)
		{
			count += uploads[j].count;
			j++;
		}
		if (gl.vulkan) vk->UpdateBuffer(buffer, dest * sizeof(T), count * sizeof(T), &data[src]);
		else glBufferSubData(target, dest * sizeof(T), count * sizeof(T), &data[src]);
		src += count;
		i = j;
	}
	data.Clear();
	uploads.Clear();
}

void FRenderBatch::UploadStatic()
{
	if (mStaticVertexUploads.Size() > 0)
	{
		if (!gl.vulkan) glBindBuffer(GL_ARRAY_BUFFER, mStaticVertexBuffer);
		UploadRuns(GL_ARRAY_BUFFER, mStaticVertexBuffer, mStaticNewVertices, mStaticVertexUploads);
	}
	if (mStaticIndexUploads.Size() > 0)
	{
		for (unsigned int i = 0, src = 0; i < mStaticIndexUploads.Size(); i++)
		{
			const FBatchStaticUpload &up = mStaticIndexUploads[i];
			if (mStaticIndexCopy.Size() < up.dest + up.count) mStaticIndexCopy.Resize(up.dest + up.count);
			memcpy(&mStaticIndexCopy[up.dest], &mStaticNewIndices[src], up.count * sizeof(unsigned int));
			src += up.count;
		}
		if (!gl.vulkan) glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mStaticIndexBuffer);
		UploadRuns(GL_ELEMENT_ARRAY_BUFFER, mStaticIndexBuffer, mStaticNewIndices, mStaticIndexUploads);
	}
}

void FRenderBatch::DrawStatic()
{
	BindArrays();
	UploadStatic();
	// The lights these primitives use must be in the GL buffer.
	if (GLRenderer->mLightBuffer != NULL) GLRenderer->mLightBuffer->Upload();

	if (gl.vulkan)
	{
		vk->Draw(GL_TRIANGLES, mStaticVertexBuffer, mStaticIndexBuffer, &mStaticCounts[0], &mStaticOffsets[0], mStaticCounts.Size());
		batch_drawcalls++;
		mStaticCounts.Clear();
		mStaticOffsets.Clear();
		return;
	}

	glBindBuffer(GL_ARRAY_BUFFER, mStaticVertexBuffer);
	SetArrayPointers();
	if (glMultiDrawElements != NULL && mStaticCounts.Size() <= STATIC_MAX_RANGES)
	{
		// Nothing has to be sent.
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mStaticIndexBuffer);
		glMultiDrawElements(GL_TRIANGLES, &mStaticCounts[0], GL_UNSIGNED_INT, &mStaticOffsets[0], mStaticCounts.Size());
	}
	else
	{
		// Some drivers draw each range separately. When there are many, it's faster
		// to send their indices and draw them all at once.
		unsigned int total = 0;
		for (unsigned int i = 0; i < mStaticCounts.Size(); i++) total += mStaticCounts[i];
		mStaticGathered.Resize(total);
		unsigned int *dest = &mStaticGathered[0];
		const unsigned int *src = &mStaticIndexCopy[0];
		for (unsigned int i = 0; i < mStaticCounts.Size(); i++)
		{
			const unsigned int first = (unsigned int)(((const char *)mStaticOffsets[i] - (const char *)NULL) / sizeof(unsigned int));
			const unsigned int count = mStaticCounts[i];
			for (unsigned int j = 0; j < count; j++) dest[j] = src[first + j];
			dest += count;
		}
		const unsigned int size = mStaticGathered.Size() * sizeof(unsigned int);
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mIndexBuffer);
		if (mIndexPos + size > INDEX_BUFFER_SIZE)
		{
			RestartBuffer(GL_ELEMENT_ARRAY_BUFFER);
		}
		Upload(GL_ELEMENT_ARRAY_BUFFER, mIndexPos, size, &mStaticGathered[0]);
		DrawIndices(GL_TRIANGLES, mStaticGathered.Size());
		mIndexPos += size;
	}
	batch_drawcalls++;
	mStaticCounts.Clear();
	mStaticOffsets.Clear();

	glBindBuffer(GL_ARRAY_BUFFER, mVertexBuffer);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mIndexBuffer);
	SetArrayPointers();
}

//==========================================================================
//
// Vertex attributes
//
//==========================================================================

void FRenderBatch::Color(float r, float g, float b, float a)
{
	mAttrKeyValid = false;
	mCurrent.color[0] = r;
	mCurrent.color[1] = g;
	mCurrent.color[2] = b;
	mCurrent.color[3] = a;
	if (IsDirect()) glColor4f(r, g, b, a);
}

void FRenderBatch::LightLevel(float light)
{
	mAttrKeyValid = false;
	mCurrent.lightlevel = light;
	if (IsDirect()) glVertexAttrib1f(VATTR_LIGHTLEVEL, light);
}

void FRenderBatch::FogParams(float factor, float dist, float density)
{
	mAttrKeyValid = false;
	mCurrent.fogparams[0] = factor;
	mCurrent.fogparams[1] = dist;
	mCurrent.fogparams[2] = density;
}

void FRenderBatch::LightIndex(float index)
{
	if (index != mCurrent.lightindex)
	{
		mAttrKeyValid = false;
		mCurrent.lightindex = index;
	}
	if (IsDirect()) glVertexAttrib1f(VATTR_LIGHTINDEX, index);
}

void FRenderBatch::GlowDistance(float top, float bottom)
{
	mAttrKeyValid = false;
	mCurrent.glowdist[0] = top;
	mCurrent.glowdist[1] = bottom;
	if (IsDirect()) glVertexAttrib2f(VATTR_GLOWDISTANCE, top, bottom);
}

//==========================================================================
//
// Primitives
//
//==========================================================================

void FRenderBatch::GrowVertexArray()
{
	mVertices.Resize(mVertices.Size() == 0 ? 4096 : mVertices.Size() * 2);
}

void FRenderBatch::BeginPrimitive(int type)
{
	if (IsDirect())
	{
		glBegin(type);
		return;
	}

	if (!(mBlend == mAppliedBlend))
	{
		Flush();
		ApplyBlendState();
	}
	if (mVertexCount == 0) PrepareVertexSpace();
	mPrimType = type;
	mPrimStart = mVertexCount;
	mCacheSlot = NULL;
}

bool FRenderBatch::BeginCachedPrimitive(int type, const FBatchKey &inkey, FBatchCacheSlot &slot)
{
	if (!mActive)
	{
		BeginPrimitive(type);
		return false;
	}

	if (!(mBlend == mAppliedBlend))
	{
		Flush();
		ApplyBlendState();
	}

	const FBatchKey &key = FinishKey(inkey, type);

	mPrimType = type;
	if (slot.generation == mGeneration && slot.a == key.a && slot.b == key.b)
	{
		// Still in the buffer, so only the indices are needed.
		AddIndices(slot.first, slot.count);
		batch_cached++;
		if (mIndexCount >= MAX_BATCH_INDICES) DoFlush();
		return true;
	}

	if (mVertexCount == 0) PrepareVertexSpace();
	mPrimStart = mVertexCount;
	mCacheSlot = &slot;
	mCacheKey = key;
	return false;
}

//==========================================================================
//
// Adds the current vertex attributes and the primitive type to the key.
// All subsectors of a flat use the same key so remember the last result.
//
//==========================================================================

const FBatchKey &FRenderBatch::FinishKey(const FBatchKey &inkey, int type)
{
	if (!mAttrKeyValid)
	{
		mAttrKey = FBatchKey();
		for (int i = 0; i < 4; i++) mAttrKey.Add(mCurrent.color[i]);
		for (int i = 0; i < 3; i++) mAttrKey.Add(mCurrent.fogparams[i]);
		mAttrKey.Add(mCurrent.lightlevel);
		mAttrKey.Add(mCurrent.glowdist[0]);
		mAttrKey.Add(mCurrent.glowdist[1]);
		mAttrKey.Add(mCurrent.lightindex);
		mAttrKeyValid = true;
		mLastKeyValid = false;
	}
	if (!mLastKeyValid || !(mLastInKey == inkey) || mLastType != type)
	{
		mLastOutKey = inkey;
		mLastOutKey.Add(mAttrKey.a);
		mLastOutKey.Add(mAttrKey.b);
		mLastOutKey.Add((unsigned int)type);
		mLastOutKey.Finish();
		mLastInKey = inkey;
		mLastType = type;
		mLastKeyValid = true;
	}
	return mLastOutKey;
}

//==========================================================================
//
// Cached groups of primitives. A group's indices are stored as they are,
// because they already point to the absolute vertex positions.
//
//==========================================================================


bool FRenderBatch::BeginCachedGroup(const FBatchKey &inkey, FBatchCacheSlot &slot)
{
	mGroupSlot = NULL;
	if (!mActive) return false;

	if (!(mBlend == mAppliedBlend))
	{
		Flush();
		ApplyBlendState();
	}

	const FBatchKey &key = FinishKey(inkey, GROUP_TYPE);
	if (slot.generation == mGeneration && slot.a == key.a && slot.b == key.b)
	{
		const unsigned int count = slot.count;
		if (mIndexCount + count > mIndices.Size()) mIndices.Reserve(MAX(4096u, mIndices.Size() + count));
		memcpy(&mIndices[mIndexCount], &mGroupIndices[slot.first], count * sizeof(unsigned int));
		mIndexCount += count;
		batch_primitives++;
		batch_cached++;
		if (mIndexCount >= MAX_BATCH_INDICES) DoFlush();
		return true;
	}

	// Record the group. It can only be stored if it ends up in one batch.
	mGroupSlot = &slot;
	mGroupKey = key;
	mGroupStartIndex = mIndexCount;
	mGroupGeneration = mGeneration;
	mGroupFlushCount = mFlushCount;
	return false;
}

void FRenderBatch::EndCachedGroup()
{
	FBatchCacheSlot *slot = mGroupSlot;
	mGroupSlot = NULL;
	if (slot == NULL) return;

	if (mGeneration == mGroupGeneration && mFlushCount == mGroupFlushCount && mIndexCount > mGroupStartIndex)
	{
		const unsigned int count = mIndexCount - mGroupStartIndex;
		const unsigned int first = mGroupIndices.Reserve(count);
		memcpy(&mGroupIndices[first], &mIndices[mGroupStartIndex], count * sizeof(unsigned int));
		slot->a = mGroupKey.a;
		slot->b = mGroupKey.b;
		slot->first = first;
		slot->count = count;
		slot->generation = mGeneration;
	}
}

// [Karto] Vulkan has no glBegin.
void FRenderBatch::DrawPrimitive()
{
	const unsigned int count = mVertexCount;
	int type = mPrimType;
	mIndexCount = 0;
	if (mVertexPos + count * sizeof(FBatchVertex) > VERTEX_BUFFER_SIZE)
	{
		RestartBuffer(GL_ARRAY_BUFFER);
		InvalidateCache();
		mBatchBase = 0;
	}
	if (type == GL_TRIANGLE_STRIP || type == GL_TRIANGLE_FAN)
	{
		if (count >= 3) AddIndices(mBatchBase, count);
		type = GL_TRIANGLES;
	}
	else
	{
		if (mIndices.Size() < count * 2) mIndices.Resize(MAX(4096u, count * 2));
		if (type == GL_QUADS)
		{
			for (unsigned int i = 0; i + 4 <= count; i += 4)
			{
				static const int corners[] = { 0, 1, 2, 0, 2, 3 };
				for (int j = 0; j < 6; j++) mIndices[mIndexCount++] = mBatchBase + i + corners[j];
			}
			type = GL_TRIANGLES;
		}
		else while (mIndexCount < count)
		{
			mIndices[mIndexCount] = mBatchBase + mIndexCount;
			mIndexCount++;
		}
	}
	if (mIndexCount > 0)
	{
		const unsigned int vertexsize = count * sizeof(FBatchVertex), indexsize = mIndexCount * sizeof(unsigned int);
		if (mIndexPos + indexsize > INDEX_BUFFER_SIZE) RestartBuffer(GL_ELEMENT_ARRAY_BUFFER);
		Upload(GL_ARRAY_BUFFER, mVertexPos, vertexsize, &mVertices[0]);
		Upload(GL_ELEMENT_ARRAY_BUFFER, mIndexPos, indexsize, &mIndices[0]);
		if (GLRenderer->mLightBuffer != NULL) GLRenderer->mLightBuffer->Upload();
		DrawIndices(type, mIndexCount);
		mVertexPos += vertexsize;
		mIndexPos += indexsize;
	}
	mVertexCount = mIndexCount = 0;
}

void FRenderBatch::EndPrimitive()
{
	if (!mActive)
	{
		if (gl.vulkan) DrawPrimitive();
		else glEnd();
		return;
	}

	const unsigned int count = mVertexCount - mPrimStart;
	FBatchCacheSlot *slot = mCacheSlot;
	mCacheSlot = NULL;
	if (count < 3)
	{
		mVertexCount = mPrimStart;
		return;
	}

	AddIndices(mBatchBase + mPrimStart, count);

	if (slot != NULL)
	{
		// The vertices will be uploaded with this batch and stay where they are.
		slot->a = mCacheKey.a;
		slot->b = mCacheKey.b;
		slot->first = mBatchBase + mPrimStart;
		slot->count = count;
		slot->generation = mGeneration;
	}

	if (mVertexCount >= MAX_BATCH_VERTICES || mIndexCount >= MAX_BATCH_INDICES) DoFlush();
}

void FRenderBatch::AddQuad(const float (&corners)[4][3], float ul, float ur, float vt, float vb, const FBatchAttributes &attributes)
{
	if (mVertexCount == 0) PrepareVertexSpace();
	mPrimType = GL_TRIANGLE_STRIP;
	mPrimStart = mVertexCount;
	mCacheSlot = NULL;
	while (mVertexCount + 4 > mVertices.Size()) GrowVertexArray();
	FBatchVertex *vertex = &mVertices[mVertexCount];
	for (int i = 0; i < 4; i++)
	{
		SetVertex(vertex[i], corners[i][0], corners[i][1], corners[i][2], (i & 1) ? ur : ul, (i & 2) ? vb : vt, attributes);
	}
	mVertexCount += 4;
	EndPrimitive();
}

//==========================================================================
//
// The same two triangles for each quad as in AddIndices
//
//==========================================================================

static void MakeQuadIndices(unsigned int *index, unsigned int first, unsigned int count)
{
	for (unsigned int i = 0; i < count; i++, first += 4, index += 6)
	{
		index[0] = first;
		index[1] = first + 1;
		index[2] = first + 2;
		index[3] = first + 2;
		index[4] = first + 1;
		index[5] = first + 3;
	}
}

//==========================================================================
//
// Many quads at once are sent from where they are. Few are added to the others.
//
//==========================================================================

void FRenderBatch::AddQuads(const FBatchVertex *vertices, unsigned int count)
{
	if (count == 0) return;

	// Leave the current attributes as if each had been added with BeginPrimitive and so on.
	const float glow0 = mCurrent.glowdist[0], glow1 = mCurrent.glowdist[1];
	mCurrent = vertices[count * 4 - 1];
	mCurrent.glowdist[0] = glow0;
	mCurrent.glowdist[1] = glow1;
	mAttrKeyValid = false;

	if (count >= MANY_QUADS && !gl.vulkan)
	{
		SpriteFlush.Clock();
		Flush();
		SpriteFlush.Unclock();
		DrawQuads(vertices, count);
		return;
	}

	while (count > 0)
	{
		if (mVertexCount == 0) PrepareVertexSpace();

		const unsigned int room = MIN<unsigned int>((MAX_BATCH_VERTICES + 3 - mVertexCount) / 4, (MAX_BATCH_INDICES + 5 - mIndexCount) / 6);
		const unsigned int n = MIN(room, count);
		while (mVertexCount + n * 4 > mVertices.Size()) GrowVertexArray();
		memcpy(&mVertices[mVertexCount], vertices, n * QUAD_SIZE);

		if (mIndexCount + n * 6 > mIndices.Size()) mIndices.Reserve(MAX(4096u, mIndices.Size() + n * 6));
		MakeQuadIndices(&mIndices[mIndexCount], mBatchBase + mVertexCount, n);
		mVertexCount += n * 4;
		mIndexCount += n * 6;
		batch_primitives += n;
		vertices += n * 4;
		count -= n;

		if (mVertexCount >= MAX_BATCH_VERTICES || mIndexCount >= MAX_BATCH_INDICES) DoFlush();
	}
}

//==========================================================================
//
// Draws many quads at once. Their vertices are copied on several threads,
// and the indices are already on the graphics card: Quad number n in the
// vertex buffer always has the same ones.
//
//==========================================================================

struct FQuadCopy
{
	const FBatchVertex *from;
	FBatchVertex *to;
};

static void CopyQuads(void *context, unsigned from, unsigned to)
{
	const FQuadCopy &copy = *(const FQuadCopy *)context;
	memcpy(copy.to + from * 4, copy.from + from * 4, (to - from) * 4 * sizeof(FBatchVertex));
}

void FRenderBatch::DrawQuads(const FBatchVertex *vertices, unsigned int count)
{
	BindArrays();
	if (mQuadIndexBuffer == 0)
	{
		const unsigned int quads = VERTEX_BUFFER_SIZE / QUAD_SIZE;
		TArray<unsigned int> indices;
		indices.Resize(quads * 6);
		MakeQuadIndices(&indices[0], 0, quads);
		glGenBuffers(1, &mQuadIndexBuffer);
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mQuadIndexBuffer);
		glBufferData(GL_ELEMENT_ARRAY_BUFFER, indices.Size() * sizeof(unsigned int), &indices[0], GL_STATIC_DRAW);
	}
	else
	{
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mQuadIndexBuffer);
	}
	// The lights these primitives use must be in the GL buffer.
	if (GLRenderer->mLightBuffer != NULL) GLRenderer->mLightBuffer->Upload();

	while (count > 0)
	{
		const unsigned int n = MIN<unsigned int>(count, MAX_QUADS);
		const unsigned int size = n * QUAD_SIZE;

		mVertexPos = (mVertexPos + QUAD_SIZE - 1) / QUAD_SIZE * QUAD_SIZE;
		SpriteSpace.Clock();
		if (mVertexPos + size > VERTEX_BUFFER_SIZE) RestartVertexBuffer();

		void *map = NULL;
		const bool mapped = mMappedVertices[0].map != NULL;
		if (mapped)
		{
			map = mMappedVertices[0].map + mVertexPos;
		}
		else if (gl.flags & RFL_MAP_BUFFER_RANGE)
		{
			// As in Upload
			map = glMapBufferRange(GL_ARRAY_BUFFER, mVertexPos, size, GL_MAP_WRITE_BIT|GL_MAP_INVALIDATE_RANGE_BIT|GL_MAP_UNSYNCHRONIZED_BIT);
		}
		if (map != NULL)
		{
			SpriteSpace.Unclock();
			FQuadCopy copy = { vertices, (FBatchVertex *)map };
			SpriteCopy.Clock();
			gl_RunParallel(n, 512, CopyQuads, &copy);
			SpriteCopy.Unclock();
			SpriteSpace.Clock();
			if (!mapped) glUnmapBuffer(GL_ARRAY_BUFFER);
		}
		else
		{
			glBufferSubData(GL_ARRAY_BUFFER, mVertexPos, size, vertices);
		}
		SpriteSpace.Unclock();
		SpriteCall.Clock();
		glDrawElements(GL_TRIANGLES, n * 6, GL_UNSIGNED_INT, (const char *)NULL + mVertexPos / QUAD_SIZE * 6 * sizeof(unsigned int));
		SpriteCall.Unclock();

		mVertexPos += size;
		mFlushCount++;
		batch_drawcalls++;
		batch_primitives += n;
		vertices += n * 4;
		count -= n;
	}
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mIndexBuffer);
}

//==========================================================================
//
// Render state
//
//==========================================================================

//==========================================================================
//
// Normal translucency (source alpha, 1 - source alpha), additive translucency
// (source alpha, 1), opaque drawing (1, 0) and additive color blending
// (source color, 1) can all be done with (1, 1 - source alpha) when the shader
// does the multiplication by the source factor and sends 1 - destination
// factor as alpha. The blend mode is 0 for normal, 1 for additive, 2 for
// opaque and 3 for color blending, as in main.fp. Returns false for all other
// blend modes.
//
//==========================================================================

bool FRenderBatch::GetPremultiplyParams(float &alphathreshold, float &blendmode) const
{
	if (!mActive || mBlend.BlendEquation != GL_FUNC_ADD) return false;
	if (mBlend.SrcBlend == GL_SRC_ALPHA && mBlend.DstBlend == GL_ONE_MINUS_SRC_ALPHA) blendmode = 0.f;
	else if (mBlend.SrcBlend == GL_SRC_ALPHA && mBlend.DstBlend == GL_ONE) blendmode = 1.f;
	else if (mBlend.SrcBlend == GL_ONE && mBlend.DstBlend == GL_ZERO) blendmode = 2.f;
	else if (mBlend.SrcBlend == GL_SRC_COLOR && mBlend.DstBlend == GL_ONE) blendmode = 3.f;
	else return false;
	if (!mBlend.AlphaTest) alphathreshold = -1.f;
	else if (mBlend.AlphaFunc == GL_GEQUAL) alphathreshold = mBlend.AlphaThreshold;
	else return false;
	return true;
}

bool FRenderBatch::BlendFunc(int src, int dst)
{
	mBlend.SrcBlend = src;
	mBlend.DstBlend = dst;
	if (!IsDirect()) return true;
	mAppliedBlend.SrcBlend = src;
	mAppliedBlend.DstBlend = dst;
	return false;
}

bool FRenderBatch::BlendEquation(int eq)
{
	mBlend.BlendEquation = eq;
	if (!IsDirect()) return true;
	mAppliedBlend.BlendEquation = eq;
	return false;
}

bool FRenderBatch::AlphaFunc(int func, float threshold)
{
	mBlend.AlphaFunc = func;
	mBlend.AlphaThreshold = threshold;
	if (!IsDirect()) return true;
	mAppliedBlend.AlphaFunc = func;
	mAppliedBlend.AlphaThreshold = threshold;
	return false;
}

bool FRenderBatch::EnableAlphaTest(bool on)
{
	mBlend.AlphaTest = on;
	if (!IsDirect()) return true;
	mAppliedBlend.AlphaTest = on;
	return false;
}
