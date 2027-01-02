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
#include "r_drawworld.h"
#include "gl/renderer/gl_renderer.h"
#include "gl/scene/gl_drawinfo.h"
#include "gl/scene/gl_spritegroup.h"
#include "gl/utility/gl_clock.h"
#include "gl/textures/gl_material.h"
#include "gl/textures/gl_spriteatlas.h"
#include "gl/renderer/gl_renderstate.h"
#include "gl/renderer/gl_lightdata.h"
#include "gl/dynlights/gl_dynlight.h"
#include "gl/system/gl_interface.h"
#include "gl/system/gl_cvars.h"
#include "gl/data/gl_data.h"
#include "gl/gl_functions.h"
#include "gl/models/gl_models.h"
#include "g_level.h"
#include "doomstat.h"
#include "prefetch.h"

EXTERN_CVAR(Bool, gl_spritepremultiply)
EXTERN_CVAR(Bool, gl_spritebrightfog)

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

	if (sprite->modelframe != NULL || sprite->UsesXYBillboard())
	{
		// This gets rotated around its center so use the bounding sphere. For models the corners are all the same.
		const float dx = (sprite->x1 + sprite->x2) * 0.5f - camx;
		const float dy = (sprite->y1 + sprite->y2) * 0.5f - camy;
		const float dz = (sprite->z1 + sprite->z2) * 0.5f - camz;
		const float sx = sprite->x2 - sprite->x1;
		const float sy = sprite->y2 - sprite->y1;
		const float sz = sprite->z2 - sprite->z1;
		const float radius = sprite->modelframe != NULL ? gl_GetModelRadius(sprite->modelframe, sprite->actor) : sqrtf(sx*sx + sy*sy + sz*sz) * 0.5f;
		const float dist = sqrtf(dx*dx + dy*dy);

		if (!(dist >= radius * 1.5f + 1.f)) return false;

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
	if (a->modelframe != NULL || b->modelframe != NULL)
	{
		return atex == btex && a->modelframe != NULL && b->modelframe != NULL && a->RenderStyle.AsDWORD == b->RenderStyle.AsDWORD;
	}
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

const void *FSpriteGrouper::GetTexture(const GLSprite *sprite)
{
	if (sprite->modelframe != NULL) return sprite->modelframe->models[0];
	if (sprite->gltexture != NULL)
	{
		const int page = sprite->gltexture->GetSpriteAtlasPage(sprite->Colormap.colormap, sprite->translation);
		if (page >= 0) return (const void *)(size_t)(page * 2 + 1 + (sprite->gltexture->tex->gl_info.Brightmap != NULL));
	}
	return sprite->gltexture;
}

//==========================================================================
//
// If the sprite's color is just added to the one behind it. The sum is the
// same in any order, even where it's limited to the brightest color.
//
//==========================================================================

bool FSpriteGrouper::IsAdditive(const GLSprite *sprite)
{
	const FRenderStyle &style = sprite->RenderStyle;
	return style.BlendOp == STYLEOP_Add && style.DestAlpha == STYLEALPHA_One && (style.SrcAlpha == STYLEALPHA_Src || style.SrcAlpha == STYLEALPHA_One);
}

//==========================================================================
//
// Each sprite is added to the last group that's compatible with it, unless
// a later group already contains something that it might overlap with. If
// that's the case the sprite has to start a new group.
//
//==========================================================================

bool FSpriteGrouper::Reorder(TArray<int> &items, const TArray<GLSprite> &sprites, const TArray<FSpriteQuadInfo> *infos)
{
	if (items.Size() < MIN_SPRITES) return false;

	// When most sprites already are in the same atlas page the work below
	// takes longer than the few draw calls it could save.
	mTextures.Resize(items.Size());
	mStyles.Resize(items.Size());
	int breaks = 0;
	for (unsigned int i = 0; i < items.Size(); i++)
	{
		if (infos != NULL && (*infos)[i].found)
		{
			mTextures[i] = (*infos)[i].texture;
			mStyles[i] = (*infos)[i].style;
			if (i > 0 && (*infos)[i - 1].found && mStyles[i] >= 0)
			{
				// The same as IsCompatible for two images in the atlas, without getting the sprites
				const FSpriteQuadInfo &a = (*infos)[i - 1], &b = (*infos)[i];
				if (a.texture != b.texture || a.translation != b.translation || a.style != b.style || a.overrideshader != b.overrideshader ||
					a.colormap != b.colormap || a.fadecolor.d != b.fadecolor.d) breaks++;
				continue;
			}
		}
		else
		{
			mTextures[i] = GetTexture(&sprites[items[i]]);
			mStyles[i] = sprites[items[i]].PremultipliedTextureMode();
		}
		if (i > 0 && !IsCompatible(&sprites[items[i - 1]], mTextures[i - 1], mStyles[i - 1], &sprites[items[i]], mTextures[i], mStyles[i])) breaks++;
	}
	if (breaks * MIN_RUN < (int)items.Size()) return false;

	mGroups.Clear();
	mNextItem.Resize(items.Size());
	memset(mHash, -1, sizeof(mHash));
	if (mCellBase > 0x40000000 - (int)items.Size() - 1)
	{
		// The first call or the values are about to overflow.
		memset(mCells, 0, sizeof(mCells));
		mCellBase = 1;
	}

	// The last group with a sprite that covers everything, and the last one with such a sprite
	// that isn't additive. Here and in mCells, [1] is what an additive sprite has to stay behind.
	int everywhere[2] = { -1, -1 };
	int last[2] = { -1, -1 };	// the same for any sprite

	for (unsigned int i = 0; i < items.Size(); i++)
	{
		const GLSprite *sprite = &sprites[items[i]];
		FCellRange range;
		const bool valid = GetCells(sprite, range);
		const int additive = IsAdditive(sprite);

		// Everything that's behind this sprite is in this group or in an earlier one.
		int behind = everywhere[additive];
		if (!valid)
		{
			behind = last[additive];
		}
		else
		{
			for (int y = range.row; y < range.row + range.numrows; y++)
			{
				for (int x = 0; x < range.numcolumns; x++)
				{
					const int group = mCells[y][(range.column + x) & (COLUMNS - 1)][additive] - mCellBase;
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

		last[0] = MAX(last[0], group);
		if (!additive) last[1] = MAX(last[1], group);
		if (!valid)
		{
			everywhere[0] = MAX(everywhere[0], group);
			if (!additive) everywhere[1] = MAX(everywhere[1], group);
		}
		else
		{
			const int value = group + mCellBase;
			for (int y = range.row; y < range.row + range.numrows; y++)
			{
				for (int x = 0; x < range.numcolumns; x++)
				{
					int *cell = mCells[y][(range.column + x) & (COLUMNS - 1)];
					if (cell[0] < value) cell[0] = value;
					if (!additive && cell[1] < value) cell[1] = value;
				}
			}
		}
	}

	// Everything in mCells is now below the base for the next call.
	mCellBase += mGroups.Size();

	mResult.Clear();
	mOrder.Clear();
	for (unsigned int i = 0; i < mGroups.Size(); i++)
	{
		for (int item = mGroups[i].firstitem; item >= 0; item = mNextItem[item])
		{
			mResult.Push(items[item]);
			mOrder.Push(item);
		}
	}
	items = mResult;
	return true;
}

//==========================================================================
//
// FSpriteQuads
//
//==========================================================================

bool FSpriteQuads::Make(const TArray<int> &items, const TArray<GLSprite> &sprites)
{
	OVERRIDE_FOGMODE_IF_NECESSARY

	if (items.Size() < MIN_SPRITES || !gl_Batch.IsActive() || !gl_spritepremultiply || gl.shadermodel != 4 || gl_spritebrightfog ||
		gl_fixedcolormap != CM_DEFAULT || glset.lightmode == 8 || gl_fogmode == 0 || !gl_RenderState.IsBrightmapEnabled()) return false;

	mPremultiply[0] = gl_RenderState.CanPremultiplyShader(0);
	mPremultiply[1] = mPremultiply[2] = false;
	mPremultiply[3] = gl_RenderState.CanPremultiplyShader(3);
	mShareBright = gl_RenderState.CanShareBrightmapShader();
	mFogMode = gl_fogmode;
	mExtraLight = getExtraLight();
	mBase = gl_Batch.GetCurrent();
	mActorLights = gl_light_sprites && gl_lights && GLRenderer->mLightCount;
	mLights = mActorLights || gl_light_particles;
	gl_SpriteAtlas.MakeWhite();
	mGeneration = gl_SpriteAtlas.Generation();
	if (mLights)
	{
		SpriteLight.Clock();
		PrepareLights(sprites);
		SpriteLight.Unclock();
	}

	mInfos.Resize(items.Size());
	mVertices.Resize(items.Size() * 4);
	mItems = &items[0];
	mSprites = &sprites[0];
	SpriteMake.Clock();
	gl_RunParallel(items.Size(), 256, MakeQuadsFunc, this);
	SpriteMake.Unclock();
	return true;
}

// The threads only read the light lists, so they must be made before. Finding out which ones are
// needed means to look at every sprite. Each piece notes the subsectors it finds
// first, or NULL after the last one. If two threads find the same one at the same time it's there
// twice, which doesn't matter.
void FSpriteQuads::PrepareLights(const TArray<GLSprite> &sprites)
{
	if (mSeen.size() != (size_t)numsubsectors || ++mSeenMark == 0)
	{
		std::vector<std::atomic<unsigned> > seen(numsubsectors);
		for (size_t i = 0; i < seen.size(); i++) seen[i].store(0, std::memory_order_relaxed);
		mSeen.swap(seen);
		mSeenMark = 1;
	}
	const unsigned count = sprites.Size();
	mFound.Resize(count);
	mSprites = &sprites[0];
	gl_RunParallel(count, FINDPIECE, FindLightsFunc, this);
	mLightSubs.Clear();
	for (unsigned start = 0; start < count; start += FINDPIECE)
	{
		const unsigned end = MIN<unsigned>(start + FINDPIECE, count);
		for (unsigned i = start; i < end && mFound[i] != NULL; i++) mLightSubs.Push(mFound[i]);
	}
	gl_PrepareSpriteLights(mLightSubs);
}

void FSpriteQuads::FindLights(unsigned from, unsigned to)
{
	// Without threads this gets everything at once.
	for (; from < to; from += FINDPIECE)
	{
		const unsigned end = MIN<unsigned>(from + FINDPIECE, to);
		unsigned found = from;
		const subsector_t *last = NULL;
		// In the order of the list, not of the items, because that's faster.
		for (unsigned i = from; i < end; i++)
		{
			const GLSprite &sprite = mSprites[i];
			if (sprite.lightsub == NULL || sprite.lightsub == last || (sprite.actor != NULL && !mActorLights)) continue;
			last = sprite.lightsub;
			std::atomic<unsigned> &seen = mSeen[last - rsubsectors];
			if (seen.load(std::memory_order_relaxed) == mSeenMark) continue;
			seen.store(mSeenMark, std::memory_order_relaxed);
			mFound[found++] = sprite.lightsub;
		}
		if (found < end) mFound[found] = NULL;
	}
}

void FSpriteQuads::MakeQuads(unsigned from, unsigned to)
{
	for (unsigned i = from; i < to; i++)
	{
		// They are sorted by distance, so they are all over the place in memory.
		if (i + 8 < to)
		{
			const char *next = (const char *)&mSprites[mItems[i + 8]];
			PREFETCH_MEMORY(next);
			PREFETCH_MEMORY(next + 64);
			PREFETCH_MEMORY(next + 128);
			PREFETCH_MEMORY(next + 192);
		}
		MakeQuad(mSprites[mItems[i]], mInfos[i], &mVertices[i * 4]);
	}
}

// This must do the same as GLSprite::Draw for the translucent pass, but it must not change
// anything, because it runs on several threads.
void FSpriteQuads::MakeQuad(const GLSprite &sprite, FSpriteQuadInfo &info, FBatchVertex *vertices) const
{
	info.found = info.valid = false;
	info.why = SPRITEALONE_SPECIAL;
	if (sprite.modelframe != NULL || sprite.Colormap.colormap != CM_DEFAULT) return;
	if (sprite.gltexture == NULL)
	{
		if (sprite.particle == NULL || sprite.actor != NULL) return;
	}
	else if (!sprite.gltexture->IsTransparencyKnown())
	{
		info.why = SPRITEALONE_NEWIMAGE;
		return;
	}

	// Brightmaps are not used with fog.
	const bool blackfade = gl_isBlack(sprite.Colormap.FadeColor);
	const bool brightmap = blackfade && !(level.flags & LEVEL_HASFADETABLE) && sprite.RenderStyle.BlendOp == STYLEOP_Add;

	FSpriteAtlasEntry atlas;
	bool owntexture = false;
	if (sprite.gltexture == NULL)
	{
		if (sprite.RenderStyle.BlendOp != STYLEOP_Add || !mPremultiply[0] || !gl_SpriteAtlas.FindWhite(atlas)) return;
		info.effect = 0;
		info.warptime = 1.f;
	}
	else if (!sprite.gltexture->FindSpriteAtlas(sprite.translation, sprite.OverrideShader, brightmap, atlas, info.effect, info.warptime, owntexture))
	{
		if (!owntexture)
		{
			if (sprite.gltexture->SpriteAtlasUsable(CM_DEFAULT, sprite.OverrideShader)) info.why = SPRITEALONE_NEWIMAGE;
			return;
		}
		// The coordinates in the image are those in its own texture.
		atlas.page = -1;
		atlas.u0 = atlas.v0 = 0;
		atlas.su = atlas.sv = 1;
	}

	info.style = sprite.PremultipliedTextureMode();
	// As in FMaterial::BindSpriteAtlas
	const bool sharedbright = !owntexture && mShareBright && info.style >= 0 && info.effect == 0 && gl_SpriteAtlas.HasBright(atlas.page);
	if (sharedbright) info.effect = 3;
	info.texture = owntexture ? sprite.gltexture : (const void *)(size_t)(atlas.page * 2 + 1 + (info.effect == 3));
	info.translation = owntexture ? sprite.translation : 0;
	info.overrideshader = sprite.OverrideShader;
	info.colormap = sprite.Colormap.colormap;
	info.fadecolor = sprite.Colormap.FadeColor;
	info.found = true;

	if (info.style < 0 || !mPremultiply[info.effect] || (sprite.actor == NULL && sprite.particle == NULL) || sprite.RenderStyle.BlendOp != STYLEOP_Add ||
		(sprite.RenderStyle.Flags & (STYLEF_RedIsAlpha | STYLEF_ColorIsFixed | STYLEF_InvertSource | STYLEF_InvertOverlay | STYLEF_FadeToBlack))) return;

	int tm, sb, db, be;
	gl_GetRenderStyle(sprite.RenderStyle, false, sprite.AllowColorBlending(), &tm, &sb, &db, &be);
	float blendmode;
	if (sb == GL_SRC_ALPHA && db == GL_ONE_MINUS_SRC_ALPHA) blendmode = 0.f;
	else if (sb == GL_SRC_ALPHA && db == GL_ONE) blendmode = 1.f;
	else if (sb == GL_ONE && db == GL_ZERO) blendmode = 2.f;
	else if (sb == GL_SRC_COLOR && db == GL_ONE) blendmode = 3.f;
	else return;

	// Light
	float rgb[3];
	BYTE lightlevel;
	if (sprite.actor != NULL ? mActorLights && !sprite.fullbright : sprite.lightsub != NULL)
	{
		lightlevel = gl_CalcSpriteLight(sprite.actor, sprite.lightx, sprite.lighty, sprite.lightz, sprite.lightsub,
			sprite.lightlevel, mExtraLight, &sprite.Colormap, sprite.ThingColor, rgb);
	}
	else
	{
		lightlevel = sprite.lightlevel;
		gl_SetColor(lightlevel, mExtraLight, &sprite.Colormap, &rgb[0], &rgb[1], &rgb[2], sprite.ThingColor, false);
	}

	// Fog
	FFogSettings fog;
	gl_CalcFog(blackfade ? lightlevel : sprite.foglevel, mExtraLight, &sprite.Colormap, sprite.RenderStyle.DestAlpha == STYLEALPHA_One, fog);

	FBatchVertex vertex = mBase;
	vertex.color[0] = rgb[0];
	vertex.color[1] = rgb[1];
	vertex.color[2] = rgb[2];
	vertex.color[3] = sprite.trans;
	info.nofog = !fog.enabled;
	if (info.nofog)
	{
		info.fogset = 0;
		info.fogcolor = 0;
		vertex.fogparams[0] = 1.f;
		vertex.fogparams[1] = 0.f;
		vertex.fogparams[2] = 0.f;
	}
	else
	{
		const float LOG2E = 1.442692f;	// see FRenderState::ApplyBatched
		info.fogset = (fog.color & 0xffffff) == 0 ? mFogMode : -mFogMode;
		info.fogcolor = fog.color;
		vertex.fogparams[0] = fog.lightfactor;
		vertex.fogparams[1] = fog.lightdist;
		vertex.fogparams[2] = fog.density * (-LOG2E / 64000.f);
	}
	vertex.glowdist[0] = sprite.hw_styleflags == GLSprite::NoAlphaTest ? -1.f : sprite.trans * gl_mask_sprite_threshold;
	vertex.glowdist[1] = sharedbright ? blendmode + 4.f : blendmode;

	// Corners
	float u1 = atlas.u0, u2 = atlas.u0, v1 = atlas.v0, v2 = atlas.v0;
	if (sprite.gltexture != NULL)
	{
		u1 += sprite.ul * atlas.su;
		u2 += sprite.ur * atlas.su;
		v1 += sprite.vt * atlas.sv;
		v2 += sprite.vb * atlas.sv;
	}
	float corners[4][3];
	sprite.GetCorners(sprite.UsesXYBillboard(), corners);
	for (int i = 0; i < 4; i++)
	{
		vertex.x = corners[i][0];
		vertex.z = corners[i][1];
		vertex.y = corners[i][2];
		vertex.u = (i & 1) ? u2 : u1;
		vertex.v = i >= 2 ? v2 : v1;
		vertices[i] = vertex;
	}
	info.page = atlas.page;
	info.bright = info.effect == 3;
	info.valid = true;
}

void FSpriteQuads::Draw(const TArray<int> &items, const TArray<int> *order, TArray<GLSprite> &sprites)
{
	const unsigned count = items.Size();
	unsigned i = 0;

	while (i < count)
	{
		const unsigned firstpos = order != NULL ? (*order)[i] : i;
		if (sprites[items[i]].modelframe != NULL)
		{
			SpriteModel.Clock();
			sprites[items[i]].Draw(GLPASS_TRANSLUCENT);
			if (i + 1 >= count || sprites[items[i + 1]].modelframe == NULL) gl_EndModels();
			SpriteModel.Unclock();
			sprite_models++;
			i++;
			continue;
		}
		SpriteSingle.Clock();
		sprites[items[i]].Draw(GLPASS_TRANSLUCENT);
		SpriteSingle.Unclock();
		sprite_singles++;

		// Everything that has the same state can follow without having to set it again. The last
		// sprite is always drawn the normal way, so that all settings are what they would be.
		const FSpriteQuadInfo &first = mInfos[firstpos];
		if (!first.valid) gl_CountSpriteAlone(first.why, sprites[items[i]].gltexture);
		i++;
		if (i + 1 >= count || !first.valid) continue;
		bool only;
		int fogset;
		PalEntry fogcolor;
		if (gl_SpriteAtlas.Generation() != mGeneration || !gl_Batch.IsLastQuad(&mVertices[firstpos * 4], only) ||
			!gl_RenderState.GetBatchFog(fogset, fogcolor))
		{
			gl_CountSpriteAlone(SPRITEALONE_DIFFERENT, sprites[items[i - 1]].gltexture);
			continue;
		}

		unsigned start = i;
		while (i + 1 < count)
		{
			const FSpriteQuadInfo &info = mInfos[order != NULL ? (*order)[i] : i];
			if (!info.valid || !info.SameState(first) || (!info.nofog && (info.fogset != fogset || info.fogcolor.d != fogcolor.d))) break;
			i++;
		}
		if (start == i) continue;
		sprite_runs++;
		if (order == NULL)
		{
			if (only)
			{
				// Send it together with the others
				gl_Batch.RemoveOnlyQuad();
				start--;
			}
			gl_Batch.AddQuads(&mVertices[start * 4], i - start);
		}
		else
		{
			for (unsigned k = start; k < i; k++) gl_Batch.AddQuads(&mVertices[(*order)[k] * 4], 1);
		}
	}
}
