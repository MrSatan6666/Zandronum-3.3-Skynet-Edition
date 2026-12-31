#ifndef __GL_SPRITEATLAS_H
#define __GL_SPRITEATLAS_H

#include "tarray.h"
#include <unordered_map>

class FGLTexture;

//==========================================================================
//
// Where a sprite's image is inside the atlas.
// A texture coordinate u of the sprite's own texture becomes u0 + u * su.
//
//==========================================================================

struct FSpriteAtlasEntry
{
	float u0, v0, su, sv;
	int page;			// -1 if this image can't be in the atlas
	short x, y, w, h;	// texels, without the border
	signed char bright;	// 1: brightmap is in the page's brightmap layer, -1: can't be, 0: not tried yet
};

//==========================================================================
//
// Sprite frames are packed into a few large textures, so sprites with
// different frames can be drawn in one draw call. See gl_spriteatlas.cpp.
//
//==========================================================================

class FSpriteAtlas
{
	enum
	{
		PAGE_SIZE = 4096,		// 64 MB with RGBA8
		SMALL_PAGE_SIZE = 2048,	// for older cards, 16 MB
		MAX_PAGES = 8,			// with SMALL_PAGE_SIZE
		MAX_LARGE_PAGES = 4,
		MAX_IMAGE = 512,		// larger images keep their own texture
		BORDER = 1,
		SHELF_ROUND = 4,
	};

	struct FShelf
	{
		int y, height, used;
	};

	struct FPage
	{
		unsigned int texture;
		unsigned int brighttexture;
		int bottom;				// first unused row
		TArray<FShelf> shelves;
	};

	struct FKey
	{
		FGLTexture *tex;
		int translation;
		bool operator==(const FKey &o) const { return tex == o.tex && translation == o.translation; }
	};
	struct FKeyHash
	{
		size_t operator()(const FKey &k) const { return (size_t)k.tex ^ ((size_t)k.translation * 0x9E3779B1u); }
	};

	TArray<FPage> mPages;
	TArray<FSpriteAtlasEntry> mEntries;
	std::unordered_map<FKey, int, FKeyHash> mTranslated;
	int mGeneration;
	int mPageSize;
	int mFormat;
	int mFilter;
	bool mResetPending;
	bool mFull;
	FSpriteAtlasEntry mWhite;	// a white spot, for sprites without an image
	int mWhiteGen;

	int Add(FGLTexture *tex, int translation);
	bool Allocate(int w, int h, int &page, int &x, int &y);
	unsigned int CreatePageTexture();
	void Upload(unsigned int texture, int x, int y, const unsigned char *buffer, int w, int h);
	static unsigned char *CreateBuffer(FGLTexture *tex, int translation, int &w, int &h);

public:
	FSpriteAtlas();
	~FSpriteAtlas();

	static bool IsEnabled();

	// translation is the internal translation, as FGLTexture::BindPatch gets it.
	bool Get(FGLTexture *tex, int translation, FSpriteAtlasEntry &entry);
	bool GetBright(FGLTexture *tex, int translation, FGLTexture *brightmap, FSpriteAtlasEntry &entry);
	void Bind(int page, bool bright);
	// If anything in this page has a brightmap
	bool HasBright(int page) const { return mPages[page].brighttexture != 0; }
	// Like Get and GetBright, but false if the image isn't there yet. Changes nothing.
	bool Find(const FGLTexture *tex, int translation, bool bright, FSpriteAtlasEntry &entry) const;
	// The white spot can be used for sprites without an image, so that they can be drawn together with others.
	// MakeWhite must be called before.
	void MakeWhite();
	bool FindWhite(FSpriteAtlasEntry &entry) const;
	// All places are valid as long as this is the same and not -1.
	int Generation() const { return mResetPending ? -1 : mGeneration; }

	void Invalidate(FGLTexture *tex);
	void Reset();
	void RequestReset() { mResetPending = true; }

	int PageSize() const { return mPageSize; }
	int NumPages() const { return mPages.Size(); }
	int MaxPages() const { return mPageSize > SMALL_PAGE_SIZE ? MAX_LARGE_PAGES : MAX_PAGES; }
	int NumImages() const { return mEntries.Size(); }
	bool IsFull() const { return mFull; }
};

extern FSpriteAtlas gl_SpriteAtlas;

#endif
