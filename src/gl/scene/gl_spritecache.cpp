/*
** gl_spritecache.cpp
** Keeps finished sprites from one frame to the next
**
**/

#include "gl/system/gl_system.h"
#include "c_cvars.h"
#include "r_state.h"
#include "r_drawworld.h"
#include "r_utility.h"
#include "g_level.h"
#include "d_player.h"
#include "c_console.h"
#include "gl/system/gl_cvars.h"
#include "gl/renderer/gl_renderer.h"
#include "gl/renderer/gl_lightdata.h"
#include "gl/renderer/gl_renderstate.h"
#include "gl/data/gl_data.h"
#include "gl/dynlights/gl_dynlight.h"
#include "gl/scene/gl_drawinfo.h"
#include "gl/scene/gl_portal.h"
#include "gl/scene/gl_spritecache.h"
#include "gl/scene/gl_spritegroup.h"
#include "gl/textures/gl_material.h"
#include "gl/textures/gl_spriteatlas.h"
#include "gl/utility/gl_clock.h"
#include "gl/renderer/gl_pipelinestate.h"
#include "gl/vulkan/vk_renderer.h"
#include "prefetch.h"

CVAR(Bool, gl_spritecache, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)

bool gl_ManySpriteHelpers();

FSpriteCache gl_SpriteCache;

FSpriteCache::FSpriteCache()
{
	mSerial = 1;
	mView = mDrawSerial = 0;
	mActive = mOnCard = mAtlasMoved = false;
	mAtlasGeneration = 0;
	mCardRecords = mCardOthers = NULL;
	mCardUsed = mCardSize = mNumCardOthers = mNumCardSprites = mRunStart = mCardState = 0;
}

//==========================================================================

void FSpriteCache::BeginView(bool active)
{
	struct FKey
	{
		unsigned lights, cvars;
		int atlas, extralight, fixedcolormap;
		AActor *viewactor;
		sector_t *sectors;

		bool operator== (const FKey &o) const
		{
			return lights == o.lights && cvars == o.cvars && atlas == o.atlas && extralight == o.extralight &&
				fixedcolormap == o.fixedcolormap && viewactor == o.viewactor && sectors == o.sectors;
		}
	};
	static FKey last;

	mView++;
	mActive = active && gl_spritecache && !gl_ManySpriteHelpers() && glset.lightmode != 8;
	if (!mActive) return;

	const FKey key = { gl_SpriteLightFrame(), FBaseCVar::ChangeCount, gl_SpriteAtlas.Generation(), getExtraLight(), gl_fixedcolormap, GLRenderer->mViewActor, rsectors };
	if (key == last && mSectors.Size() == (unsigned)numsectors) return;
	last = key;
	mAtlasGeneration = key.atlas;
	if (++mSerial == 0) mSerial = 1;
	if (mSectors.Size() != (unsigned)numsectors)
	{
		mSectors.Resize(numsectors);
		memset(&mSectors[0], 0, numsectors * sizeof(FSectorEntries));
	}
	mEntries.Clear();
	mRecordEntries.Clear();
	mRecords.Clear();
	mCardSize = 0;
	mSprites.Clear();
	mClasses.Clear();
}

//==========================================================================

int FSpriteCache::GetClass(const GLSprite *sprite, int mode)
{
	// [Karto] On a page with brightmaps, images without one are drawn by the same shader.
	const int page = mode >= 0 && gl_RenderState.CanShareBrightmapShader() ? sprite->gltexture->GetSpriteAtlasPage(sprite->Colormap.colormap, sprite->translation) : -1;
	const void *texture = page >= 0 && gl_SpriteAtlas.HasBright(page) ? (const void *)(size_t)(page * 2 + 2) : FSpriteGrouper::GetTexture(sprite);
	const FRenderClass wanted = { texture, mode, sprite->OverrideShader, sprite->Colormap.colormap, sprite->Colormap.FadeColor, 0, 0 };
	for (unsigned i = 0; i < mClasses.Size(); i++)
	{
		const FRenderClass &c = mClasses[i];
		if (c.texture == wanted.texture && c.mode == wanted.mode && c.shader == wanted.shader && c.colormap == wanted.colormap && c.fade == wanted.fade) return i;
	}
	return mClasses.Push(wanted);
}

