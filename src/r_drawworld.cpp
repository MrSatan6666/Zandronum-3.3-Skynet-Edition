/*
** r_drawworld.cpp
** The copy of the world that's drawn while the game runs a step
**
*/

#include <stdlib.h>
#include <stddef.h>

#include "r_drawworld.h"
#include "a_sharedglobal.h"
#include "d_player.h"
#include "doomstat.h"
#include "gl/dynlights/gl_dynlight.h"
#include "g_level.h"
#include "i_system.h"
#include "m_alloc.h"
#include "p_3dfloors.h"
#include "p_effect.h"
#include "p_local.h"
#include "po_man.h"
#include "r_data/r_interpolate.h"
#include "r_sky.h"
#include "tarray.h"
#include "templates.h"
#include "textures/textures.h"

extern WORD ActiveParticles;
void gl_ForgetMap ();

sector_t *rsectors;
line_t *rlines;
side_t *rsides;
seg_t *rsegs;
subsector_t *rsubsectors;
node_t *rnodes;
vertex_t *rvertexes;
player_t *rplayers = players;
particle_t *rparticles;
int *rvalidcount = &validcount;

namespace
{

// What can change of the map. The rest of it is only copied once.
struct FSectorState
{
	secplane_t floorplane, ceilingplane;
	sector_t::splane planes[2];
	FDynamicColormap *ColorMap;
	sector_t *heightsec;
	AActor *skybox[2];
	DWORD bottommap, midmap, topmap;
	DWORD Flags;
	float reflect[2];
	WORD MoreFlags;
	short lightlevel, special;
};

struct FSideState
{
	struct FPart
	{
		fixed_t xoffset, yoffset, xscale, yscale;
		FTextureID texture;
	} parts[3];
	SWORD Light;
	BYTE Flags;
};

struct FLineState
{
	DWORD flags;
	int special;
	fixed_t Alpha;
	int args[5];
};

struct FFFloorState
{
	int flags, alpha;
};

template<class T> struct FChange
{
	int index;
	T state;
};

// Memory for copies. What was taken from it never moves.
class FCopyPool
{
public:
	FCopyPool (size_t size) : Size ((size + 15) & ~size_t(15)), Used (0) {}

	void Clear () { Used = 0; }
	unsigned Count () const { return Used; }
	void *Next ()
	{
		if (Used == Blocks.Size () * BLOCK) Blocks.Push ((char *)calloc (BLOCK, Size));
		const unsigned i = Used++;
		return Blocks[i / BLOCK] + (i % BLOCK) * Size;
	}

private:
	enum { BLOCK = 1024 };

	size_t Size;
	unsigned Used;
	TArray<char *> Blocks;
};

// Drawing needs nothing of most things that comes after this.
const size_t THINGSIZE = offsetof (AActor, TIDtoHate);

struct FWorld
{
	// Things that others point to, and that are copied as a whole
	struct FSpecial
	{
		AActor *original, *copy;
		size_t size;
	};

	FWorld () : things (sizeof(AActor)), decals (sizeof(DBaseDecal)), lights (sizeof(ADynamicLight)), numspecials (0), players (NULL) {}

	FCopyPool things, decals, lights;
	TArray<ADynamicLight *> lightslots;		// see gl_DrawnLights
	TArray<AActor *> thinglists;
	TArray<FSpecial> specials;		// Only the first ones are used, the others keep their memory
	unsigned numspecials;
	player_t *players;
	TArray<particle_t> particles;
	int quake;
	int leveltime;
	ASkyViewpoint *defaultskybox;
	TArray<FInterpolationCopy> interpolations;
	TArray<FChange<DBaseDecal *> > sidedecals;

