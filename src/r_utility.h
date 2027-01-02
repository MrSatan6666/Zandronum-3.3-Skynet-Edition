#ifndef __R_UTIL_H
#define __R_UTIL_H

#include "r_state.h"
//
// Stuff from r_main.h that's needed outside the rendering code.

// Number of diminishing brightness levels.
// There a 0-31, i.e. 32 LUT in the COLORMAP lump.
#define NUMCOLORMAPS			32

extern DCanvas			*RenderTarget;

extern fixed_t			viewx;
extern fixed_t			viewy;
extern fixed_t			viewz;
extern int				viewpitch;

extern "C" int			centerx, centerxwide;
extern "C" int			centery;

extern int				setblocks;

extern fixed_t			viewtancos;
extern fixed_t			viewtansin;
extern fixed_t			FocalTangent;

extern bool				r_NoInterpolate;
extern int				validcount;

extern angle_t			LocalViewAngle;			// [RH] Added to consoleplayer's angle
extern int				LocalViewPitch;			// [RH] Used directly instead of consoleplayer's pitch

int R_DrawnTic ();
fixed_t R_DrawnTicFrac ();
extern bool				LocalKeyboardTurner;	// [RH] The local player used the keyboard to turn, so interpolate
extern int				WidescreenRatio;

extern fixed_t			r_TicFrac;
extern DWORD			r_FrameTime;
extern int				extralight;
extern unsigned int		R_OldBlend;

const int				r_Yaspect = 200;	// Why did I make this a variable? It's never set anywhere.

//==========================================================================
//
// R_PointOnSide
//
// Traverse BSP (sub) tree, check point against partition plane.
// Returns side 0 (front/on) or 1 (back).
//
// [RH] inlined, stripped down, and made more precise
//
//==========================================================================

inline int R_PointOnSide (fixed_t x, fixed_t y, const node_t *node)
{
	return DMulScale32 (y-node->y, node->dx, node->x-x, node->dy) > 0;
}

angle_t R_PointToAngle2 (fixed_t x1, fixed_t y1, fixed_t x2, fixed_t y2);
inline angle_t R_PointToAngle (fixed_t x, fixed_t y) { return R_PointToAngle2 (viewx, viewy, x, y); }
subsector_t *R_PointInSubsector (fixed_t x, fixed_t y);

// The last point looked up by R_PointInSubsector or P_PointInSubsector.
struct FPointInSubsectorCache
{
	fixed_t x, y;
	const node_t *root;
	unsigned int gen;
	subsector_t *result;
};
extern thread_local FPointInSubsectorCache PointInSubsectorCache;
extern unsigned int PointInSubsectorGen;
inline void R_ForgetPointInSubsector() { PointInSubsectorGen++; }

// Going through the nodes always takes the same way for all points of a small
// square, down to the first node that divides it. So for each square (as large
// as a block of the blockmap), this remembers that node to start from there.
class FStartNodes
{
public:
	FStartNodes () : Root(NULL), Starts(NULL), Width(0), Height(0) {}
	~FStartNodes () { Free (); }
	void Init (node_t *root);			// root can be NULL
	void Free ();

	// Returns the node to start from. If it's a subsector already, bit 0 is set.
	node_t *Get (fixed_t x, fixed_t y, node_t *root)
	{
		if (root == Root && x >= OrgX && y >= OrgY)
		{
			const unsigned int bx = ((unsigned int)x - (unsigned int)OrgX) >> SHIFT;
			const unsigned int by = ((unsigned int)y - (unsigned int)OrgY) >> SHIFT;
			if (bx < Width && by < Height)
			{
				node_t *start = Starts[by * Width + bx];
				return start != NULL ? start : Find (bx, by);
			}
		}
		return root;
	}

private:
	enum { SHIFT = FRACBITS + 7 };

	node_t *Root;
	node_t **Starts;					// NULL if not known yet
	unsigned int Width, Height;
	fixed_t OrgX, OrgY;

