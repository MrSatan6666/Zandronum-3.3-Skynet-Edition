#ifndef __R_DRAWWORLD_H__
#define __R_DRAWWORLD_H__

#include "actor.h"
#include "r_defs.h"
#include "r_state.h"
#include "r_utility.h"

class player_t;
struct particle_t;

// [Karto] Drawing has to use these instead of the ones without an r. They're the same, unless the game
// runs its steps on another thread: then they're copies, because the originals can change at any moment.
extern sector_t *rsectors;
extern line_t *rlines;
extern side_t *rsides;
extern seg_t *rsegs;
extern subsector_t *rsubsectors;
extern node_t *rnodes;
extern vertex_t *rvertexes;
extern player_t *rplayers;
extern particle_t *rparticles;

inline subsector_t *R_PointInDrawnSubsector (fixed_t x, fixed_t y)
{
	return rsubsectors + (R_PointInSubsector (x, y) - subsectors);
}

// What drawing has to use instead of validcount. The game uses that at the same time.
extern int *rvalidcount;
inline int &R_ValidCount () { return *rvalidcount; }

WORD R_ActiveParticles ();
// Like r_ChangedSides, if something else is drawn
unsigned int R_NumChangedSides ();
side_t *R_ChangedSide (unsigned int i);

unsigned int R_ThingListSerial ();		// different whenever a sector's list of things is another one
int R_DrawnLevelTime ();

int R_WorldNumber ();			// different whenever the world that's drawn is another one

// The level was loaded or is about to be freed.
void R_UseOriginalWorld ();

bool R_CanCopyWorld ();			// false for levels with something that can't be copied
bool R_WorldIsCopied ();

// After a step, by whichever thread ran it. Doesn't change what's drawn.
void R_CopyWorld ();
// Makes that what's drawn. Only on the main thread, and not while a step runs.
void R_ShowCopiedWorld ();

// What drawing remembers in the copied players for the next frame. Before a step, for the next copy.
void R_KeepDrawnPlayers ();

// Moves floors, ceilings and textures of the copied world to where they are between the last two steps.
void R_InterpolateCopiedWorld (fixed_t frac);

int R_QuakeIntensity (AActor *camera);
bool R_AreLightsDrawn ();
class ASkyViewpoint *R_DefaultSkyBox ();
void R_ForgetSkyBox (class ASkyViewpoint *box);		// It's about to be destroyed

// What is the same for all copies of a thing. Never use what it points to. This is the one that a copied light belongs to.
AActor *R_OriginalOf (const AActor *thing);
AActor *R_LightOwner (class ADynamicLight *light);

// For the automap, which doesn't use the copies
void R_MarkLineMapped (line_t *line);
void R_MarkSubsectorDrawn (subsector_t *sub);
void R_MarkSectorDrawn (sector_t *sec);

#endif