void FSpriteCache::ClassIsSet(int renderclass)
{
	mClasses[renderclass].drawserial = mDrawSerial;
	mClasses[renderclass].flushcount = State();
}

//==========================================================================

static void SetDirection(float (&dir)[2], angle_t angle)
{
	dir[0] = FIXED2FLOAT(finecosine[angle >> ANGLETOFINESHIFT]);
	dir[1] = FIXED2FLOAT(finesine[angle >> ANGLETOFINESHIFT]);
}

void FSpriteCache::Store(const GLSprite *sprite, int renderclass, float ul, float ur, float vt, float vb)
{
	AActor *thing = sprite->actor;
	if (!mActive || thing->SpriteRecord.serial == mSerial) return;

	FEntry entry;
	entry.thing = thing;
	entry.record = mRecords.Size();
	entry.mapsection = thing->subsector->mapsection;
	entry.x = thing->x;
	entry.y = thing->y;
	entry.prevx = thing->PrevX;
	entry.prevy = thing->PrevY;
	entry.dx = thing->x - thing->PrevX;
	entry.dy = thing->y - thing->PrevY;
	entry.first[0] = entry.first[1] = entry.last[0] = entry.last[1] = 0;

	// [Karto] Must find the same rotation as gl_GetSpriteFrame.
	int spritenum = thing->sprite;
	fixed_t scalex, scaley;
	if (thing->player != NULL) P_CheckPlayerSprite(thing, spritenum, scalex, scaley);
	const spriteframe_t *frame = &SpriteFrames[sprites[spritenum].spriteframes + thing->frame];
	angle_t offset = (angle_t)(ANGLE_45/2)*9 - thing->angle;
	if (frame->Texture[0] != frame->Texture[1]) offset -= (angle_t)(ANGLE_180/16);
	const int rot = (sprite->viewangle + offset) >> 28;
	int before = 0, after = 0;
	#define SAME(r) (frame->Texture[(r) & 15] == frame->Texture[rot] && !(frame->Flip & (1 << ((r) & 15))) == !(frame->Flip & (1 << rot)))
	while (after < 16 && SAME(rot + after + 1)) after++;
	if (after < 16)
	{
		while (before + after < 5 && SAME(rot - before - 1)) before++;
		if (after > 5) after = 5;
		// [Karto] R_PointToAngle isn't exact, so what's close to the end goes the normal way.
		const angle_t margin = ANGLE_1 / 5;
		SetDirection(entry.first, ((angle_t)(rot - before) << 28) - offset + margin);
		SetDirection(entry.last, ((angle_t)(rot + after + 1) << 28) - offset - margin);
	}
	#undef SAME

	const FSpriteRecord record = { sprite->leftfac, sprite->rightfac, sprite->z1, sprite->z2, ul, ur, vt, vb, gl_Batch.CurrentAttributes(), renderclass };
	mRecords.Push(record);
	mRecordEntries.Push(entry);
	mSprites.Push(*sprite);
	thing->SpriteRecord.serial = mSerial;
	thing->SpriteRecord.index = entry.record;
}

//==========================================================================

// [Karto] Walking a list of thousands of things waits for memory at each step. With them listed, it can be asked for ahead.
void FSpriteCache::ListThings(sector_t *sector, AActor **things, unsigned count)
{
	if (!mActive || sector != &rsectors[sector->sectornum]) return;
	FSectorEntries &se = mSectors[sector->sectornum];
	if (se.serial != mSerial || se.made || se.listed) return;
	se.start = mEntries.Reserve(count);
	se.count = count;
	se.listed = true;
	for (unsigned i = 0; i < count; i++) mEntries[se.start + i].thing = things[i];
}