	node_t *Find (unsigned int bx, unsigned int by);
	friend class FMapSquares;
	static node_t *FindInRect (node_t *node, SQWORD left, SQWORD bottom, SQWORD right, SQWORD top);

	FStartNodes (const FStartNodes &);
	FStartNodes &operator= (const FStartNodes &);
};
extern FStartNodes GameStartNodes, RenderStartNodes;

// What's known about even smaller squares of the map. Both values are in one place, because most of
// the time is spent on waiting for memory and most things that move need both.
class FMapSquares
{
public:
	enum
	{
		SHIFT = FRACBITS + 5,	// 32 map units
		PERBLOCK = 4,			// squares per side in a block of the blockmap
		MAXDIST = 255
	};

	FMapSquares () : Squares(NULL), Width(0), Height(0) {}
	~FMapSquares () { Free (); }
	void Init (const BYTE *dist, unsigned int width, unsigned int height);	// same place as the blockmap
	void Free ();

	// 0: there may be a line in this square, 1: there may be one in a square next to it and so on
	unsigned int LineDistance (fixed_t x, fixed_t y) const
	{
		const DWORD *square = Find (x, y);
		return square != NULL ? *square & 255 : 0;
	}
	// The subsector of the gameplay nodes, if all of the square is in the same. Otherwise NULL.
	subsector_t *Subsector (fixed_t x, fixed_t y)
	{
		DWORD *square = Find (x, y);
		if (square == NULL) return NULL;
		DWORD sub = *square >> 8;
		if (sub == UNKNOWN) sub = FindSubsector (square);
		return sub == NOTSINGLE ? NULL : gamesubsectors + (sub - 2);
	}

private:
	enum { UNKNOWN, NOTSINGLE };

	DWORD *Squares;			// lowest 8 bits: distance, the others: UNKNOWN, NOTSINGLE or the subsector's number + 2
	unsigned int Width, Height;
	fixed_t OrgX, OrgY;

	DWORD *Find (fixed_t x, fixed_t y) const
	{
		if (x < OrgX || y < OrgY) return NULL;
		const unsigned int bx = ((unsigned int)x - (unsigned int)OrgX) >> SHIFT;
		const unsigned int by = ((unsigned int)y - (unsigned int)OrgY) >> SHIFT;
		return bx < Width && by < Height ? Squares + by * Width + bx : NULL;
	}
	DWORD FindSubsector (DWORD *square);

	FMapSquares (const FMapSquares &);
	FMapSquares &operator= (const FMapSquares &);
};
extern FMapSquares MapSquares;
fixed_t R_PointToDist2 (fixed_t dx, fixed_t dy);
void R_ResetViewInterpolation ();
void R_SetViewSize (int blocks);
void R_SetFOV (float fov);
float R_GetFOV ();
void R_SetupFrame (AActor * camera);
void R_SetViewAngle ();

// Called by startup code.
void R_Init (void);
void R_ExecuteSetViewSize (void);

// Called by M_Responder.
void R_SetViewSize (int blocks);
void R_SetWindow (int windowSize, int fullWidth, int fullHeight, int stHeight);


extern void R_FreePastViewers ();
extern void R_ClearPastViewer (AActor *actor);

// This list keeps track of the cameras that draw into canvas textures.
struct FCanvasTextureInfo
{
	FCanvasTextureInfo *Next;
	TObjPtr<AActor> Viewpoint;
	FCanvasTexture *Texture;
	FTextureID PicNum;
	int FOV;

	static void Add (AActor *viewpoint, FTextureID picnum, int fov);
	static void UpdateAll ();
	static void EmptyList ();
	static void Serialize (FArchive &arc);
	static void Mark();
	static bool IsUsed () { return List != NULL; }

	// [BC]
	static void UpdateToClient( ULONG ulClient );

private:
	static FCanvasTextureInfo *List;
};


#endif
