/*
** gl_lightbuffer.cpp
** dynamic light buffer for shader rendering
**
**---------------------------------------------------------------------------
** Copyright 2009 Christoph Oelckers
** All rights reserved.
**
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

//==========================================================================
//
// The lights of all surfaces of a frame in one texture buffer.
//
// With shader lights, every surface's lights used to be sent as uniforms
// right before it was drawn, which ended the current batch twice for each
// lit surface. Now the lights go into this buffer, and each vertex carries
// the index of its surface's entry, so lit and unlit surfaces can share a
// draw call.
//
// An entry is one header texel (number of normal, subtractive and additive
// light texels, like the old 'lightrange' uniform) followed by the light
// texels (two per light: position and radius, color).
//
//==========================================================================

#include "gl/system/gl_system.h"
#include "c_cvars.h"
#include "templates.h"
#include "gl/system/gl_interface.h"
#include "gl/renderer/gl_batch.h"
#include "gl/shaders/gl_shader.h"
#include "gl/dynlights/gl_lightbuffer.h"
#include "gl/vulkan/vk_renderer.h"

FLightBuffer::FLightBuffer()
{
	int maxtexels = MAX_CAPACITY;
	if (!gl.vulkan) glGetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &maxtexels);
	mMaxCapacity = maxtexels > 0 ? MIN<unsigned int>(maxtexels, MAX_CAPACITY) : MIN_CAPACITY;
	mCapacity = MIN<unsigned int>(START_CAPACITY, mMaxCapacity);
	mCount = mUploaded = mRejected = 0;
	mOverflow = false;
	mData.Resize(mCapacity * 4);
	mBuffer = mTexture = 0;
	mMap = NULL;
	if (gl.vulkan) return;

	glGenBuffers(1, &mBuffer);
	glBindBuffer(GL_TEXTURE_BUFFER, mBuffer);
	glBufferData(GL_TEXTURE_BUFFER, mCapacity * 16, NULL, GL_STREAM_DRAW);
	glBindBuffer(GL_TEXTURE_BUFFER, 0);

	// The texture stays bound to its own unit all the time.
	glGenTextures(1, &mTexture);
	glActiveTexture(GL_TEXTURE0 + LIGHTBUFFER_TEXTURE_UNIT);
	glBindTexture(GL_TEXTURE_BUFFER, mTexture);
	glTexBufferARB(GL_TEXTURE_BUFFER, GL_RGBA32F, mBuffer);
	glActiveTexture(GL_TEXTURE0);

	// No lights for vertices that don't set an index.
	glVertexAttrib1f(VATTR_LIGHTINDEX, -1.f);
}

FLightBuffer::~FLightBuffer()
{
	if (gl.vulkan) return;
	glActiveTexture(GL_TEXTURE0 + LIGHTBUFFER_TEXTURE_UNIT);
	glBindTexture(GL_TEXTURE_BUFFER, 0);
	glActiveTexture(GL_TEXTURE0);
	glDeleteTextures(1, &mTexture);
	glDeleteBuffers(1, &mBuffer);
}

//==========================================================================
//
// Starts a new view. The GL buffer gets new storage so that the driver
// never has to wait for the previous frame's draws.
//
//==========================================================================

void FLightBuffer::Begin()
{
	if (mOverflow && mCapacity < mMaxCapacity)
	{
		// Enough for everything the last view wanted, with some room to spare.
		const unsigned int wanted = mCount + mRejected;
		mCapacity = MIN(MAX(mCapacity * 2, wanted + wanted / 4), mMaxCapacity);
		mData.Resize(mCapacity * 4);
	}
	mOverflow = false;
	mRejected = 0;
	mCount = mUploaded = 0;
	if (gl.vulkan)
	{
		mMap = vk->NewLights(mCapacity);
		return;
	}
	glBindBuffer(GL_TEXTURE_BUFFER, mBuffer);
	glBufferData(GL_TEXTURE_BUFFER, mCapacity * 16, NULL, GL_STREAM_DRAW);
	glBindBuffer(GL_TEXTURE_BUFFER, 0);
}

//==========================================================================
//
// numlights and data are what FDynLightData::Combine produces.
// Returns the index of the entry, or -1 if the buffer is full. In that
// case the surface is drawn without lights and the buffer grows for the
// next view.
//
//==========================================================================

int FLightBuffer::Add(const int *numlights, const float *data)
{
	const unsigned int texels = numlights[2];
	if (mCount + 1 + texels > mCapacity)
	{
		mOverflow = true;
		mRejected += 1 + texels;
		return -1;
	}
	const int index = mCount;
	float *out = &mData[mCount * 4];
	out[0] = (float)numlights[0];
	out[1] = (float)numlights[1];
	out[2] = (float)numlights[2];
	out[3] = 0.f;
	memcpy(out + 4, data, texels * 4 * sizeof(float));
	mCount += 1 + texels;

	// Without batching, the draw call comes right after this.
	if (!gl_Batch.IsActive()) DoUpload();
	return index;
}

//==========================================================================
//
// Sends the entries that were added since the last upload. Must happen
// before any draw call that uses them.
//
//==========================================================================

void FLightBuffer::DoUpload()
{
	if (gl.vulkan)
	{
		memcpy(mMap + mUploaded * 4, &mData[mUploaded * 4], (mCount - mUploaded) * 16);
		mUploaded = mCount;
		return;
	}
	glBindBuffer(GL_TEXTURE_BUFFER, mBuffer);
	glBufferSubData(GL_TEXTURE_BUFFER, mUploaded * 16, (mCount - mUploaded) * 16, &mData[mUploaded * 4]);
	glBindBuffer(GL_TEXTURE_BUFFER, 0);
	mUploaded = mCount;
}
