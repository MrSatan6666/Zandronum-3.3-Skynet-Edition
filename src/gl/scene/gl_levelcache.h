#ifndef __GL_LEVELCACHE_H
#define __GL_LEVELCACHE_H

#include "prefetch.h"
#include <atomic>
#include "r_drawworld.h"
#include "gl/scene/gl_wall.h"
#include "gl/utility/gl_templates.h"

//==========================================================================
//
// [Karto] Most walls, floors and ceilings look the same for minutes. Once
// they are in the static buffer, all that's needed to draw one is its place
// in there and which render state it needs. So that's kept until something
// that goes into it (its sectors, line or side) changes, which is checked
// once per tic with a hash. Whatever isn't that simple goes the normal way.
//
//==========================================================================

struct FLevelPiece
{
	FMaterial *texture;
	int renderclass;
	unsigned int ifirst, icount;
	unsigned int unlit;		// [Karto] the epoch in which none of its lights touch it
	int sectornum;
	int next;
	int lightlevel;
	short number;
	BYTE clampmode, list;
	bool flat, decals;
};

class FLevelCache
{
	typedef unsigned long long QWORDHASH;
	typedef std::atomic<QWORDHASH> FSignature;

	struct FRecord
	{
		FSignature current;		// [Karto] the lowest 16 bits are the epoch, the next one tells if there are lights
		FSignature valid;
		QWORDHASH partial;		// [Karto] like valid, but some of it can't be kept and must be made every time
		FSignature made;		// [Karto] what the newest walls were made with. For a side the low bits have their number and if all can be kept
		QWORDHASH stored;		// [Karto] what the pieces were made with
		int first;
		short numstored;
		bool empty;
		BYTE firstlist;
	};

	struct FRenderClass
	{
		FMaterial *texture;
		int colormap;
		PalEntry fade;
		BYTE clampmode, list;
		bool flat, fog, glow;
		float glowcolors[8];
		int next;
	};

	bool mActive;
	unsigned int mEpoch;
	QWORDHASH mSeed;
	int mCurrentClass;

	FSignature *mSectors;
	FRecord *mSides, *mPlanes;
	int mNumSectors, mNumLines;
	unsigned int mStaticGeneration;
	TArray<unsigned int> mSectorLights;

	TArray<FLevelPiece> mPieces;
	TArray<GLWall> mWalls;
	TArray<GLFlat> mFlats;
	TArray<int> mFreePieces;
	TArray<FRenderClass> mClasses;
	int mClassHash[256];

	void Reset();
	void NextEpoch();
	QWORDHASH SectorSignature(sector_t *sector);
	QWORDHASH SideSignature(seg_t *seg, int index);
	FRecord &Side(const seg_t *seg) { return mSides[SideIndex(seg)]; }
	int GetClass(const FRenderClass &wanted);
	int NewPiece();
	bool HasLights(int sectornum);

public:
	FLevelCache();

	void BeginView(bool active);
	void Forget() { mNumSectors = 0; }		// BeginView makes everything new then
	static int SideIndex(const seg_t *seg) { return int(seg->linedef - rlines) * 2 + (seg->sidedef != seg->linedef->sidedef[0]); }

	// [Karto] These can be called by any thread.
	void Prefetch(int side) const
	{
		if (mActive) PREFETCH_MEMORY(&mSides[side]);
	}
	bool HasWall(seg_t *seg, int side);
	bool BeginWall(seg_t *seg);
	void EndWall();
	int WallMade(GLWall *wall, int list);

	bool AddWall(seg_t *seg, int side);
	bool AddFlats(sector_t *sector);
	bool BeginFlats(sector_t *sector);
	void EmptyFlat(sector_t *sector, bool ceiling);

	void StoreWall(GLWall *wall);
	void StoreFlat(GLFlat *flat, unsigned int ifirst);

	const FLevelPiece &GetPiece(int index) const { return mPieces[index]; }
	void ForgetClass() { mCurrentClass = -1; }
	void Draw(int index, int pass, bool lights);
};

extern FLevelCache gl_LevelCache;

#endif
