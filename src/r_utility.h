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

// [Karto] For each square of the map, the deepest node that all its points get to, so that searches needn't start at the root.
struct FNodeGrid
{
	fixed_t x, y;
	unsigned int shift, width, height;
	TArray<void *> start;

	FNodeGrid() : width(0), height(0) {}
	void Build(node_t *root);
	void Clear() { width = height = 0; }

	void *Find(fixed_t px, fixed_t py, node_t *root) const
	{
		const unsigned int cx = ((unsigned int)px - (unsigned int)x) >> shift, cy = ((unsigned int)py - (unsigned int)y) >> shift;
		return cx < width && cy < height ? start[cy * width + cx] : root;
	}

private:
	void Fill(void *node, unsigned int x0, unsigned int y0, unsigned int x1, unsigned int y1);
	bool SameSide(const node_t *node, unsigned int x0, unsigned int y0, unsigned int x1, unsigned int y1, int &side) const;
};
extern FNodeGrid RenderNodeGrid, GameNodeGrid;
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

	// [BC]
	static void UpdateToClient( ULONG ulClient );

private:
	static FCanvasTextureInfo *List;
};


#endif