	TArray<FChange<FSectorState> > sectors;
	TArray<FChange<FSideState> > sides;
	TArray<FChange<FLineState> > lines;
	TArray<FChange<FFFloorState> > ffloors;
};

FWorld Worlds[2];
int Shown;					// Only changed while no step runs
int WorldNumber = 1 << 30;	// Never the same as gametic
bool Copied;				// The copy is drawn
ASkyViewpoint *DefaultSkyBox;
bool Made;					// There's a copy of this level's map
bool Ready;					// A new world can be shown

// The last states that were put into a world
TArray<FSectorState> SectorStates;
TArray<FSideState> SideStates;
TArray<FLineState> LineStates;
TArray<FFFloorState> FFloorStates;
TArray<F3DFloor *> FFloors, CopiedFFloors;

// The copied map
sector_t *MapSectors;
line_t *MapLines;
side_t *MapSides;
seg_t *MapSegs;
subsector_t *MapSubsectors;
node_t *MapNodes;
vertex_t *MapVertexes;
extsector_t *MapExtSectors;
line_t **MapSectorLines;
subsector_t **MapSectorSubsectors;
seg_t **MapSideSegs;
sector_t **MapVertexSectors;
float *MapHeightLists;

side_t *ChangedSides[MAX_CHANGED_SIDES];
unsigned int NumChangedSides;

int ValidCount;

TArray<line_t *> MappedLines;
TArray<subsector_t *> DrawnSubsectors;
TArray<sector_t *> DrawnSectors;

//==========================================================================
//
// Where something of the map is in the copy
//
//==========================================================================

template<class T> T *InCopy (T *p, T *original, T *copy)
{
	return p != NULL ? copy + (p - original) : NULL;
}

sector_t *InCopy (sector_t *p) { return InCopy (p, sectors, MapSectors); }
line_t *InCopy (line_t *p) { return InCopy (p, lines, MapLines); }
side_t *InCopy (side_t *p) { return InCopy (p, sides, MapSides); }
seg_t *InCopy (seg_t *p) { return InCopy (p, segs, MapSegs); }
subsector_t *InCopy (subsector_t *p) { return InCopy (p, subsectors, MapSubsectors); }
vertex_t *InCopy (vertex_t *p) { return InCopy (p, vertexes, MapVertexes); }

// For pointers to what's inside of a sector
template<class T> T *InSectorCopy (T *p)
{
	return p != NULL ? (T *)((char *)MapSectors + ((const char *)p - (const char *)sectors)) : NULL;
}

template<class T> T *CopyArray (const T *from, int count)
{
	T *copy = (T *)M_Malloc (MAX (count, 1) * sizeof(T));
	memcpy ((void *)copy, (const void *)from, count * sizeof(T));
	return copy;
}

//==========================================================================
//
// The states
//
//==========================================================================

// They're compared as memory, so nothing in there may be undefined.
void GetState (sector_t &sec, FSectorState &s)
{
	memset ((void *)&s, 0, sizeof(s));
	s.floorplane = sec.floorplane;
	s.ceilingplane = sec.ceilingplane;
	for (int i = 0; i < 2; i++)
	{
		s.planes[i].xform = sec.planes[i].xform;
		s.planes[i].Flags = sec.planes[i].Flags;
		s.planes[i].Light = sec.planes[i].Light;
		s.planes[i].alpha = sec.planes[i].alpha;
		s.planes[i].Texture = sec.planes[i].Texture;
		s.planes[i].TexZ = sec.planes[i].TexZ;
		s.reflect[i] = sec.reflect[i];
	}
	s.ColorMap = sec.ColorMap;
	s.heightsec = sec.heightsec;
	s.skybox[sector_t::floor] = sec.FloorSkyBox;
	s.skybox[sector_t::ceiling] = sec.CeilingSkyBox;
	s.bottommap = sec.bottommap;
	s.midmap = sec.midmap;
	s.topmap = sec.topmap;
	s.Flags = sec.Flags;
	s.MoreFlags = sec.MoreFlags;
	s.lightlevel = sec.lightlevel;
	s.special = sec.special;
}

void GetState (side_t &side, FSideState &s)
{
	memset ((void *)&s, 0, sizeof(s));
	for (int i = 0; i < 3; i++)
	{
		const side_t::part &part = side.textures[i];
		s.parts[i].xoffset = part.xoffset;
		s.parts[i].yoffset = part.yoffset;
		s.parts[i].xscale = part.xscale;
		s.parts[i].yscale = part.yscale;
		s.parts[i].texture = part.texture;
	}
	s.Light = side.Light;
	s.Flags = side.Flags;
}

void GetState (line_t &line, FLineState &s)
{
	memset (&s, 0, sizeof(s));
	s.flags = line.flags;
	s.special = line.special;
	s.Alpha = line.Alpha;
	memcpy (s.args, line.args, sizeof(s.args));
}

void GetState (F3DFloor &ffloor, FFFloorState &s)
{
	// The others are for what's split because it overlaps, which the copy does on its own.
	s.flags = ffloor.flags & ~(FF_CLIPPED | FF_EXISTS);
	if (ffloor.flags & (FF_CLIPPED | FF_EXISTS)) s.flags |= FF_EXISTS;
	s.alpha = ffloor.alpha;
}

// Big maps have so many walls that making a state of each only to compare it takes longer than all else here.
inline bool IsSame (const side_t &side, const FSideState &s)
{
	for (int i = 0; i < 3; i++)
	{
		const side_t::part &part = side.textures[i];
		const FSideState::FPart &last = s.parts[i];
		if (((part.xoffset ^ last.xoffset) | (part.yoffset ^ last.yoffset) | (part.xscale ^ last.xscale) | (part.yscale ^ last.yscale)) != 0 ||
			part.texture != last.texture) return false;
	}
	return side.Light == s.Light && side.Flags == s.Flags;
}

inline bool IsSame (const line_t &line, const FLineState &s)
{
	return line.flags == s.flags && line.special == s.special && line.Alpha == s.Alpha && memcmp (line.args, s.args, sizeof(s.args)) == 0;
}

inline bool IsSame (const secplane_t &a, const secplane_t &b)
{
	return a.a == b.a && a.b == b.b && a.c == b.c && a.d == b.d && a.ic == b.ic;
}

inline bool IsSame (const sector_t::splane &a, const sector_t::splane &b)
{
	return memcmp (&a.xform, &b.xform, sizeof(a.xform)) == 0 && a.Flags == b.Flags && a.Light == b.Light && a.alpha == b.alpha &&
		a.Texture == b.Texture && a.TexZ == b.TexZ;
}

inline bool IsSame (sector_t &sec, const FSectorState &s)
{
	return IsSame (sec.floorplane, s.floorplane) && IsSame (sec.ceilingplane, s.ceilingplane) &&
		IsSame (sec.planes[0], s.planes[0]) && IsSame (sec.planes[1], s.planes[1]) &&
		sec.reflect[0] == s.reflect[0] && sec.reflect[1] == s.reflect[1] && sec.ColorMap == s.ColorMap && sec.heightsec == s.heightsec &&
		sec.FloorSkyBox == s.skybox[sector_t::floor] && sec.CeilingSkyBox == s.skybox[sector_t::ceiling] &&
		sec.bottommap == s.bottommap && sec.midmap == s.midmap && sec.topmap == s.topmap && sec.Flags == s.Flags &&
		sec.MoreFlags == s.MoreFlags && sec.lightlevel == s.lightlevel && sec.special == s.special;
}

template<class T, class STATE> void AddChange (T &thing, int index, TArray<STATE> &last, TArray<FChange<STATE> > &changes)
{
	FChange<STATE> change;
	memset ((void *)&change, 0, sizeof(change));
	GetState (thing, change.state);
	if (memcmp (&last[index], &change.state, sizeof(STATE)) == 0) return;
	memcpy ((void *)&last[index], (const void *)&change.state, sizeof(STATE));
	change.index = index;
	changes.Push (change);
}

//==========================================================================
//
// Sky boxes hardly ever change and sectors point to them, so there's one copy for both worlds.
//
//==========================================================================

struct FSkyBoxCopy
{
	ASkyViewpoint *original, *copy;
};
TArray<FSkyBoxCopy> SkyBoxes;

ASkyViewpoint *CopySkyBox (ASkyViewpoint *box)
{
	if (box == NULL) return NULL;
	for (unsigned i = 0; i < SkyBoxes.Size (); i++)
	{
		if (SkyBoxes[i].original == box) return SkyBoxes[i].copy;
	}
	FSkyBoxCopy both = { box, (ASkyViewpoint *)M_Malloc (box->GetClass ()->Size) };
	memcpy ((void *)both.copy, (const void *)box, box->GetClass ()->Size);
	SkyBoxes.Push (both);
	ASkyViewpoint *const mate = CopySkyBox (barrier_cast<ASkyViewpoint *>(box->Mate));
	both.copy->Mate = mate;
	both.copy->Sector = InCopy (box->Sector);
	both.copy->subsector = InCopy (box->subsector);
	return both.copy;
}

void UpdateSkyBoxes ()
{
	for (unsigned i = 0; i < SkyBoxes.Size (); i++)
	{
		const ASkyViewpoint *from = SkyBoxes[i].original;
		if (from == NULL) continue;
		ASkyViewpoint *to = SkyBoxes[i].copy;
		to->x = from->x;
		to->y = from->y;
		to->z = from->z;
		to->angle = from->angle;
		to->PrevX = from->PrevX;
		to->PrevY = from->PrevY;
		to->PrevZ = from->PrevZ;
		to->PrevAngle = from->PrevAngle;
		to->Sector = InCopy (from->Sector);
	}
}

//==========================================================================
//
// The map
//
//==========================================================================

void FreeMap ()
{
	if (MapSectors == NULL) return;
	for (int i = 0; i < numsubsectors; i++)
	{
		for (int k = 0; k < 2; k++)
		{
			DWORD *const coverage = MapSubsectors[i].portalcoverage[k].subsectors;
			if (coverage != subsectors[i].portalcoverage[k].subsectors) delete[] coverage;
		}
	}
	delete[] MapExtSectors;
	for (unsigned i = 0; i < SkyBoxes.Size (); i++) M_Free (SkyBoxes[i].copy);
	SkyBoxes.Clear ();
	FFloors.Clear ();
	CopiedFFloors.Clear ();
	M_Free (MapSectors);
	M_Free (MapLines);
	M_Free (MapSides);
	M_Free (MapSegs);
	M_Free (MapSubsectors);
	M_Free (MapNodes);
	M_Free (MapVertexes);
	M_Free (MapSectorLines);
	M_Free (MapSectorSubsectors);
	M_Free (MapSideSegs);
	M_Free (MapVertexSectors);
	M_Free (MapHeightLists);
	MapSectors = NULL;
}

void CopySectors ()
{
	int numsectorlines = 0, numsectorsubs = 0;
	for (int i = 0; i < numsectors; i++)
	{
		numsectorlines += sectors[i].linecount;
		numsectorsubs += sectors[i].subsectorcount;
	}
	MapExtSectors = new extsector_t[numsectors];
	MapSectorLines = (line_t **)M_Malloc (MAX (numsectorlines, 1) * sizeof(line_t *));
	MapSectorSubsectors = (subsector_t **)M_Malloc (MAX (numsectorsubs, 1) * sizeof(subsector_t *));

	line_t **nextline = MapSectorLines;
	subsector_t **nextsub = MapSectorSubsectors;
	for (int i = 0; i < numsectors; i++)
	{
		sector_t &from = sectors[i];
		sector_t &to = MapSectors[i];

		to.e = &MapExtSectors[i];
		to.heightsec = InCopy (from.heightsec);
		to.lines = nextline;
		for (int k = 0; k < from.linecount; k++) *nextline++ = InCopy (from.lines[k]);
		to.subsectors = nextsub;
		for (int k = 0; k < from.subsectorcount; k++) *nextsub++ = InCopy (from.subsectors[k]);
		to.thinglist = NULL;
		to.touching_thinglist = NULL;
		to.validcount = 0;
		to.SoundTarget = NULL;
		to.SecActTarget = NULL;
		to.floordata = to.ceilingdata = to.lightingdata = NULL;
		for (int k = 0; k < 4; k++) to.interpolations[k] = NULL;
		to.FloorSkyBox = CopySkyBox (from.FloorSkyBox);
		to.CeilingSkyBox = CopySkyBox (from.CeilingSkyBox);
	}
	CopySkyBox (level.DefaultSkybox);
}

void CopyFFloorPlane (F3DFloor::planeref &plane)
{
	plane.plane = InSectorCopy (plane.plane);
	plane.texture = InSectorCopy (plane.texture);
	plane.texheight = InSectorCopy (plane.texheight);
	plane.model = InCopy (plane.model);
}

void CopyFFloors ()
{
	for (int i = 0; i < numsectors; i++)
	{
		const extsector_t::xfloor &from = sectors[i].e->XFloor;
		extsector_t::xfloor &to = MapExtSectors[i].XFloor;

		for (unsigned k = 0; k < from.attached.Size (); k++) to.attached.Push (InCopy (from.attached[k]));
		for (unsigned k = 0; k < from.ffloors.Size (); k++)
		{
			if (from.ffloors[k]->flags & FF_DYNAMIC) continue;
			F3DFloor *copy = new F3DFloor (*from.ffloors[k]);
			CopyFFloorPlane (copy->top);
			CopyFFloorPlane (copy->bottom);
			copy->toplightlevel = InSectorCopy (copy->toplightlevel);
			copy->master = InCopy (copy->master);
			copy->model = InCopy (copy->model);
			copy->target = InCopy (copy->target);
			to.ffloors.Push (copy);
			FFloors.Push (from.ffloors[k]);
			CopiedFFloors.Push (copy);
		}
	}
	for (int i = 0; i < numsectors; i++) P_Recalculate3DFloors (&MapSectors[i]);
}

void CopyWalls ()
{
	int numsidesegs = 0;
	for (int i = 0; i < numsides; i++) numsidesegs += sides[i].numsegs;

	for (int i = 0; i < numlines; i++)
	{
		line_t &line = MapLines[i];
		line.v1 = InCopy (line.v1);
		line.v2 = InCopy (line.v2);
		line.sidedef[0] = InCopy (line.sidedef[0]);
		line.sidedef[1] = InCopy (line.sidedef[1]);
		line.frontsector = InCopy (line.frontsector);
		line.backsector = InCopy (line.backsector);
		line.validcount = 0;
	}

	MapSideSegs = (seg_t **)M_Malloc (MAX (numsidesegs, 1) * sizeof(seg_t *));
	seg_t **next = MapSideSegs;
	for (int i = 0; i < numsides; i++)
	{
		side_t &side = MapSides[i];
		side.sector = InCopy (side.sector);
		side.linedef = InCopy (side.linedef);
		side.AttachedDecals = NULL;
		side.lighthead[0] = side.lighthead[1] = NULL;
		for (int k = 0; k < 3; k++) side.textures[k].interpolation = NULL;
		side.segs = next;
		for (int k = 0; k < side.numsegs; k++) *next++ = InCopy (sides[i].segs[k]);
	}
}

void CopyNodes ()
{
	for (int i = 0; i < numsegs; i++)
	{
		seg_t &seg = MapSegs[i];
		seg.v1 = InCopy (seg.v1);
		seg.v2 = InCopy (seg.v2);
		seg.sidedef = InCopy (seg.sidedef);
		seg.linedef = InCopy (seg.linedef);
		seg.frontsector = InCopy (seg.frontsector);
		seg.backsector = InCopy (seg.backsector);
		seg.PartnerSeg = InCopy (seg.PartnerSeg);
		seg.Subsector = InCopy (seg.Subsector);
	}

	for (int i = 0; i < numsubsectors; i++)
	{
		subsector_t &sub = MapSubsectors[i];
		sub.sector = InCopy (sub.sector);
		sub.render_sector = InCopy (sub.render_sector);
		sub.firstline = InCopy (sub.firstline);
		sub.polys = NULL;
		sub.BSP = NULL;
		sub.lighthead[0] = sub.lighthead[1] = NULL;
		sub.validcount = 0;
	}

	for (int i = 0; i < numnodes; i++)
	{
		for (int k = 0; k < 2; k++)
		{
			char *const child = (char *)nodes[i].children[k];
			if ((size_t)child & 1) MapNodes[i].children[k] = (char *)InCopy ((subsector_t *)(child - 1)) + 1;
			else MapNodes[i].children[k] = InCopy ((node_t *)child, nodes, MapNodes);
		}
	}
}

void CopyVertexes ()
{
	int count = 0;
	for (int i = 0; i < numvertexes; i++) count += vertexes[i].numsectors;

	MapVertexSectors = (sector_t **)M_Malloc (MAX (count, 1) * sizeof(sector_t *));
	MapHeightLists = (float *)M_Malloc (MAX (count, 1) * 2 * sizeof(float));
	sector_t **nextsec = MapVertexSectors;
	float *nextheight = MapHeightLists;
	for (int i = 0; i < numvertexes; i++)
	{
		vertex_t &v = MapVertexes[i];
		v.sectors = nextsec;
		v.heightlist = nextheight;
		v.numheights = 0;
		v.dirty = true;
		for (int k = 0; k < v.numsectors; k++) *nextsec++ = InCopy (vertexes[i].sectors[k]);
		nextheight += v.numsectors * 2;
	}
}

template<class T, class STATE> void GetStates (T *things, int count, TArray<STATE> &states)
{
	states.Resize (count);
	for (int i = 0; i < count; i++) GetState (things[i], states[i]);
}

void CopyMap ()
{
	FreeMap ();
	// They point to each other, so all of them have to be there first.
	MapSectors = CopyArray (sectors, numsectors);
	MapLines = CopyArray (lines, numlines);
	MapSides = CopyArray (sides, numsides);
	MapSegs = CopyArray (segs, numsegs);
	MapSubsectors = CopyArray (subsectors, numsubsectors);
	MapNodes = CopyArray (nodes, numnodes);
	MapVertexes = CopyArray (vertexes, numvertexes);
	CopySectors ();
	CopyWalls ();
	CopyNodes ();
	CopyVertexes ();
	CopyFFloors ();

	GetStates (sectors, numsectors, SectorStates);
	GetStates (sides, numsides, SideStates);
	GetStates (lines, numlines, LineStates);
	FFloorStates.Resize (FFloors.Size ());
	for (unsigned i = 0; i < FFloors.Size (); i++) GetState (*FFloors[i], FFloorStates[i]);
	for (int i = 0; i < 2; i++)
	{
		Worlds[i].sectors.Clear ();
		Worlds[i].sides.Clear ();
		Worlds[i].lines.Clear ();
		Worlds[i].ffloors.Clear ();
		Worlds[i].sidedecals.Clear ();
		Worlds[i].interpolations.Clear ();
	}
	MappedLines.Clear ();
	DrawnSubsectors.Clear ();
	DrawnSectors.Clear ();
	ValidCount = 1;
	Made = true;
}

//==========================================================================
//
// Things
//
//==========================================================================

AActor *FindSpecial (const FWorld &w, const AActor *original)
{
	for (unsigned i = 0; i < w.numspecials; i++)
	{
		if (w.specials[i].original == original) return w.specials[i].copy;
	}
	return NULL;
}

// Copies aren't in the blockmap, so that's free for this.
void SetOriginal (AActor *copy, AActor *original) { copy->BlockNode = reinterpret_cast<FBlockNode *>(original); }
AActor *GetOriginal (const AActor *copy) { return reinterpret_cast<AActor *>(copy->BlockNode); }

void MoveIntoCopy (AActor *copy)
{
	copy->Sector = InCopy (copy->Sector);
	copy->floorsector = InCopy (copy->floorsector);
	copy->ceilingsector = InCopy (copy->ceilingsector);
	copy->subsector = InCopy (copy->subsector);
	copy->BlockingMobj = NULL;
	copy->BlockingLine = NULL;
	copy->touching_sectorlist = NULL;
	copy->lastenemy = NULL;
	copy->LastHeard = NULL;
	copy->snext = NULL;
	copy->sprev = NULL;
	copy->lightassociations = NULL;
	memset ((void *)&copy->dynamiclights, 0, sizeof(copy->dynamiclights));
}

AActor *AddSpecial (FWorld &w, AActor *original)
{
	if (original == NULL) return NULL;
	if (AActor *known = FindSpecial (w, original)) return known;

	const size_t size = original->GetClass ()->Size;
	if (w.numspecials == w.specials.Size ())
	{
		const FWorld::FSpecial empty = { NULL, NULL, 0 };
		w.specials.Push (empty);
	}
	FWorld::FSpecial &s = w.specials[w.numspecials++];
	if (s.size < size)
	{
		s.copy = (AActor *)M_Realloc ((void *)s.copy, size);
		s.size = size;
	}
	s.original = original;
	memcpy ((void *)s.copy, (const void *)original, size);
	SetOriginal (s.copy, original);
	MoveIntoCopy (s.copy);
	s.copy->target = NULL;
	s.copy->Inventory = NULL;
	s.copy->tracer = NULL;
	s.copy->master = NULL;
	s.copy->goal = NULL;
	s.copy->SpriteLight.frame = 0;
	s.copy->SpriteRecord.serial = 0;
	return s.copy;
}

void CopyPlayers (FWorld &w)
{
	if (w.players == NULL) w.players = (player_t *)calloc (MAXPLAYERS + 1, sizeof(player_t));
	AActor *const seen = players[consoleplayer].camera;

	// The last one is a dummy
	for (int i = 0; i <= MAXPLAYERS; i++)
	{
		player_t &from = players[i];
		player_t &to = w.players[i];
		if (i == MAXPLAYERS || (!playeringame[i] && i != consoleplayer))
		{
			to.mo = NULL;
			to.camera = NULL;
			continue;
		}
		memcpy ((void *)&to, (const void *)&from, sizeof(player_t));
		to.mo = static_cast<APlayerPawn *>(AddSpecial (w, from.mo));
		to.camera = AddSpecial (w, from.camera);
		// For the skin that it can have
		to.ReadyWeapon = static_cast<AWeapon *>(AddSpecial (w, from.ReadyWeapon));
		to.PendingWeapon = NULL;
		to.PremorphWeapon = NULL;
		to.OldPendingWeapon = NULL;
		to.poisoner = NULL;
		to.attacker = NULL;
		to.ConversationNPC = NULL;
		to.ConversationPC = NULL;
		to.pCorpse = NULL;
		to.pSkullBot = NULL;
		to.pIcon = static_cast<AFloatyIcon *>(AddSpecial (w, from.pIcon));

		// What someone carries is only drawn in their own view.
		if (from.mo == NULL || (from.mo != seen && i != consoleplayer)) continue;
		AActor *owner = to.mo;
		for (AInventory *item = from.mo->Inventory; item != NULL; item = item->Inventory)
		{
			AInventory *copy = static_cast<AInventory *>(AddSpecial (w, item));
			copy->Owner = to.mo;
			owner->Inventory = copy;
			owner = copy;
		}
	}
}

// Nearly all things aren't special, and this finds that out quickly.
inline QWORD SpecialBit (const AActor *thing)
{
	return QWORD (1) << (((size_t)thing >> 4) * 0x9E3779B1u >> 26 & 63);
}

void CopyThings (FWorld &w)
{
	QWORD bits = 0;
	for (unsigned i = 0; i < w.numspecials; i++) bits |= SpecialBit (w.specials[i].original);

	w.things.Clear ();
	w.thinglists.Resize (numsectors);
	for (int i = 0; i < numsectors; i++)
	{
		AActor **link = &w.thinglists[i];
		for (AActor *thing = sectors[i].thinglist; thing != NULL; thing = thing->snext)
		{
			AActor *copy = (bits & SpecialBit (thing)) ? FindSpecial (w, thing) : NULL;
			if (copy == NULL)
			{
				copy = (AActor *)w.things.Next ();
				memcpy ((void *)copy, (const void *)thing, THINGSIZE);
				copy->FixedColormap = thing->FixedColormap;
				SetOriginal (copy, thing);
				MoveIntoCopy (copy);
				copy->Inventory = NULL;
			}
			// Only needed to see if the viewer shot it
			AActor *const target = (thing->flags & MF_MISSILE) ? (AActor *)thing->target : NULL;
			copy->target = target != NULL && (bits & SpecialBit (target)) ? FindSpecial (w, target) : NULL;
			if (thing->player != NULL) copy->player = w.players + (thing->player - players);
			*link = copy;
			link = &copy->snext;
		}
		*link = NULL;
	}
	for (unsigned i = 0; i < w.numspecials; i++)
	{
		const AActor *original = w.specials[i].original;
		w.specials[i].copy->player = original->player != NULL ? w.players + (original->player - players) : NULL;
	}
}

// A light keeps its number in the lists, so those don't have to know which copy is drawn.
void CopyLights (FWorld &w)
{
#ifndef NO_GL
	if (gl_NoLight == NULL)
	{
		gl_NoLight = (ADynamicLight *)calloc (1, sizeof(ADynamicLight));
		gl_NoLight->flags2 = MF2_DORMANT;
	}
	w.lights.Clear ();
	w.lightslots.Resize (gl_NumLightSlots ());
	for (unsigned i = 0; i < w.lightslots.Size (); i++) w.lightslots[i] = gl_NoLight;
	if (!gl_lights) return;

	TThinkerIterator<ADynamicLight> it (STAT_DLIGHT);
	while (ADynamicLight *light = it.Next ())
	{
		const unsigned slot = light->GetSlot ();
		while (slot >= w.lightslots.Size ()) w.lightslots.Push (gl_NoLight);
		AActor *const owner = light->target;
		if (light->owned && owner != NULL && !owner->IsVisibleToPlayer ()) continue;
		ADynamicLight *copy = (ADynamicLight *)w.lights.Next ();
		memcpy ((void *)copy, (const void *)light, sizeof(ADynamicLight));
		copy->target = NULL;
		SetOriginal (copy, owner);
		w.lightslots[slot] = copy;
	}
#endif
}

void CopyParticles (FWorld &w)
{
	w.particles.Clear ();
	for (WORD i = ActiveParticles; i != NO_PARTICLE; i = Particles[i].tnext)
	{
		const unsigned k = w.particles.Push (Particles[i]);
		w.particles[k].tnext = WORD (k + 1);
	}
	if (w.particles.Size () > 0) w.particles.Last ().tnext = NO_PARTICLE;
}

void CopyDecals (FWorld &w, int side)
{
	FChange<DBaseDecal *> first = { side, NULL };
	DBaseDecal **link = &first.state;
	for (const DBaseDecal *decal = sides[side].AttachedDecals; decal != NULL; decal = decal->WallNext)
	{
		DBaseDecal *copy = (DBaseDecal *)w.decals.Next ();
		memcpy ((void *)copy, (const void *)decal, sizeof(DBaseDecal));
		copy->Sector = InCopy (copy->Sector);
		copy->WallPrev = NULL;
		*link = copy;
		link = &copy->WallNext;
	}
	*link = NULL;
	w.sidedecals.Push (first);
}

void CopyWallChanges (FWorld &w)
{
	w.decals.Clear ();
	w.sidedecals.Clear ();
	for (int i = 0; i < numsides; i++)
	{
		if (sides[i].AttachedDecals != NULL) CopyDecals (w, i);
		if (!IsSame (sides[i], SideStates[i])) AddChange (sides[i], i, SideStates, w.sides);
	}
	for (int i = 0; i < numlines; i++)
	{
		if (!IsSame (lines[i], LineStates[i])) AddChange (lines[i], i, LineStates, w.lines);
	}
}

//==========================================================================
//
// Puts the changes into the copied map
//
//==========================================================================

void SetState (sector_t &sec, const FSectorState &s)
{
	sec.floorplane = s.floorplane;
	sec.ceilingplane = s.ceilingplane;
	for (int i = 0; i < 2; i++)
	{
		sec.planes[i] = s.planes[i];
		sec.reflect[i] = s.reflect[i];
	}
	sec.ColorMap = s.ColorMap;
	sec.heightsec = InCopy (s.heightsec);
	sec.FloorSkyBox = CopySkyBox (static_cast<ASkyViewpoint *>(s.skybox[sector_t::floor]));
	sec.CeilingSkyBox = CopySkyBox (static_cast<ASkyViewpoint *>(s.skybox[sector_t::ceiling]));
	sec.bottommap = s.bottommap;
	sec.midmap = s.midmap;
	sec.topmap = s.topmap;
	sec.Flags = s.Flags;
	sec.MoreFlags = s.MoreFlags | (sec.MoreFlags & SECF_DRAWN);
	sec.lightlevel = s.lightlevel;
	sec.special = s.special;
}

void SetState (side_t &side, const FSideState &s)
{
	for (int i = 0; i < 3; i++)
	{
		side_t::part &part = side.textures[i];
		part.xoffset = s.parts[i].xoffset;
		part.yoffset = s.parts[i].yoffset;
		part.xscale = s.parts[i].xscale;
		part.yscale = s.parts[i].yscale;
		if (part.texture != s.parts[i].texture)
		{
			part.texture = s.parts[i].texture;
			ChangedSides[NumChangedSides++ % MAX_CHANGED_SIDES] = &side;
		}
	}
	side.Light = s.Light;
	side.Flags = s.Flags;
}

void SetState (line_t &line, const FLineState &s)
{
	line.flags = s.flags | (line.flags & ML_MAPPED);
	line.special = s.special;
	line.Alpha = s.Alpha;
	memcpy (line.args, s.args, sizeof(line.args));
}

void ShowInterpolation (const FInterpolationCopy &ip, fixed_t frac)
{
	const fixed_t a = ip.before[0] + FixedMul (ip.now[0] - ip.before[0], frac);
	const fixed_t b = ip.before[1] + FixedMul (ip.now[1] - ip.before[1], frac);
	if (ip.type == FInterpolationCopy::Wall)
	{
		side_t &side = MapSides[ip.index];
		side.SetTextureXOffset (ip.part, a);
		side.SetTextureYOffset (ip.part, b);
		return;
	}
	sector_t &sec = MapSectors[ip.index];
	if (ip.type == FInterpolationCopy::Scroll)
	{
		sec.SetXOffset (ip.part, a);
		sec.SetYOffset (ip.part, b);
		return;
	}
	sec.GetSecPlane (ip.part).d = a;
	sec.SetPlaneTexZ (ip.part, b);
	if (level.Has3DFloors) P_RecalculateAttached3DFloors (&sec);
}

void ApplyChanges (FWorld &last, FWorld &w)
{
	// What was between two steps ends where the last one put it. The changes come after that.
	for (unsigned i = 0; i < last.interpolations.Size (); i++) ShowInterpolation (last.interpolations[i], FRACUNIT);
	last.interpolations.Clear ();

	for (unsigned i = 0; i < w.sides.Size (); i++) SetState (MapSides[w.sides[i].index], w.sides[i].state);
	for (unsigned i = 0; i < w.lines.Size (); i++) SetState (MapLines[w.lines[i].index], w.lines[i].state);
	for (unsigned i = 0; i < w.sectors.Size (); i++) SetState (MapSectors[w.sectors[i].index], w.sectors[i].state);
	for (unsigned i = 0; i < w.ffloors.Size (); i++)
	{
		F3DFloor *ffloor = CopiedFFloors[w.ffloors[i].index];
		ffloor->flags = w.ffloors[i].state.flags;
		ffloor->alpha = w.ffloors[i].state.alpha;
		P_Recalculate3DFloors (ffloor->target);
	}
	if (level.Has3DFloors)
	{
		for (unsigned i = 0; i < w.sectors.Size (); i++) P_RecalculateAttached3DFloors (&MapSectors[w.sectors[i].index]);
	}
	w.sides.Clear ();
	w.lines.Clear ();
	w.sectors.Clear ();
	w.ffloors.Clear ();

	for (unsigned i = 0; i < last.sidedecals.Size (); i++) MapSides[last.sidedecals[i].index].AttachedDecals = NULL;
	last.sidedecals.Clear ();
	for (unsigned i = 0; i < w.sidedecals.Size (); i++) MapSides[w.sidedecals[i].index].AttachedDecals = w.sidedecals[i].state;

	for (int i = 0; i < numsectors; i++) MapSectors[i].thinglist = w.thinglists[i];
}

// What the copy was marked with has to be known by the automap, which uses the originals.
void ApplyMarks ()
{
	for (unsigned i = 0; i < MappedLines.Size (); i++) lines[MappedLines[i] - MapLines].flags |= ML_MAPPED;
	for (unsigned i = 0; i < DrawnSubsectors.Size (); i++) subsectors[DrawnSubsectors[i] - MapSubsectors].flags |= SSECF_DRAWN;
	for (unsigned i = 0; i < DrawnSectors.Size (); i++) sectors[DrawnSectors[i] - MapSectors].MoreFlags |= SECF_DRAWN;
	MappedLines.Clear ();
	DrawnSubsectors.Clear ();
	DrawnSectors.Clear ();
}

} // namespace

