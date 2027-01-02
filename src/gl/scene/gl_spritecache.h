#ifndef __GL_SPRITECACHE_H
#define __GL_SPRITECACHE_H

#include "gl/scene/gl_wall.h"
#include "gl/renderer/gl_batch.h"

struct FVkSprite;

//==========================================================================
//
// [Karto] Nothing about a sprite changes between two tics except its
// interpolated position and the direction it's seen from. So the first frame
// after a tic remembers what it worked out, and the ones after that only need
// the order. Sprites for which this isn't true always go the normal way.
//
//==========================================================================

// [Karto] Must be the same as in shaders/vulkan/main.vp.
struct FSpriteRecord
{
	float leftfac, rightfac;
	float z1, z2;
	float ul, ur, vt, vb;
	FBatchAttributes attributes;
	int renderclass;
};

class FSpriteCache
{
	struct FEntry
	{
		AActor *thing;
		int record;
		int mapsection;
		fixed_t x, y;
		fixed_t prevx, prevy, dx, dy;
		float first[2], last[2];	// [Karto] it looks the same between these directions
	};

	struct FSectorEntries
	{
		unsigned serial, view;
		unsigned start, count;
		bool made, listed;
	};

	struct FRenderClass
	{
		const void *texture;
		int mode, shader, colormap;
		PalEntry fade;
		unsigned drawserial, flushcount;
	};

	unsigned mSerial, mView, mDrawSerial;
	bool mActive, mAtlasMoved;
	int mAtlasGeneration;
	float mViewVector[2];
	TArray<FSectorEntries> mSectors;
	TArray<FEntry> mEntries;
	TArray<FEntry> mRecordEntries;
	TArray<FSpriteRecord> mRecords;
	TArray<GLSprite> mSprites;
	TArray<FRenderClass> mClasses;

	bool mOnCard;
	FSpriteRecord *mCardRecords;
	FSpriteRecord *mCardOthers;		// for this frame only
	unsigned mCardUsed, mCardSize, mNumCardOthers;
	int mCardBase, mCardOtherBase;
	FVkSprite *mCardSprites;
	unsigned mNumCardSprites, mRunStart, mCardState;

	void MakeEntries(FSectorEntries &se, sector_t *sector);
	void AddToCard(float x, float y, int record);

public:
	FSpriteCache();

	void BeginView(bool active);
	void Forget() { mSectors.Clear(); }		// BeginView makes everything new then
	bool IsActive() const { return mActive; }

	// [Karto] Can be called by any thread.
	bool HasSector(sector_t *sector) const
	{
		if (!mActive || (unsigned)sector->sectornum >= mSectors.Size()) return false;
		const FSectorEntries &se = mSectors[sector->sectornum];
		return se.serial == mSerial && se.view != mView;
	}
	bool AddSector(sector_t *sector, TArray<FSpritePick> &picks);
	void ListThings(sector_t *sector, AActor **things, unsigned count);

	int GetClass(const GLSprite *sprite, int mode);
	void ClassIsSet(int renderclass);
	void Store(const GLSprite *sprite, int renderclass, float ul, float ur, float vt, float vb);

	void BeginDraw(unsigned maxpicks, unsigned maxothers);
	void EndRun();
	void EndDraw();
	unsigned State() const { return mOnCard ? mCardState : gl_Batch.FlushCount(); }
	void UpdateState();
	bool OnCard() const { return mOnCard; }
	void DrawNormally(GLSprite &sprite);
	bool DrawOnCard(const GLSprite *sprite, float ul, float ur, float vt, float vb);
	int RenderClass(const FSpritePick &pick) const { return mRecords[pick.record].renderclass; }
	void GetSprite(const FSpritePick &pick, GLSprite &sprite) const;
	void Draw(const FSpritePick &pick);
};

extern FSpriteCache gl_SpriteCache;

#endif