void FSpriteCache::MakeEntries(FSectorEntries &se, sector_t *sector)
{
	se.made = true;
	if (se.listed)
	{
		const unsigned AHEAD = 12;
		FEntry *entries = &mEntries[se.start];
		unsigned used = 0;
		for (unsigned i = 0; i < se.count; i++)
		{
			if (i + AHEAD < se.count)
			{
				PREFETCH_MEMORY(&entries[i + AHEAD].thing->SpriteRecord);
				PREFETCH_MEMORY(&entries[i + AHEAD].thing->sprite);
			}
			AActor *thing = entries[i].thing;
			if (thing->sprite == 0) continue;
			if (thing->SpriteRecord.serial == mSerial) entries[used++] = mRecordEntries[thing->SpriteRecord.index];
			else
			{
				FEntry entry = { thing, -1 };
				entries[used++] = entry;
			}
		}
		se.count = used;
		return;
	}
	se.start = mEntries.Size();
	for (AActor *thing = sector->thinglist; thing; thing = thing->snext)
	{
		if (thing->snext != NULL) PREFETCH_MEMORY(&thing->snext->SpriteRecord);
		if (thing->sprite == 0) continue;
		if (thing->SpriteRecord.serial == mSerial)
		{
			mEntries.Push(mRecordEntries[thing->SpriteRecord.index]);
		}
		else
		{
			FEntry entry = { thing, -1 };
			mEntries.Push(entry);
		}
	}
	se.count = mEntries.Size() - se.start;
}

bool FSpriteCache::AddSector(sector_t *sector, TArray<FSpritePick> &picks)
{
	if (!mActive || GLRenderer->mCurrentPortal != NULL || sector != &rsectors[sector->sectornum]) return false;
	FSectorEntries &se = mSectors[sector->sectornum];
	if (se.serial != mSerial)
	{
		se.serial = mSerial;
		se.view = mView;
		se.made = se.listed = false;
		return false;
	}
	if (se.view == mView) return false;
	if (!se.made) MakeEntries(se, sector);

	mViewVector[0] = GLRenderer->mViewVector.X;
	mViewVector[1] = GLRenderer->mViewVector.Y;
	const fixed_t frac = C_ShouldForceInterpolation() ? FRACUNIT : r_TicFrac;
	const float NEARBY = 128.f * FRACUNIT;
	const unsigned end = se.start + se.count;
	for (unsigned i = se.start; i < end; i++)
	{
		const FEntry &entry = mEntries[i];
		if (entry.record >= 0)
		{
			if (!(currentmapsection[entry.mapsection >> 3] & (1 << (entry.mapsection & 7)))) continue;
			const fixed_t x = entry.prevx + FixedMul(frac, entry.dx);
			const fixed_t y = entry.prevy + FixedMul(frac, entry.dy);
			const float dx = (float)((SQWORD)x - viewx), dy = (float)((SQWORD)y - viewy);
			if (fabsf(dx) + fabsf(dy) > NEARBY && entry.first[0] * dy - entry.first[1] * dx >= 0.f && dx * entry.last[1] - dy * entry.last[0] >= 0.f)
			{
				const FSpritePick pick = { DMulScale20(entry.x - viewx, viewtancos, entry.y - viewy, viewtansin), GLRenderer->gl_spriteindex++,
					entry.record, FIXED2FLOAT(x), FIXED2FLOAT(y) };
				picks.Push(pick);
				rendered_sprites++;
				continue;
			}
		}
		GLRenderer->ProcessSprite(entry.thing, sector);
	}
	return true;
}

//==========================================================================

void FSpriteCache::GetSprite(const FSpritePick &pick, GLSprite &sprite) const
{
	const FSpriteRecord &r = mRecords[pick.record];
	sprite = mSprites[pick.record];
	sprite.x = pick.x;
	sprite.y = pick.y;
	sprite.x1 = pick.x - mViewVector[1] * r.leftfac;
	sprite.x2 = pick.x - mViewVector[1] * r.rightfac;
	sprite.y1 = pick.y + mViewVector[0] * r.leftfac;
	sprite.y2 = pick.y + mViewVector[0] * r.rightfac;
	sprite.depth = pick.depth;
	sprite.index = pick.index;
	sprite.cacheable = false;
}