//==========================================================================
//
//
//
//==========================================================================

WORD R_ActiveParticles () { return !Copied ? ActiveParticles : Worlds[Shown].particles.Size () > 0 ? 0 : NO_PARTICLE; }
int R_WorldNumber () { return Copied ? WorldNumber : gametic; }
unsigned int R_ThingListSerial () { return Copied ? ~WorldNumber : P_ThingListChanges; }
int R_DrawnLevelTime () { return Copied ? Worlds[Shown].leveltime : level.time; }
bool R_WorldIsCopied () { return Copied; }
unsigned int R_NumChangedSides () { return Copied ? NumChangedSides : r_NumChangedSides; }
side_t *R_ChangedSide (unsigned int i) { return (Copied ? ChangedSides : r_ChangedSides)[i % MAX_CHANGED_SIDES]; }

bool R_CanCopyWorld ()
{
	// Polyobjects change vertices and nodes, and camera textures need what others see.
	return sectors != NULL && numnodes > 0 && po_NumPolyobjs == 0 && !FCanvasTextureInfo::IsUsed ();
}

void R_UseOriginalWorld ()
{
	if (Copied)
	{
		ApplyMarks ();
		// The vertex buffer has the heights that were drawn last.
		for (int i = 0; i < numsectors; i++)
		{
			memcpy (sectors[i].vboheight, MapSectors[i].vboheight, sizeof(sectors[i].vboheight));
			memcpy (sectors[i].vboindex, MapSectors[i].vboindex, sizeof(sectors[i].vboindex));
		}
	}
	const bool copied = Copied;
	FreeMap ();
	Copied = Made = Ready = false;
	rsectors = sectors;
	rlines = lines;
	rsides = sides;
	rsegs = segs;
	rsubsectors = subsectors;
	rnodes = nodes;
	rvertexes = vertexes;
	rvalidcount = &validcount;
	rplayers = players;
	rparticles = Particles;
#ifndef NO_GL
	gl_DrawnLights = NULL;
	if (!copied) return;
	gl_ForgetMap ();
	gl_ShowLightLists ();
#endif
}

