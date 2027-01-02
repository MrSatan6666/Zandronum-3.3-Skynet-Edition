/*
** gl_spriteatlas.cpp
** sprite atlas pages so that sprites can share draw calls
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
// Sprite atlas
//
// Every sprite frame used to be its own texture, so the renderer had to end
// the current draw call whenever the next sprite showed a different frame.
// With many different actors on screen this meant one draw call for every
// three or four sprites.
//
// Here the frames are packed into a few large textures (pages). A sprite in
// the atlas only needs its page to be bound, and its texture coordinates are
// moved into its rectangle, so sprites with different frames can share a
// draw call.
//
// Each image gets a one texel border that repeats its edge texels. This is
// what clamping did with the image's own texture, so filtering gives the
// same result. Sprite textures have no mipmaps, so nothing else can reach
// a neighbour in the page.
//
// Images that can't be here keep using their own texture: larger than
// MAX_IMAGE (MAX_BIG_IMAGE with large pages and enough space), warped, camera textures, colormaps that are baked into the
// texture, no-filter textures and textures that need a size that differs
// from the image (older hardware without non power of 2 textures).
//
// The atlas is emptied when textures are flushed and on each new level.
// When it is full, new images use their own texture until then.
//
//==========================================================================

#include <limits.h>
#include <stdlib.h>
#include "gl/system/gl_system.h"
#include "c_cvars.h"
#include "c_dispatch.h"
#include "templates.h"
#include "textures/textures.h"
#include "gl/system/gl_interface.h"
#include "gl/system/gl_cvars.h"
#include "gl/renderer/gl_renderer.h"
#include "gl/renderer/gl_batch.h"
#include "gl/renderer/gl_pipelinestate.h"
#include "gl/textures/gl_material.h"
#include "gl/textures/gl_hwtexture.h"
#include "gl/textures/gl_spriteatlas.h"
#include "gl/vulkan/vk_renderer.h"

extern TexFilter_s TexFilter[];
extern int TexFormat[];
EXTERN_CVAR(Int, gl_texture_filter)
EXTERN_CVAR(Int, gl_texture_format)

CUSTOM_CVAR(Bool, gl_spriteatlas, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
{
	if (GLRenderer != NULL) GLRenderer->FlushTextures();
}

FSpriteAtlas gl_SpriteAtlas;

//==========================================================================
//
//
//
//==========================================================================

FSpriteAtlas::FSpriteAtlas()
{
	mGeneration = 1;
	mPageSize = PAGE_SIZE;
	mFormat = GL_RGBA8;
	mFilter = GL_NEAREST;
	mResetPending = false;
	mFull = false;
	mWhiteGen = 0;
	mBigArea = 0;
	mPlaces = 1;
	mHuge = false;
}

FSpriteAtlas::~FSpriteAtlas()
{
	// The GL context is gone by now. FGLRenderer's destructor already
	// deleted the textures through FMaterial::FlushAll.
}

//==========================================================================
//
//
//
//==========================================================================

bool FSpriteAtlas::IsEnabled()
{
	return gl_spriteatlas && (gl.flags & RFL_NPOT_TEXTURE) && gl.max_texturesize >= 1024;
}

//==========================================================================
//
// Deletes all pages. Only call this with a GL context.
//
//==========================================================================

void FSpriteAtlas::Reset()
{
	for (unsigned i = 0; i < mPages.Size(); i++)
	{
		FHardwareTexture::DeleteTexture(mPages[i].texture);
		FHardwareTexture::DeleteTexture(mPages[i].brighttexture);
	}
	mPages.Clear();
	mEntries.Clear();
	mTranslated.clear();
	mGeneration++;
	mPlaces++;
	mFull = false;
	mBigArea = 0;
	mResetPending = false;
}

//==========================================================================
//
// The texture's images are about to be recreated. Their old space in the
// atlas is not reused until the next reset.
//
//==========================================================================

void FSpriteAtlas::Invalidate(FGLTexture *tex)
{
	if (tex->mAtlasGen == mGeneration) tex->mAtlasGen = 0;
	if (tex->mAtlasTransGen == mGeneration)
	{
		for (auto it = mTranslated.begin(); it != mTranslated.end(); )
		{
			if (it->first.tex == tex) it = mTranslated.erase(it);
			else ++it;
		}
		tex->mAtlasTransGen = 0;
	}
}

//==========================================================================
//
// The same image that FGLTexture::BindPatch would upload
//
//==========================================================================

unsigned char *FSpriteAtlas::CreateBuffer(FGLTexture *tex, int translation, int &w, int &h)
{
	unsigned char *buffer = tex->CreateTexBuffer(CM_DEFAULT, translation, w, h, tex->bExpand, NULL, 0);
	if (buffer != NULL) tex->tex->ProcessData(buffer, w, h, true);
	return buffer;
}

//==========================================================================
//
//
//
//==========================================================================

unsigned int FSpriteAtlas::CreatePageTexture()
{
	const unsigned int texture = gl_State.GenTexture();
	FHardwareTexture::BindRaw(0, texture);
	gl_State.TexImage(mFormat, mPageSize, mPageSize, false, NULL);
	gl_State.TexParameter(GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	gl_State.TexParameter(GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	// Sprite textures have no mipmaps, so this is what FHardwareTexture uses for them.
	gl_State.TexParameter(GL_TEXTURE_MIN_FILTER, mFilter);
	gl_State.TexParameter(GL_TEXTURE_MAG_FILTER, mFilter);
	return texture;
}

//==========================================================================
//
// Copies an image with its border into a page
//
//==========================================================================

void FSpriteAtlas::Upload(unsigned int texture, int x, int y, const unsigned char *buffer, int w, int h)
{
	const int bw = w + 2 * BORDER, bh = h + 2 * BORDER;
	TArray<unsigned char> data(bw * bh * 4);
	data.Resize(bw * bh * 4);
	unsigned int *dest = (unsigned int *)&data[0];
	const unsigned int *src = (const unsigned int *)buffer;

	for (int dy = 0; dy < bh; dy++)
	{
		const int sy = clamp(dy - BORDER, 0, h - 1);
		const unsigned int *srow = src + sy * w;
		unsigned int *drow = dest + dy * bw;
		for (int dx = 0; dx < BORDER; dx++)
		{
			drow[dx] = srow[0];
			drow[bw - 1 - dx] = srow[w - 1];
		}
		memcpy(drow + BORDER, srow, w * 4);
	}

	FHardwareTexture::BindRaw(0, texture);
	gl_State.TexSubImage(x - BORDER, y - BORDER, bw, bh, &data[0]);
}

//==========================================================================
//
// Makes the first page larger when it's full, instead of adding another one,
// because only sprites from the same page can be in the same draw call. All
// images stay where they are, the new space is to the right and below.
//
//==========================================================================

bool FSpriteAtlas::Grow()
{
	if (mPages.Size() != 1 || mPageSize != PAGE_SIZE || gl.max_texturesize < 2 * HUGE_PAGE_SIZE) return false;

	unsigned char *buffer = gl.vulkan ? NULL : (unsigned char *)malloc((size_t)PAGE_SIZE * PAGE_SIZE * 4);
	if (buffer == NULL && !gl.vulkan) return false;

	// What's waiting to be drawn has the old coordinates.
	gl_Batch.Flush();
	FPage &page = mPages[0];
	mPageSize = HUGE_PAGE_SIZE;
	unsigned int *textures[] = { &page.texture, &page.brighttexture };
	for (int i = 0; i < 2; i++)
	{
		if (*textures[i] == 0) continue;
		if (gl.vulkan)
		{
			const unsigned int old = *textures[i];
			*textures[i] = CreatePageTexture();
			vk->CopyTexture(0, old, PAGE_SIZE, PAGE_SIZE);
			FHardwareTexture::DeleteTexture(old);
			continue;
		}
		FHardwareTexture::BindRaw(0, *textures[i]);
		glPixelStorei(GL_PACK_ALIGNMENT, 4);
		glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, buffer);
		FHardwareTexture::DeleteTexture(*textures[i]);
		*textures[i] = CreatePageTexture();
		glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, PAGE_SIZE, PAGE_SIZE, GL_RGBA, GL_UNSIGNED_BYTE, buffer);
	}
	free(buffer);

	const float scale = PAGE_SIZE / (float)HUGE_PAGE_SIZE;
	for (unsigned i = 0; i <= mEntries.Size(); i++)
	{
		FSpriteAtlasEntry &entry = i < mEntries.Size() ? mEntries[i] : mWhite;
		entry.u0 *= scale;
		entry.v0 *= scale;
		entry.su *= scale;
		entry.sv *= scale;
	}
	mPlaces++;
	mHuge = true;
	return true;
}

//==========================================================================
//
// Finds space for a w*h rectangle (with border) on the shelves of the pages
//
//==========================================================================

bool FSpriteAtlas::Allocate(int w, int h, int &page, int &x, int &y)
{
	const int height = (h + SHELF_ROUND - 1) & ~(SHELF_ROUND - 1);
	int bestpage = -1, bestshelf = -1, bestheight = INT_MAX;

	// The lowest existing shelf that doesn't waste too much space
	for (unsigned p = 0; p < mPages.Size(); p++)
	{
		for (unsigned s = 0; s < mPages[p].shelves.Size(); s++)
		{
			const FShelf &shelf = mPages[p].shelves[s];
			if (shelf.height >= height && shelf.height < bestheight && shelf.height <= height + height / 2 + SHELF_ROUND &&
				shelf.used + w <= mPageSize)
			{
				bestpage = p;
				bestshelf = s;
				bestheight = shelf.height;
			}
		}
	}

	if (bestpage < 0)
	{
		// A new shelf
		for (unsigned p = 0; p < mPages.Size() && bestpage < 0; p++)
		{
			if (mPages[p].bottom + height <= mPageSize)
			{
				FShelf shelf = { mPages[p].bottom, height, 0 };
				mPages[p].bottom += height;
				bestpage = p;
				bestshelf = mPages[p].shelves.Push(shelf);
			}
		}
	}

	if (bestpage < 0 && Grow()) return Allocate(w, h, page, x, y);

	if (bestpage < 0 && (mPages.Size() == 0 || (int)mPages.Size() < MaxPages()))
	{
		// A new page
		if (mPages.Size() == 0)
		{
			// Sprites on different pages can't be in the same draw call, and when their order is mixed
			// that makes hundreds of them. The monsters of Doom 2 don't fit into a small page.
			mPageSize = mHuge ? (int)HUGE_PAGE_SIZE : gl.max_texturesize >= 2 * PAGE_SIZE ? (int)PAGE_SIZE : MIN<int>(SMALL_PAGE_SIZE, gl.max_texturesize);
			const int format = gl_texture_format >= 0 && gl_texture_format < 4 ? gl_texture_format : 0;
			mFormat = TexFormat[format];
			mFilter = TexFilter[clamp<int>(gl_texture_filter, 0, 5)].magfilter;
		}
		FPage newpage;
		newpage.texture = CreatePageTexture();
		newpage.brighttexture = 0;
		newpage.bottom = height;
		FShelf shelf = { 0, height, 0 };
		newpage.shelves.Push(shelf);
		bestpage = mPages.Push(newpage);
		bestshelf = 0;
	}

	if (bestpage < 0)
	{
		// Everything is full. Try any shelf that's high enough.
		for (unsigned p = 0; p < mPages.Size(); p++)
		{
			for (unsigned s = 0; s < mPages[p].shelves.Size(); s++)
			{
				const FShelf &shelf = mPages[p].shelves[s];
				if (shelf.height >= height && shelf.height < bestheight && shelf.used + w <= mPageSize)
				{
					bestpage = p;
					bestshelf = s;
					bestheight = shelf.height;
				}
			}
		}
		if (bestpage < 0)
		{
			mFull = true;
			return false;
		}
	}

	FShelf &shelf = mPages[bestpage].shelves[bestshelf];
	page = bestpage;
	x = shelf.used;
	y = shelf.y;
	shelf.used += w;
	return true;
}

//==========================================================================
//
//
//
//==========================================================================

// Some mods have explosions and flares larger than MAX_IMAGE, and hundreds of them at once. They may
// only use a part of the space, so that there's always as much for everything else as without them.
bool FSpriteAtlas::MayAddBig(int w, int h) const
{
	return gl.max_texturesize >= 2 * PAGE_SIZE && w <= MAX_BIG_IMAGE && h <= MAX_BIG_IMAGE &&
		mBigArea + (double)w * h <= (double)PAGE_SIZE * PAGE_SIZE * BIG_IMAGE_PAGES * 0.75;
}

int FSpriteAtlas::Add(FGLTexture *tex, int translation)
{
	FSpriteAtlasEntry entry = { 0, 0, 0, 0, -1, 0, 0, 0, 0, };

	// Don't create the image if it's too large anyway.
	const int expand = tex->bExpand ? 2 : 0;
	const int tw = tex->tex->GetWidth() + expand, th = tex->tex->GetHeight() + expand;
	if (((tw <= MAX_IMAGE && th <= MAX_IMAGE) || MayAddBig(tw, th)) && !mFull)
	{
		int w = 0, h = 0;
		unsigned char *buffer = CreateBuffer(tex, translation, w, h);
		int page, x, y;

		// With upsampling it's larger than above.
		const bool big = w > MAX_IMAGE || h > MAX_IMAGE;
		if (big && MayAddBig(w, h)) mBigArea += (double)w * h;
		else if (big) w = 0;

		if (buffer != NULL && w > 0 && h > 0 &&
			FHardwareTexture::GetTexDimension(w) == w && FHardwareTexture::GetTexDimension(h) == h &&
			Allocate(w + 2 * BORDER, h + 2 * BORDER, page, x, y))
		{
			x += BORDER;
			y += BORDER;
			Upload(mPages[page].texture, x, y, buffer, w, h);
			entry.page = page;
			entry.x = x;
			entry.y = y;
			entry.w = w;
			entry.h = h;
			entry.u0 = x / (float)mPageSize;
			entry.v0 = y / (float)mPageSize;
			entry.su = w / (float)mPageSize;
			entry.sv = h / (float)mPageSize;
		}
		delete[] buffer;
	}
	return mEntries.Push(entry);
}

//==========================================================================
//
// Gets the image's place in the atlas and puts it there if it isn't yet.
// Returns false if it can't be in the atlas.
//
//==========================================================================

bool FSpriteAtlas::Get(FGLTexture *tex, int translation, FSpriteAtlasEntry &entry)
{
	if (mResetPending) Reset();

	int index;
	if (translation == 0)
	{
		if (tex->mAtlasGen != mGeneration)
		{
			tex->mAtlasIndex = Add(tex, 0);
			tex->mAtlasGen = mGeneration;
		}
		index = tex->mAtlasIndex;
	}
	else
	{
		FKey key = { tex, translation };
		auto it = mTranslated.find(key);
		if (it != mTranslated.end())
		{
			index = it->second;
		}
		else
		{
			index = Add(tex, translation);
			mTranslated[key] = index;
			tex->mAtlasTransGen = mGeneration;
		}
	}
	entry = mEntries[index];
	return entry.page >= 0;
}

bool FSpriteAtlas::Find(const FGLTexture *tex, int translation, bool bright, FSpriteAtlasEntry &entry) const
{
	if (mResetPending) return false;

	int index;
	if (translation == 0)
	{
		if (tex->mAtlasGen != mGeneration) return false;
		index = tex->mAtlasIndex;
	}
	else
	{
		FKey key = { const_cast<FGLTexture *>(tex), translation };
		auto it = mTranslated.find(key);
		if (it == mTranslated.end()) return false;
		index = it->second;
	}
	entry = mEntries[index];
	return entry.page >= 0 && (!bright || entry.bright > 0);
}

bool FSpriteAtlas::IsOut(const FGLTexture *tex, int translation, bool bright) const
{
	if (mResetPending) return false;

	int index;
	if (translation == 0)
	{
		if (tex->mAtlasGen != mGeneration) return false;
		index = tex->mAtlasIndex;
	}
	else
	{
		FKey key = { const_cast<FGLTexture *>(tex), translation };
		auto it = mTranslated.find(key);
		if (it == mTranslated.end()) return false;
		index = it->second;
	}
	return mEntries[index].page < 0 || (bright && mEntries[index].bright < 0);
}

//==========================================================================
//
// All corners of a sprite get the same texture coordinates in the middle of
// this spot, so the texture has the same color as no texture.
//
//==========================================================================

void FSpriteAtlas::MakeWhite()
{
	if (mResetPending) Reset();
	if (mWhiteGen == mGeneration) return;
	mWhiteGen = mGeneration;
	mWhite.page = -1;

	enum { SIZE = 4 };
	int page, x, y;
	if (!IsEnabled() || !Allocate(SIZE + 2 * BORDER, SIZE + 2 * BORDER, page, x, y)) return;

	unsigned char buffer[SIZE * SIZE * 4];
	memset(buffer, 255, sizeof(buffer));
	x += BORDER;
	y += BORDER;
	Upload(mPages[page].texture, x, y, buffer, SIZE, SIZE);
	mWhite.page = page;
	mWhite.x = x;
	mWhite.y = y;
	mWhite.w = mWhite.h = SIZE;
	mWhite.bright = -1;
	mWhite.u0 = (x + SIZE / 2) / (float)mPageSize;
	mWhite.v0 = (y + SIZE / 2) / (float)mPageSize;
	mWhite.su = mWhite.sv = 0;
}

bool FSpriteAtlas::FindWhite(FSpriteAtlasEntry &entry) const
{
	if (mResetPending || mWhiteGen != mGeneration || mWhite.page < 0) return false;
	entry = mWhite;
	return true;
}

//==========================================================================
//
// The same, but also puts the brightmap at the same place in the page's
// brightmap layer.
//
//==========================================================================

bool FSpriteAtlas::GetBright(FGLTexture *tex, int translation, FGLTexture *brightmap, FSpriteAtlasEntry &entry)
{
	if (!Get(tex, translation, entry)) return false;
	if (entry.bright != 0) return entry.bright > 0;

	const int index = translation == 0 ? tex->mAtlasIndex : mTranslated[FKey{ tex, translation }];
	FSpriteAtlasEntry &e = mEntries[index];
	e.bright = -1;
	if (brightmap != NULL)
	{
		int w = 0, h = 0;
		unsigned char *buffer = CreateBuffer(brightmap, 0, w, h);
		if (buffer != NULL && w == e.w && h == e.h)
		{
			FPage &page = mPages[e.page];
			if (page.brighttexture == 0) page.brighttexture = CreatePageTexture();
			Upload(page.brighttexture, e.x, e.y, buffer, w, h);
			e.bright = 1;
		}
		delete[] buffer;
	}
	entry = e;
	return e.bright > 0;
}

//==========================================================================
//
//
//
//==========================================================================

bool FSpriteAtlas::Find(FGLTexture *tex, int translation, FSpriteAtlasEntry &entry) const
{
	if (mResetPending) return false;
	int index;
	if (translation == 0)
	{
		if (tex->mAtlasGen != mGeneration) return false;
		index = tex->mAtlasIndex;
	}
	else
	{
		auto it = mTranslated.find(FKey{ tex, translation });
		if (it == mTranslated.end()) return false;
		index = it->second;
	}
	entry = mEntries[index];
	return entry.page >= 0;
}

void FSpriteAtlas::Bind(int page, bool bright)
{
	FHardwareTexture::BindRaw(0, mPages[page].texture);
	if (bright) FHardwareTexture::BindRaw(1, mPages[page].brighttexture);
}

//==========================================================================
//
//
//
//==========================================================================

CCMD(gl_spriteatlas_info)
{
	Printf("Sprite atlas: %s, %d pages of %d x %d, %d images%s\n", FSpriteAtlas::IsEnabled() ? "on" : "off",
		gl_SpriteAtlas.NumPages(), gl_SpriteAtlas.PageSize(), gl_SpriteAtlas.PageSize(), gl_SpriteAtlas.NumImages(), gl_SpriteAtlas.IsFull() ? ", full" : "");
}