void FSpriteCache::BeginDraw(unsigned maxpicks, unsigned maxothers)
{
	mDrawSerial++;
	mAtlasMoved = gl_SpriteAtlas.Generation() != mAtlasGeneration;
	mOnCard = gl.vulkan && maxpicks > 0 && gl_State.mBits < STB_CLIPPLANE0;
	mNumCardSprites = mRunStart = mNumCardOthers = 0;
	if (!mOnCard) return;

	const unsigned size = mRecords.Size();
	if (size > mCardSize || !vk->SpriteRecordsFit(maxothers * sizeof(FSpriteRecord)))
	{
		// [Karto] A draw can only use one buffer.
		mCardSize = MAX(size * 2, 1024u);
		mCardUsed = 0;
		mCardRecords = (FSpriteRecord *)vk->NewSpriteRecords((mCardSize + maxothers) * sizeof(FSpriteRecord), mCardBase);
		mCardOthers = mCardRecords + mCardSize;
		mCardOtherBase = mCardBase + mCardSize * int(sizeof(FSpriteRecord) / 16);
	}
	else mCardOthers = (FSpriteRecord *)vk->NewSpriteRecords(maxothers * sizeof(FSpriteRecord), mCardOtherBase);
	if (size > mCardUsed) memcpy(mCardRecords + mCardUsed, &mRecords[mCardUsed], (size - mCardUsed) * sizeof(FSpriteRecord));
	mCardUsed = size;
	mCardSprites = vk->NewSprites(maxpicks + maxothers);
	vk->mParams.viewvector[0] = mViewVector[0];
	vk->mParams.viewvector[1] = mViewVector[1];
	UpdateState();
}

// [Karto] Must be called before anything else is drawn.
void FSpriteCache::EndRun()
{
	if (mNumCardSprites > mRunStart)
	{
		vk->DrawSprites(mRunStart, mNumCardSprites - mRunStart);
		batch_drawcalls++;
	}
	mRunStart = mNumCardSprites;
}

void FSpriteCache::EndDraw()
{
	EndRun();
	mDrawSerial++;
	mOnCard = false;
}

void FSpriteCache::UpdateState()
{
	if (mOnCard) mCardState = vk->DrawState();
}

void FSpriteCache::DrawNormally(GLSprite &sprite)
{
	EndRun();
	sprite.Draw(GLPASS_TRANSLUCENT);
	// [Karto] The records have the places from before.
	if (gl_SpriteAtlas.Generation() != mAtlasGeneration) mAtlasMoved = true;
	if (!mOnCard) return;
	gl_Batch.Flush();
	UpdateState();
}

void FSpriteCache::AddToCard(float x, float y, int record)
{
	FVkSprite &sprite = mCardSprites[mNumCardSprites++];
	sprite.x = x;
	sprite.y = y;
	sprite.record = record;
}

// [Karto] For sprites that can't be kept, like missiles. In a fight there are too many of them to stop for each.
bool FSpriteCache::DrawOnCard(const GLSprite *sprite, float ul, float ur, float vt, float vb)
{
	if (!mOnCard) return false;
	const FSpriteRecord record = { sprite->leftfac, sprite->rightfac, sprite->z1, sprite->z2, ul, ur, vt, vb, gl_Batch.CurrentAttributes(), 0 };
	mCardOthers[mNumCardOthers] = record;
	AddToCard(sprite->x, sprite->y, mCardOtherBase + mNumCardOthers++ * int(sizeof(FSpriteRecord) / 16));
	return true;
}

void FSpriteCache::Draw(const FSpritePick &pick)
{
	const FSpriteRecord &r = mRecords[pick.record];
	const FRenderClass &c = mClasses[r.renderclass];
	if (mAtlasMoved || c.drawserial != mDrawSerial || c.flushcount != State())
	{
		GLSprite sprite;
		GetSprite(pick, sprite);
		DrawNormally(sprite);
		return;
	}
	if (mOnCard)
	{
		AddToCard(pick.x, pick.y, mCardBase + pick.record * int(sizeof(FSpriteRecord) / 16));
		return;
	}
	const float x1 = pick.x - mViewVector[1] * r.leftfac, x2 = pick.x - mViewVector[1] * r.rightfac;
	const float y1 = pick.y + mViewVector[0] * r.leftfac, y2 = pick.y + mViewVector[0] * r.rightfac;
	const float corners[4][3] = { { x1, r.z1, y1 }, { x2, r.z1, y2 }, { x1, r.z2, y1 }, { x2, r.z2, y2 } };
	gl_Batch.AddQuad(corners, r.ul, r.ur, r.vt, r.vb, r.attributes);
}