void R_CopyWorld ()
{
	if (!Made) CopyMap ();
	FWorld &w = Worlds[Shown ^ 1];
	w.numspecials = 0;
	CopyPlayers (w);
	w.quake = players[consoleplayer].camera != NULL ? DEarthquake::StaticGetQuakeIntensity (players[consoleplayer].camera) : 0;
	w.defaultskybox = level.DefaultSkybox;
	w.leveltime = level.time;
	CopyThings (w);
	CopyLights (w);
	CopyParticles (w);
	CopyWallChanges (w);
	for (int i = 0; i < numsectors; i++)
	{
		if (!IsSame (sectors[i], SectorStates[i])) AddChange (sectors[i], i, SectorStates, w.sectors);
	}
	for (unsigned i = 0; i < FFloors.Size (); i++)
	{
		FChange<FFFloorState> change = { (int)i };
		GetState (*FFloors[i], change.state);
		if (memcmp (&FFloorStates[i], &change.state, sizeof(change.state)) == 0) continue;
		FFloorStates[i] = change.state;
		w.ffloors.Push (change);
	}
	interpolator.CopyInterpolations (w.interpolations);
	Ready = true;
}

void R_ShowCopiedWorld ()
{
	if (!Ready) return;
	Ready = false;
	FWorld &last = Worlds[Shown], &w = Worlds[Shown ^ 1];
	ApplyMarks ();
	ApplyChanges (last, w);
	DefaultSkyBox = CopySkyBox (w.defaultskybox);
	UpdateSkyBoxes ();
	Shown ^= 1;
	WorldNumber++;
	const bool first = !Copied;
	Copied = true;
	rsectors = MapSectors;
	rlines = MapLines;
	rsides = MapSides;
	rsegs = MapSegs;
	rsubsectors = MapSubsectors;
	rnodes = MapNodes;
	rvertexes = MapVertexes;
	rvalidcount = &ValidCount;
	rplayers = w.players;
	rparticles = w.particles.Size () > 0 ? &w.particles[0] : NULL;
#ifndef NO_GL
	gl_DrawnLights = w.lightslots.Size () > 0 ? &w.lightslots[0] : &gl_NoLight;
	gl_NumDrawnLights = w.lightslots.Size ();
	if (!first) return;
	gl_ForgetMap ();
	gl_ShowLightLists ();
#endif
}

