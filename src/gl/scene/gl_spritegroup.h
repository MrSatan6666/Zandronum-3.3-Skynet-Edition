#ifndef __GL_SPRITEGROUP_H
#define __GL_SPRITEGROUP_H

#include "tarray.h"

class GLSprite;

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

	static const void *GetTexture(const GLSprite *sprite, int style);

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
	int mHash[HASH_SIZE];

	// The last group with a sprite in this cell, plus mCellBase. Anything below mCellBase
	// is from an earlier call and means that the cell is empty. This avoids clearing 512 KB
	// each time, which used to take longer than everything else in here.
	int mCells[ROWS][COLUMNS];
	int mCellBase;

	static bool GetCells(const GLSprite *sprite, FCellRange &range);
	static bool IsCompatible(const GLSprite *a, const void *atex, int astyle, const GLSprite *b, const void *btex, int bstyle);
	static unsigned int GetHash(const GLSprite *sprite, const void *texture);

	// A crowd has thousands of sprites but only a few hundred different images.
	struct FKnownTexture
	{
		const FMaterial *material;
		int translation, colormap;
		bool premultiplied;
		const void *texture;
	};
	enum { KNOWN_TEXTURES = 512 };
	FKnownTexture mKnown[KNOWN_TEXTURES];

public:
	// items are indices into sprites, the array will be reordered.
	FSpriteGrouper() : mCellBase(0x40000000) {}
	void Reorder(TArray<int> &items, const TArray<GLSprite> &sprites);
};

#endif
