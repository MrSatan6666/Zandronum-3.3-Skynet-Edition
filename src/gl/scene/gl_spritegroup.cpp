/*
** gl_spritegroup.cpp
** Reorders translucent sprites to reduce the number of draw calls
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

#include <math.h>
#include "gl/system/gl_system.h"
#include "r_state.h"
#include "gl/renderer/gl_renderer.h"
#include "gl/scene/gl_drawinfo.h"
#include "gl/scene/gl_spritegroup.h"
#include "gl/shaders/gl_shader.h"
#include "gl/textures/gl_material.h"

//==========================================================================
//
// atan2f and atanf from the C library took more time than everything else
// in here. This approximation is off by less than 0.000002 radians, which is
// far below the EPSILON that's added to the ranges in GetCells.
//
//==========================================================================

static inline float FastAtan2(float y, float x)
{
	const float PI_F = 3.14159265f;
	const float ax = fabsf(x), ay = fabsf(y);
	const float mx = ax > ay ? ax : ay;
	const float mn = ax > ay ? ay : ax;
	if (mx == 0.f) return 0.f;
	const float z = mn / mx;
	const float z2 = z * z;
	float a = z * (0.99997726f + z2 * (-0.33262347f + z2 * (0.19354346f + z2 * (-0.11643287f + z2 * (0.05265332f + z2 * (-0.01172120f))))));
	if (ay > ax) a = PI_F * 0.5f - a;
	if (x < 0.f) a = PI_F - a;
	if (y < 0.f) a = -a;
	return a;
}

static inline float FastAtan(float x)
{
	return FastAtan2(x, 1.f);
}

//==========================================================================
//
// Gets all cells that can be touched by this sprite. Returns false if it
// has to be assumed that this can be all of them.
//
//==========================================================================

bool FSpriteGrouper::GetCells(const GLSprite *sprite, FCellRange &range)
{
	const float camx = GLRenderer->mCameraPos.X;
	const float camy = GLRenderer->mCameraPos.Y;
	const float camz = GLRenderer->mCameraPos.Z;
	const float PI_F = 3.14159265f;

	float angle, anglesize;		// horizontal range
	float bottom, top;			// vertical range

	if (sprite->UsesXYBillboard())
	{
		// This gets rotated around its center so use the bounding sphere.
		const float dx = (sprite->x1 + sprite->x2) * 0.5f - camx;
		const float dy = (sprite->y1 + sprite->y2) * 0.5f - camy;
		const float dz = (sprite->z1 + sprite->z2) * 0.5f - camz;
		const float sx = sprite->x2 - sprite->x1;
		const float sy = sprite->y2 - sprite->y1;
		const float sz = sprite->z2 - sprite->z1;
		const float radius = sqrtf(sx*sx + sy*sy + sz*sz) * 0.5f;
		const float dist = sqrtf(dx*dx + dy*dy);

		if (dist < radius * 1.5f + 1.f) return false;

		const float size = asinf(radius / dist);
		const float center = FastAtan(dz / dist);
		angle = FastAtan2(dy, dx) - size;
		anglesize = size * 2;
		bottom = center - size;
		top = center + size;
	}
	else
	{
		// This is always a vertical rectangle
		const float dx1 = sprite->x1 - camx, dy1 = sprite->y1 - camy;
		const float dx2 = sprite->x2 - camx, dy2 = sprite->y2 - camy;
		const float sx = dx2 - dx1, sy = dy2 - dy1;
		const float length = sx*sx + sy*sy;
		const float frac = length > 0.f ? clamp(-(dx1*sx + dy1*sy) / length, 0.f, 1.f) : 0.f;
		const float nx = dx1 + frac * sx, ny = dy1 + frac * sy;
		const float mindist = sqrtf(nx*nx + ny*ny);
		const float maxdist = sqrtf(MAX(dx1*dx1 + dy1*dy1, dx2*dx2 + dy2*dy2));
		const float ztop = MAX(sprite->z1, sprite->z2) - camz;
		const float zbottom = MIN(sprite->z1, sprite->z2) - camz;

		if (mindist < 1.f) return false;

		angle = FastAtan2(dy1, dx1);
		anglesize = FastAtan2(dy2, dx2) - angle;
		if (anglesize > PI_F) anglesize -= 2 * PI_F;
		else if (anglesize < -PI_F) anglesize += 2 * PI_F;
		if (anglesize < 0)
		{
			angle += anglesize;
			anglesize = -anglesize;
		}
		top = FastAtan(ztop / (ztop > 0 ? mindist : maxdist));
		bottom = FastAtan(zbottom / (zbottom < 0 ? mindist : maxdist));
	}

	// Make it a little larger so that rounding errors don't matter.
	const float EPSILON = 0.0005f;
	const float columnscale = COLUMNS / (2 * PI_F);
	const float rowscale = ROWS / PI_F;
	const int firstcolumn = int((angle - EPSILON + 4 * PI_F) * columnscale);
	const int lastcolumn = int((angle + anglesize + EPSILON + 4 * PI_F) * columnscale);

	range.column = firstcolumn & (COLUMNS - 1);
	range.numcolumns = lastcolumn - firstcolumn + 1;
	range.row = clamp(int((bottom - EPSILON + PI_F / 2) * rowscale), 0, ROWS - 1);
	range.numrows = clamp(int((top + EPSILON + PI_F / 2) * rowscale), 0, ROWS - 1) - range.row + 1;
	return range.numcolumns <= COLUMNS && range.numcolumns * range.numrows <= MAX_CELLS;
}

//==========================================================================
//
// Checks if two sprites most likely can be drawn together. There's no harm
// if this is wrong, it'd just be slower.
//
//==========================================================================

bool FSpriteGrouper::IsCompatible(const GLSprite *a, const void *atex, int astyle, const GLSprite *b, const void *btex, int bstyle)
{
	if (astyle >= 0 || bstyle >= 0)
	{
		// Premultiplied sprites only need the same texture mode, the rest is in the vertices.
		return atex == btex && astyle == bstyle &&
			(a->translation == b->translation || atex != a->gltexture) &&
			a->OverrideShader == b->OverrideShader &&
			a->Colormap.colormap == b->Colormap.colormap &&
			a->Colormap.FadeColor == b->Colormap.FadeColor;
	}
	return atex == btex &&
		(a->translation == b->translation || atex != a->gltexture) &&
		a->RenderStyle.AsDWORD == b->RenderStyle.AsDWORD &&
		a->trans == b->trans &&
		a->fullbright == b->fullbright &&
		a->hw_styleflags == b->hw_styleflags &&
		a->OverrideShader == b->OverrideShader &&
		a->Colormap.colormap == b->Colormap.colormap &&
		a->Colormap.FadeColor == b->Colormap.FadeColor;
}

unsigned int FSpriteGrouper::GetHash(const GLSprite *sprite, const void *texture)
{
	const size_t tex = (size_t)texture;
	const int translation = texture == sprite->gltexture ? sprite->translation : 0;
	return (unsigned int)((tex >> 4) ^ (tex >> 12) ^ (tex * 31) ^ translation) & (HASH_SIZE - 1);
}

//==========================================================================
//
// Sprites in the same sprite atlas page can be drawn together, even with
// different frames and translations. The pages are numbered from 1 here,
// which can't be the address of a material.
//
//==========================================================================

const void *FSpriteGrouper::GetTexture(const GLSprite *sprite, int style)
{
	if (sprite->gltexture != NULL)
	{
		const int page = sprite->gltexture->GetSpriteAtlasPage(sprite->Colormap.colormap, sprite->translation);
		const bool bright = sprite->gltexture->tex->gl_info.Brightmap != NULL && (style < 0 || !gl_SpritesShareBrightmap());
		if (page >= 0) return (const void *)(size_t)(page * 2 + 1 + bright);
	}
	return sprite->gltexture;
}

//==========================================================================
//
// Each sprite is added to the last group that's compatible with it, unless
// a later group already contains something that it might overlap with. If
// that's the case the sprite has to start a new group.
//
//==========================================================================

void FSpriteGrouper::Reorder(TArray<int> &items, const TArray<GLSprite> &sprites)
{
	if (items.Size() < MIN_SPRITES) return;

	// When most sprites already are in the same atlas page the work below
	// takes longer than the few draw calls it could save.
	mTextures.Resize(items.Size());
	mStyles.Resize(items.Size());
	int breaks = 0;
	memset(mKnown, 0, sizeof(mKnown));
	for (unsigned int i = 0; i < items.Size(); i++)
	{
		if (i + 6 < items.Size()) sprites[items[i + 6]].Prefetch();
		const GLSprite &sprite = sprites[items[i]];
		mStyles[i] = sprite.PremultipliedTextureMode();

		const size_t hash = ((size_t)sprite.gltexture >> 4) + sprite.translation;
		FKnownTexture &known = mKnown[(hash ^ (hash >> 9)) % KNOWN_TEXTURES];
		if (sprite.gltexture == NULL || known.material != sprite.gltexture || known.translation != sprite.translation ||
			known.colormap != sprite.Colormap.colormap || known.premultiplied != (mStyles[i] >= 0))
		{
			const FKnownTexture found = { sprite.gltexture, sprite.translation, sprite.Colormap.colormap, mStyles[i] >= 0, GetTexture(&sprite, mStyles[i]) };
			known = found;
		}
		mTextures[i] = known.texture;
		if (i > 0 && !IsCompatible(&sprites[items[i - 1]], mTextures[i - 1], mStyles[i - 1], &sprites[items[i]], mTextures[i], mStyles[i])) breaks++;
	}
	if (breaks * MIN_RUN < (int)items.Size()) return;

	mGroups.Clear();
	mNextItem.Resize(items.Size());
	memset(mHash, -1, sizeof(mHash));
	if (mCellBase > 0x40000000 - (int)items.Size() - 1)
	{
		// The first call or the values are about to overflow.
		memset(mCells, 0, sizeof(mCells));
		mCellBase = 1;
	}

	int everywhere = -1;	// The last group with a sprite that covers everything

	for (unsigned int i = 0; i < items.Size(); i++)
	{
		const GLSprite *sprite = &sprites[items[i]];
		FCellRange range;
		const bool valid = GetCells(sprite, range);

		// Everything that's behind this sprite is in this group or in an earlier one.
		int behind = everywhere;
		if (!valid)
		{
			behind = (int)mGroups.Size() - 1;
		}
		else
		{
			for (int y = range.row; y < range.row + range.numrows; y++)
			{
				for (int x = 0; x < range.numcolumns; x++)
				{
					const int group = mCells[y][(range.column + x) & (COLUMNS - 1)] - mCellBase;
					if (group > behind) behind = group;
				}
			}
		}

		const void *texture = mTextures[i];
		const int style = mStyles[i];
		const unsigned int hash = GetHash(sprite, texture);
		int group = mHash[hash];
		while (group >= behind && group >= 0 && !IsCompatible(mGroups[group].sprite, mGroups[group].texture, mGroups[group].style, sprite, texture, style))
		{
			group = mGroups[group].hashnext;
		}

		mNextItem[i] = -1;
		if (group >= 0 && group >= behind)
		{
			mNextItem[mGroups[group].lastitem] = i;
			mGroups[group].lastitem = i;
		}
		else
		{
			FGroup newgroup = { sprite, texture, style, (int)i, (int)i, mHash[hash] };
			group = mHash[hash] = mGroups.Push(newgroup);
		}

		if (!valid)
		{
			everywhere = MAX(everywhere, group);
		}
		else
		{
			// This group can't be earlier than any other one in here.
			for (int y = range.row; y < range.row + range.numrows; y++)
			{
				for (int x = 0; x < range.numcolumns; x++)
				{
					mCells[y][(range.column + x) & (COLUMNS - 1)] = group + mCellBase;
				}
			}
		}
	}

	// Everything in mCells is now below the base for the next call.
	mCellBase += mGroups.Size();

	mResult.Clear();
	for (unsigned int i = 0; i < mGroups.Size(); i++)
	{
		for (int item = mGroups[i].firstitem; item >= 0; item = mNextItem[item])
		{
			mResult.Push(items[item]);
		}
	}
	items = mResult;
}