void R_KeepDrawnPlayers ()
{
	if (!Copied) return;
	for (int i = 0; i < MAXPLAYERS; i++)
	{
		if (!playeringame[i] || rplayers[i].mo == NULL) continue;
		for (int k = 0; k < NUMPSPRITES; k++)
		{
			const pspdef_t &drawn = rplayers[i].psprites[k];
			pspdef_t &psp = players[i].psprites[k];
			psp.oldTick = drawn.oldTick;
			psp.oldSX = drawn.oldSX;
			psp.oldSY = drawn.oldSY;
			psp.nowSX = drawn.nowSX;
			psp.nowSY = drawn.nowSY;
		}
	}
}

void R_InterpolateCopiedWorld (fixed_t frac)
{
	const TArray<FInterpolationCopy> &ips = Worlds[Shown].interpolations;
	for (unsigned i = 0; i < ips.Size (); i++) ShowInterpolation (ips[i], frac);
}

ASkyViewpoint *R_DefaultSkyBox () { return Copied ? DefaultSkyBox : (ASkyViewpoint *)level.DefaultSkybox; }

void R_ForgetSkyBox (ASkyViewpoint *box)
{
	for (unsigned i = 0; i < SkyBoxes.Size (); i++) if (SkyBoxes[i].original == box) SkyBoxes[i].original = NULL;
}

