/*
** gl_levelcache.cpp
** Keeps finished walls, floors and ceilings from one frame to the next
**
**/

#include "gl/system/gl_system.h"
#include "c_cvars.h"
#include "r_state.h"
#include "r_drawworld.h"
#include "r_utility.h"
#include "r_data/r_interpolate.h"
#include "g_level.h"
#include "p_lnspec.h"
#include "gl/system/gl_cvars.h"
#include "gl/renderer/gl_renderer.h"
#include "gl/renderer/gl_lightdata.h"
#include "gl/renderer/gl_batch.h"
#include "gl/data/gl_data.h"
#include "gl/dynlights/gl_dynlight.h"
#include "gl/scene/gl_drawinfo.h"
#include "gl/scene/gl_portal.h"
#include "gl/scene/gl_levelcache.h"
#include "gl/textures/gl_material.h"
#include "gl/utility/gl_clock.h"
#include "gl/utility/gl_templates.h"

CVAR(Bool, gl_levelcache, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
EXTERN_CVAR(Bool, gl_seamless)

FLevelCache gl_LevelCache;

enum { EPOCH_MASK = 0xffff, LIGHTS = 0x10000, SIGNATURE_BITS = 17, MAX_CLASSES = 4096 };

// [Karto] Two threads can make the walls of the same side at the same time if
// two walkers found it, so everything is counted here until they are done.
struct FMakingSide
{
	void *record;
	unsigned long long signature;
	int count, first;
	bool bad;
};
static thread_local FMakingSide Making;

static inline bool IsMoving(TObjPtr<DInterpolation> &interpolation)
{
	return (DInterpolation *)interpolation != NULL;
}

//==========================================================================

struct FHasher
{
	unsigned long long h;

	FHasher(unsigned long long seed) : h(seed) {}
	void Add(unsigned long long v)
	{
		h = (h ^ v) * 0x9E3779B97F4A7C15ULL;
		h ^= h >> 32;
	}
	void Add(int a, int b) { Add((unsigned long long)(unsigned int)a << 32 | (unsigned int)b); }
	void Add(const void *p) { Add((unsigned long long)(size_t)p); }
	void Add(const secplane_t &p)
	{
		Add(p.a, p.b);
		Add(p.c, p.d);
	}
	// [Karto] 0 means that it can't be kept.
	unsigned long long Finish() const
	{
		const unsigned long long result = h >> SIGNATURE_BITS << SIGNATURE_BITS;
		return result != 0 ? result : 1ull << SIGNATURE_BITS;
	}
};

FLevelCache::FLevelCache()
{
	mActive = false;
	mEpoch = 0;
	mSeed = 0;
	mCurrentClass = -1;
	mSectors = NULL;
	mSides = mPlanes = NULL;
	mNumSectors = mNumLines = 0;
	mStaticGeneration = 0;
}

void FLevelCache::Reset()
{
	delete[] mSectors;
	delete[] mSides;
	delete[] mPlanes;
	mNumSectors = numsectors;
	mNumLines = numlines;
	mSectors = new FSignature[numsectors]();
	mSides = new FRecord[numlines * 2]();
	mPlanes = new FRecord[numsectors * 2]();
	for (int i = 0; i < numlines * 2; i++) mSides[i].first = -1;
	for (int i = 0; i < numsectors * 2; i++) mPlanes[i].first = -1;
	mSectorLights.Resize(numsectors);
	memset(&mSectorLights[0], 0, numsectors * sizeof(unsigned int));
	mPieces.Clear();
	mWalls.Clear();
	mFlats.Clear();
	mFreePieces.Clear();
	mClasses.Clear();
	memset(mClassHash, -1, sizeof(mClassHash));
}

void FLevelCache::NextEpoch()
{
	if (++mEpoch <= EPOCH_MASK) return;
	mEpoch = 1;
	for (int i = 0; i < mNumSectors; i++) mSectors[i] = 0;
	for (int i = 0; i < mNumLines * 2; i++) mSides[i].current = 0;
	memset(&mSectorLights[0], 0, mSectorLights.Size() * sizeof(unsigned int));
}

void FLevelCache::BeginView(bool active)
{
	static unsigned int lastlights, lastanimations;

	mActive = active && gl_levelcache && !gl_seamless && glset.lightmode != 8 && numsectors > 0;
	if (!mActive) return;

	if (mStaticGeneration != gl_Batch.StaticGeneration() || mNumSectors != numsectors || mNumLines != numlines || mClasses.Size() > MAX_CLASSES)
	{
		mStaticGeneration = gl_Batch.StaticGeneration();
		Reset();
		NextEpoch();
	}

	FHasher seed(FBaseCVar::ChangeCount);
	seed.Add(getExtraLight(), gl_fixedcolormap);
	seed.Add(level.flags);
	if (seed.h != mSeed || lastlights != gl_SpriteLightFrame() || lastanimations != TexMan.AnimationCount)
	{
		mSeed = seed.h;
		lastlights = gl_SpriteLightFrame();
		lastanimations = TexMan.AnimationCount;
		NextEpoch();
	}
}

//==========================================================================

FLevelCache::QWORDHASH FLevelCache::SectorSignature(sector_t *sector)
{
	FSignature &signature = mSectors[sector->sectornum];
	const QWORDHASH current = signature.load(std::memory_order_relaxed);
	if ((current & EPOCH_MASK) == mEpoch) return current >> SIGNATURE_BITS << SIGNATURE_BITS;

	QWORDHASH result = 0;
	if (sector->e->XFloor.ffloors.Size() == 0 && sector->heightsec == NULL && sector->portals[0] == NULL && sector->portals[1] == NULL &&
		!IsMoving(sector->interpolations[0]) && !IsMoving(sector->interpolations[1]) && !IsMoving(sector->interpolations[2]) && !IsMoving(sector->interpolations[3]))
	{
		FHasher hash(mSeed);
		hash.Add(sector->floorplane);
		hash.Add(sector->ceilingplane);
		hash.Add(sector->ColorMap);
		hash.Add(sector->lightlevel, sector->transdoor);
		for (int i = 0; i < 2; i++)
		{
			const sector_t::splane &plane = sector->planes[i];
			const float reflect = sector->GetReflect(i);
			int reflectbits;
			memcpy(&reflectbits, &reflect, sizeof(int));
			hash.Add(plane.xform.xoffs, sector->GetYOffset(i));
			hash.Add(plane.xform.xscale, plane.xform.yscale);
			hash.Add(sector->GetAngle(i), plane.Flags);
			hash.Add(plane.Light, plane.alpha);
			hash.Add(plane.TexZ, reflectbits);
			hash.Add(plane.Texture.GetIndex());
			hash.Add(TexMan(plane.Texture));
		}
		result = hash.Finish();
	}
	signature.store(result | mEpoch, std::memory_order_relaxed);
	return result;
}

FLevelCache::QWORDHASH FLevelCache::SideSignature(seg_t *seg, int index)
{
	FSignature &signature = mSides[index].current;
	const QWORDHASH current = signature.load(std::memory_order_relaxed);
	if ((current & EPOCH_MASK) == mEpoch) return current >> SIGNATURE_BITS << SIGNATURE_BITS;

	QWORDHASH result = 0;
	side_t *side = seg->sidedef;
	const line_t *line = seg->linedef;
	const QWORDHASH front = SectorSignature(seg->frontsector);
	const QWORDHASH back = seg->backsector != NULL ? SectorSignature(seg->backsector) : 1;
	const bool lights = side->lighthead[0] != NULL || side->lighthead[1] != NULL;
	if (front != 0 && back != 0 && !(lights && !gl_UseShaderLights()) &&
		!IsMoving(side->textures[0].interpolation) && !IsMoving(side->textures[1].interpolation) && !IsMoving(side->textures[2].interpolation))
	{
		// [Karto] Not front as the seed: it can be the same as back and they'd cancel each other out.
		FHasher hash(1);
		hash.Add(front);
		hash.Add(back);
		hash.Add(line->flags & ~ML_MAPPED, line->Alpha);
		hash.Add(line->special, side->Light);
		hash.Add(side->Flags, side->AttachedDecals != NULL);
		for (int i = 0; i < 3; i++)
		{
			const side_t::part &part = side->textures[i];
			hash.Add(part.xoffset, part.yoffset);
			hash.Add(part.xscale, part.yscale);
			hash.Add(part.texture.GetIndex());
			hash.Add(TexMan(part.texture));
		}
		result = hash.Finish();
	}
	signature.store(result | (lights ? LIGHTS : 0) | mEpoch, std::memory_order_relaxed);
	return result;
}

bool FLevelCache::HasLights(int sectornum)
{
	unsigned int &lights = mSectorLights[sectornum];
	if (lights >> 1 != mEpoch)
	{
		const sector_t *sector = &rsectors[sectornum];
		bool found = false;
		for (int i = 0; i < sector->subsectorcount && !found; i++)
		{
			found = sector->subsectors[i]->lighthead[0] != NULL || sector->subsectors[i]->lighthead[1] != NULL;
		}
		lights = mEpoch << 1 | found;
	}
	return lights & 1;
}

//==========================================================================

bool FLevelCache::HasWall(seg_t *seg, int side)
{
	if (!mActive || GLRenderer->mCurrentPortal != NULL) return false;
	const QWORDHASH signature = SideSignature(seg, side);
	return signature != 0 && mSides[side].valid.load(std::memory_order_acquire) == signature;
}

bool FLevelCache::BeginWall(seg_t *seg)
{
	Making.record = NULL;
	if (seg == NULL || !mActive || GLRenderer->mCurrentPortal != NULL) return false;
	const int side = SideIndex(seg);
	const QWORDHASH signature = SideSignature(seg, side);
	if (signature == 0) return false;
	FRecord &record = mSides[side];
	const FMakingSide making = { &record, signature, 0, record.partial == signature ? record.first : -1, false };
	Making = making;
	gl_madeshared = false;
	return true;
}

void FLevelCache::EndWall()
{
	FRecord &record = *(FRecord *)Making.record;
	Making.record = NULL;
	const bool bad = Making.bad || gl_madeshared;
	record.made.store(Making.signature | Making.count << 1 | (bad ? 1 : 0), std::memory_order_relaxed);
	if (bad || Making.count > 0) return;
	record.empty = true;
	record.valid.store(Making.signature, std::memory_order_release);
}

// [Karto] Returns the piece to use instead of the wall, or -1.
int FLevelCache::WallMade(GLWall *wall, int list)
{
	wall->cachenumber = -1;
	if (Making.record == NULL) return -1;
	if (list >= GLDL_FIRSTNOLIGHT && list <= GLDL_LASTNOLIGHT && !(wall->flags & GLWall::GLWF_SKYHACK))
	{
		const int number = Making.count++;
		for (int i = Making.first; i >= 0; i = mPieces[i].next)
		{
			if (mPieces[i].number == number) return i;
		}
		wall->cachenumber = number;
		wall->cachelist = list;
	}
	else Making.bad = true;
	return -1;
}

bool FLevelCache::AddWall(seg_t *seg, int side)
{
	if (!HasWall(seg, side)) return false;
	const FRecord &record = mSides[side];
	if (record.empty) return true;
	const GLDrawItemType type = record.current & LIGHTS ? GLDIT_LITPIECE : GLDIT_PIECE;
	gl_drawinfo->drawlists[record.firstlist].drawitems.Push(GLDrawItem(type, record.first));
	if (record.numstored == 1) return true;
	for (int i = mPieces[record.first].next; i >= 0; i = mPieces[i].next)
	{
		gl_drawinfo->drawlists[mPieces[i].list].drawitems.Push(GLDrawItem(type, i));
	}
	return true;
}

//==========================================================================

bool FLevelCache::BeginFlats(sector_t *sector)
{
	if (!mActive || GLRenderer->mCurrentPortal != NULL || sector != &rsectors[sector->sectornum]) return false;
	const QWORDHASH signature = SectorSignature(sector);
	if (signature == 0) return false;
	mPlanes[sector->sectornum * 2].made = mPlanes[sector->sectornum * 2 + 1].made = signature;
	return true;
}

void FLevelCache::EmptyFlat(sector_t *sector, bool ceiling)
{
	FRecord &record = mPlanes[sector->sectornum * 2 + ceiling];
	record.empty = true;
	record.valid = record.made.load();
}

bool FLevelCache::AddFlats(sector_t *sector)
{
	if (!mActive || GLRenderer->mCurrentPortal != NULL || sector != &rsectors[sector->sectornum]) return false;
	const QWORDHASH signature = SectorSignature(sector);
	if (signature == 0) return false;
	const FRecord *records = &mPlanes[sector->sectornum * 2];

	// [Karto] The same as in GLFlat::ProcessSector.
	const bool visible[] =
	{
		sector->floorplane.ZatPoint(FIXED2FLOAT(viewx), FIXED2FLOAT(viewy)) <= FIXED2FLOAT(viewz),
		sector->ceilingplane.ZatPoint(FIXED2FLOAT(viewx), FIXED2FLOAT(viewy)) >= FIXED2FLOAT(viewz)
	};
	for (int i = 0; i < 2; i++)
	{
		if (visible[i] && records[i].valid != signature) return false;
	}
	for (int i = 0; i < 2; i++)
	{
		if (!visible[i]) continue;
		gl_drawinfo->sectorrenderflags[sector->sectornum] |= i == 0 ? SSRF_RENDERFLOOR : SSRF_RENDERCEILING;
		if (records[i].empty) continue;
		gl_drawinfo->drawlists[mPieces[records[i].first].list].drawitems.Push(GLDrawItem(GLDIT_PIECE, records[i].first));
		rendered_flats++;
	}
	return true;
}

//==========================================================================

int FLevelCache::GetClass(const FRenderClass &wanted)
{
	int &head = mClassHash[((size_t)wanted.texture >> 4) * 2654435761u >> 24 & 255];
	for (int i = head; i >= 0; i = mClasses[i].next)
	{
		const FRenderClass &c = mClasses[i];
		if (c.texture == wanted.texture && c.colormap == wanted.colormap && c.fade == wanted.fade && c.clampmode == wanted.clampmode &&
			c.list == wanted.list && c.flat == wanted.flat && c.fog == wanted.fog && c.glow == wanted.glow &&
			(!c.glow || memcmp(c.glowcolors, wanted.glowcolors, sizeof(c.glowcolors)) == 0)) return i;
	}
	const int index = mClasses.Push(wanted);
	mClasses[index].next = head;
	head = index;
	return index;
}

int FLevelCache::NewPiece()
{
	int index;
	if (mFreePieces.Pop(index)) return index;
	index = mPieces.Reserve(1);
	mWalls.Reserve(1);
	mFlats.Reserve(1);
	return index;
}

void FLevelCache::StoreWall(GLWall *wall)
{
	FRecord &record = Side(wall->seg);
	unsigned int ifirst, icount;
	if (!gl_Batch.LockStaticWall(ifirst, icount)) return;
	const QWORDHASH made = record.made, signature = made >> SIGNATURE_BITS << SIGNATURE_BITS;
	if (record.stored != signature)
	{
		for (int i = record.first; i >= 0; i = mPieces[i].next) mFreePieces.Push(i);
		record.first = -1;
		record.numstored = 0;
		record.empty = false;
		record.valid = 0;
		record.partial = 0;
		record.stored = signature;
	}
	else if (record.valid == signature || record.partial == signature) return;

	int *link = &record.first;
	while (*link >= 0 && mPieces[*link].number < wall->cachenumber) link = &mPieces[*link].next;
	if (*link >= 0 && mPieces[*link].number == wall->cachenumber) return;
	const int next = *link;
	const int index = NewPiece();
	// [Karto] NewPiece can move the pieces.
	for (link = &record.first; *link != next; ) link = &mPieces[*link].next;
	*link = index;

	FRenderClass c = { wall->gltexture, wall->Colormap.colormap, wall->Colormap.FadeColor, BYTE(wall->flags & 3), wall->cachelist, false,
		gl_Batch.CurrentAttributes().fogparams[2] != 0, !!(wall->flags & GLWall::GLWF_GLOW) };
	memcpy(c.glowcolors, wall->topglowcolor, sizeof(wall->topglowcolor));
	memcpy(c.glowcolors + 4, wall->bottomglowcolor, sizeof(wall->bottomglowcolor));
	const FLevelPiece piece = { wall->gltexture, GetClass(c), ifirst, icount, 0, 0, next, wall->lightlevel, wall->cachenumber, c.clampmode, c.list, false, wall->seg->sidedef->AttachedDecals != NULL };
	mPieces[index] = piece;
	// [Karto] The copy must not be stored again when it's drawn.
	mWalls[index] = *wall;
	mWalls[index].cachenumber = -1;
	if (++record.numstored != int(made - signature) >> 1) return;
	record.firstlist = mPieces[record.first].list;
	if (made & 1) record.partial = signature;
	else record.valid = signature;
}

void FLevelCache::StoreFlat(GLFlat *flat, unsigned int ifirst)
{
	FRecord &record = mPlanes[flat->sector->sectornum * 2 + flat->ceiling];
	if (record.valid == record.made) return;
	if (record.first < 0) record.first = NewPiece();
	const FRenderClass c = { flat->gltexture, flat->Colormap.colormap, flat->Colormap.FadeColor, 0, flat->cachelist, true, gl_Batch.CurrentAttributes().fogparams[2] != 0, false };
	const FLevelPiece piece = { flat->gltexture, GetClass(c), ifirst, 0, 0, flat->sector->sectornum, -1, flat->lightlevel, 0, 0, c.list, true, false };
	mPieces[record.first] = piece;
	mFlats[record.first] = *flat;
	mFlats[record.first].cacheable = false;
	record.empty = false;
	record.valid = record.made.load();
}

//==========================================================================

void FLevelCache::Draw(int index, int pass, bool lights)
{
	FLevelPiece &piece = mPieces[index];
	if (pass == GLPASS_DECALS)
	{
		if (piece.decals) mWalls[index].Draw(pass);
		return;
	}
	const bool normal = pass != GLPASS_ALL && pass != GLPASS_PLAIN;
	if (piece.flat)
	{
		GLFlat &flat = mFlats[index];
		if (normal || piece.renderclass != mCurrentClass || (pass == GLPASS_ALL && HasLights(piece.sectornum)) ||
			(flat.ceiling ? gl_drawinfo->GetOtherCeilingPlanes(piece.sectornum) : gl_drawinfo->GetOtherFloorPlanes(piece.sectornum)) != NULL)
		{
			flat.Draw(pass);
		}
		else gl_DrawStaticParts(piece.sectornum, flat.renderflags, piece.ifirst, false);
	}
	else if (normal || piece.renderclass != mCurrentClass || (lights && pass == GLPASS_ALL && piece.unlit != mEpoch))
	{
		GLWall &wall = mWalls[index];
		for (int i = 0; i < 2; i++) wall.dlightlist[i] = lights ? wall.seg->sidedef->lighthead[i] : NULL;
		wall.Draw(pass);
		// [Karto] With lights on it, it doesn't come from the static buffer.
		if (lights && gl_Batch.HasStaticWall()) piece.unlit = mEpoch;
	}
	else gl_Batch.QueueStaticRange(piece.ifirst, piece.icount);
	mCurrentClass = normal ? -1 : piece.renderclass;
}
