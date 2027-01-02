#ifndef __GL_SPRITEGROUP_H
#define __GL_SPRITEGROUP_H

#include <atomic>
#include <vector>
#include "tarray.h"
#include "doomtype.h"
#include "gl/renderer/gl_batch.h"

class GLSprite;
struct subsector_t;

//==========================================================================
//
// FSpriteQuads
//
// Works out the vertices of many translucent sprites at once, on several
// threads. This is only done for ordinary ones, that need no special drawing code.
// Those whose image isn't in the sprite atlas can only follow others with the
// same image. All others are left out and
// have to be drawn with GLSprite::Draw.
//
// The vertices are the same as Draw would make. To be sure, the
// first sprite of each run is drawn with Draw and compared.
//
//==========================================================================

struct FSpriteQuadInfo
{
	const void *texture;	// as FSpriteGrouper::GetTexture
	int style;				// as GLSprite::PremultipliedTextureMode
	bool found;				// the two above are valid
	bool valid;				// there are vertices
	BYTE why;				// if not: the reason, see ESpriteAlone

	bool nofog;				// can be drawn with any fog
	bool bright;
	short page;				// -1: not in the atlas
	int effect;
	int translation;		// only if it's not in the atlas
	int fogset;
	PalEntry fogcolor;
	float warptime;

	// for FSpriteGrouper::IsCompatible
	PalEntry fadecolor;
	int overrideshader;
	int colormap;

	bool SameState(const FSpriteQuadInfo &o) const
	{
		return page == o.page && bright == o.bright && style == o.style && effect == o.effect && warptime == o.warptime &&
			(page >= 0 || (texture == o.texture && translation == o.translation));
	}
};

class FSpriteQuads
{
	TArray<FSpriteQuadInfo> mInfos;
	TArray<FBatchVertex> mVertices;
	int mGeneration;				// of the atlas

	// Only for the time while they are made
	const int *mItems;
	const GLSprite *mSprites;
	FBatchVertex mBase;
	int mFogMode;
	int mExtraLight;
	bool mLights;			// anything may need lights
	bool mActorLights;
	bool mPremultiply[4];			// by shader index
	bool mShareBright;

	// Subsectors with sprites that need lights
	std::vector<std::atomic<unsigned> > mSeen;	// == mSeenMark: already found. By subsector.
	unsigned mSeenMark;
	TArray<subsector_t *> mFound;	// each piece writes to its own part
	TArray<subsector_t *> mLightSubs;
	enum { FINDPIECE = 256 };
	void FindLights(unsigned from, unsigned to);
	static void FindLightsFunc(void *self, unsigned from, unsigned to)
	{
		static_cast<FSpriteQuads *>(self)->FindLights(from, to);
	}
	void PrepareLights(const TArray<GLSprite> &sprites);

	void MakeQuad(const GLSprite &sprite, FSpriteQuadInfo &info, FBatchVertex *vertices) const;
	void MakeQuads(unsigned from, unsigned to);
	static void MakeQuadsFunc(void *self, unsigned from, unsigned to)
	{
		static_cast<FSpriteQuads *>(self)->MakeQuads(from, to);
	}

public:
	enum { MIN_SPRITES = 64 };		// not worth it with less

	FSpriteQuads() : mSeenMark(0) {}

	// False if the current settings need the normal way for all sprites.
	bool Make(const TArray<int> &items, const TArray<GLSprite> &sprites);
	// Draws the sprites. items may have been reordered, then order says where each was before.
	void Draw(const TArray<int> &items, const TArray<int> *order, TArray<GLSprite> &sprites);
	const TArray<FSpriteQuadInfo> &Infos() const { return mInfos; }
};

//==========================================================================
//
// FSpriteGrouper
//
// Translucent sprites have to be drawn from back to front, so two sprites
// with the same texture are rarely drawn directly after each other and
// nearly every sprite needs its own draw call.
//
// But this order only matters for sprites that overlap each other on the
// screen. This class changes the order of a sorted list of sprites so that
// the ones with the same texture come together, but it never swaps two of
// them if they could overlap. Therefore the rendered image is the same.
//
// The exception is two additive sprites: they only add to what's there, so it
// doesn't matter which one is first. What's between them can still matter.
//
//==========================================================================

class FSpriteGrouper
{
public:
	enum
	{
		// The view is split into cells by the direction as seen from the camera. As this is independent
		// from the view angles and the projection it also works for everything that's mirrored.
		COLUMNS = 512,		// 360 degrees
		ROWS = 256,			// 180 degrees
		HASH_SIZE = 256,
		MAX_CELLS = 4096,	// If a sprite covers more cells it's treated as if it covers everything.
		MIN_SPRITES = 8,	// Not worth it with less sprites
		MIN_RUN = 12,		// Not worth it if the sprites already need only one draw call per this many
	};

	static const void *GetTexture(const GLSprite *sprite);

private:

	struct FCellRange
	{
		int column, numcolumns;
		int row, numrows;
	};

	struct FGroup
	{
		const GLSprite *sprite;		// All sprites in here are compatible with this one
		const void *texture;		// its texture or atlas page
		int style;
		int firstitem, lastitem;
		int hashnext;
	};

	TArray<FGroup> mGroups;
	TArray<int> mNextItem;
	TArray<int> mResult;
	TArray<const void *> mTextures;	// texture or atlas page of each item
	TArray<int> mStyles;			// premultiplied texture mode of each item, -1 if not premultiplied
	TArray<int> mOrder;
	int mHash[HASH_SIZE];

	// The last group with a sprite in this cell, plus mCellBase. Anything below mCellBase
	// is from an earlier call and means that the cell is empty. This avoids clearing 512 KB
	// each time, which used to take longer than everything else in here.
	// The second value is the last group with something that isn't additive.
	int mCells[ROWS][COLUMNS][2];
	int mCellBase;

	static bool GetCells(const GLSprite *sprite, FCellRange &range);
	static bool IsCompatible(const GLSprite *a, const void *atex, int astyle, const GLSprite *b, const void *btex, int bstyle);
	static unsigned int GetHash(const GLSprite *sprite, const void *texture);
	static bool IsAdditive(const GLSprite *sprite);

public:
	FSpriteGrouper() : mCellBase(0x40000000) {}
	// items are indices into sprites. Returns true if the array has been reordered. infos can
	// be what's already known about the items, or NULL.
	bool Reorder(TArray<int> &items, const TArray<GLSprite> &sprites, const TArray<FSpriteQuadInfo> *infos);
	// Where each item was before, if it has been reordered.
	const TArray<int> &Order() const { return mOrder; }
};

#endif