int R_QuakeIntensity (AActor *camera)
{
	if (!Copied) return DEarthquake::StaticGetQuakeIntensity (camera);
	return camera == rplayers[consoleplayer].camera ? Worlds[Shown].quake : 0;
}

AActor *R_OriginalOf (const AActor *thing)
{
	return Copied && thing != NULL ? GetOriginal (thing) : const_cast<AActor *>(thing);
}

AActor *R_LightOwner (ADynamicLight *light)
{
	return Copied ? GetOriginal (light) : (AActor *)light->target;
}

bool R_AreLightsDrawn ()
{
	if (Copied) return Worlds[Shown].lights.Count () > 0;
	TThinkerIterator<ADynamicLight> it (STAT_DLIGHT);
	return it.Next () != NULL;
}

void R_MarkLineMapped (line_t *line)
{
	if (Copied && !(line->flags & ML_MAPPED)) MappedLines.Push (line);
	line->flags |= ML_MAPPED;
}

void R_MarkSubsectorDrawn (subsector_t *sub)
{
	if (Copied && !(sub->flags & SSECF_DRAWN)) DrawnSubsectors.Push (sub);
	sub->flags |= SSECF_DRAWN;
}

void R_MarkSectorDrawn (sector_t *sec)
{
	if (Copied && !(sec->MoreFlags & SECF_DRAWN)) DrawnSectors.Push (sec);
	sec->MoreFlags |= SECF_DRAWN;
}
