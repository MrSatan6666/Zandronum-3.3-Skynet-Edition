/*
** a_dynlight.cpp
** Implements actors representing dynamic lights (hardware independent)
**
**---------------------------------------------------------------------------
** Copyright 2003 Timothy Stump
** Copyright 2005 Christoph Oelckers
** All rights reserved.
**
** Redistribution and use in source and binary forms, with or without
** modification, are permitted provided that the following conditions
** are met:
**
** 1. Redistributions of source code must retain the above copyright
**    notice, this list of conditions and the following disclaimer.
** 2. Redistributions in binary form must reproduce the above copyright
**    notice, this list of conditions and the following disclaimer in the
**    documentation and/or other materials provided with the distribution.
** 3. The name of the author may not be used to endorse or promote products
**    derived from this software without specific prior written permission.
** 4. Full disclosure of the entire project's source code, except for third
**    party libraries is mandatory. (NOTE: This clause is non-negotiable!)
**
** THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
** IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
** OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
** IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
** INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
** NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
** DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
** THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
** (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
** THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
**---------------------------------------------------------------------------
**
*/

#include "templates.h"
#include "m_random.h"
#include "p_local.h"
#include "c_dispatch.h"
#include "g_level.h"
#include "thingdef/thingdef.h"
#include "i_system.h"

// [BB] New #includes.
#include "network.h"

#include "gl/renderer/gl_renderer.h"
#include "gl/data/gl_data.h"
#include "gl/dynlights/gl_dynlight.h"
#include "gl/utility/gl_convert.h"
#include "gl/utility/gl_templates.h"
#include "r_data/colormaps.h"
#include "prefetch.h"
#include "gl/scene/gl_drawinfo.h"
#include "gl/utility/gl_clock.h"
#include <atomic>
#include "r_utility.h"
#include "r_drawworld.h"
#include "d_logicthread.h"
#include "po_man.h"
#include "m_alloc.h"

EXTERN_CVAR (Float, gl_lights_size);
EXTERN_CVAR (Bool, gl_lights_additive);
EXTERN_CVAR(Int, vid_renderer)


//==========================================================================
//
//==========================================================================
DEFINE_CLASS_PROPERTY(type, S, DynamicLight)
{
	PROP_STRING_PARM(str, 0);
	static const char * ltype_names[]={
		"Point","Pulse","Flicker","Sector","RandomFlicker", "ColorPulse", "ColorFlicker", "RandomColorFlicker", NULL};

	static const int ltype_values[]={
		PointLight, PulseLight, FlickerLight, SectorLight, RandomFlickerLight, ColorPulseLight, ColorFlickerLight, RandomColorFlickerLight };

	int style = MatchString(str, ltype_names);
	if (style < 0) I_Error("Unknown light type '%s'", str);
	defaults->lighttype = ltype_values[style];
}

//==========================================================================
//
// Actor classes
//
// For flexibility all functionality has been packed into a single class
// which is controlled by flags
//
//==========================================================================
IMPLEMENT_CLASS (ADynamicLight)
IMPLEMENT_CLASS (AVavoomLight)
IMPLEMENT_CLASS (AVavoomLightWhite)
IMPLEMENT_CLASS (AVavoomLightColor)

void AVavoomLight::BeginPlay ()
{
	// This must not call Super::BeginPlay!
	ChangeStatNum(STAT_DLIGHT);
	if (Sector) z -= Sector->floorplane.ZatPoint(x, y);
	lighttype = PointLight;
}

void AVavoomLightWhite::BeginPlay ()
{
	m_intensity[0] = args[0] * 4;
	args[LIGHT_RED] = 128;
	args[LIGHT_GREEN] = 128;
	args[LIGHT_BLUE] = 128;

	Super::BeginPlay();
}

void AVavoomLightColor::BeginPlay ()
{
	int l_args[5];
	memcpy(l_args, args, sizeof(l_args));
	memset(args, 0, sizeof(args));
	m_intensity[0] = l_args[0] * 4;
	args[LIGHT_RED] = l_args[1] >> 1;
	args[LIGHT_GREEN] = l_args[2] >> 1;
	args[LIGHT_BLUE] = l_args[3] >> 1;

	Super::BeginPlay();
}

static FRandom randLight;

//==========================================================================
//
// Base class
//
//==========================================================================

//==========================================================================
//
//
//
//==========================================================================
void ADynamicLight::Serialize(FArchive &arc)
{
	Super::Serialize (arc);
	arc << lightflags << lighttype;
	arc << m_tickCount << m_currentIntensity;
	arc << m_intensity[0] << m_intensity[1];

	if (lighttype == PulseLight) arc << m_lastUpdate << m_cycler;
	if (arc.IsLoading())
	{
		m_relinkSlot = 0;
		m_lightSlot = 0;
		LinkLight();
	}

}


//==========================================================================
//
//
//
//==========================================================================
void ADynamicLight::BeginPlay()
{
	//Super::BeginPlay();
	ChangeStatNum(STAT_DLIGHT);

	m_intensity[0] = args[LIGHT_INTENSITY];
	m_intensity[1] = args[LIGHT_SECONDARY_INTENSITY];
	m_linkedRadius = 0;
}

//==========================================================================
//
//
//
//==========================================================================
void ADynamicLight::PostBeginPlay()
{
	Super::PostBeginPlay();
	
	if (!(SpawnFlags & MTF_DORMANT))
	{
		Activate (NULL);
	}

	subsector = R_PointInSubsector(x,y);
}


//==========================================================================
//
//
//
//==========================================================================
void ADynamicLight::Activate(AActor *activator)
{
	// [BB] The server never displays dynamic light, so just keep them deactivated.
	if ( NETWORK_GetState( ) == NETSTATE_SERVER )
	{
		flags2 |= MF2_DORMANT;
		return;
	}

	//Super::Activate(activator);
	flags2&=~MF2_DORMANT;	

	m_currentIntensity = float(m_intensity[0]);
	m_tickCount = 0;

	if (lighttype == PulseLight)
	{
		float pulseTime = ANGLE_TO_FLOAT(this->angle) / TICRATE;
		
		m_lastUpdate = level.maptime;
		m_cycler.SetParams(float(m_intensity[1]), float(m_intensity[0]), pulseTime);
		m_cycler.ShouldCycle(true);
		m_cycler.SetCycleType(CYCLE_Sin);
		m_currentIntensity = (BYTE)m_cycler.GetVal();
	}
}


//==========================================================================
//
//
//
//==========================================================================
void ADynamicLight::Deactivate(AActor *activator)
{
	//Super::Deactivate(activator);
	flags2|=MF2_DORMANT;	
}


//==========================================================================
//
//
//
//==========================================================================
void ADynamicLight::Tick()
{
	if (vid_renderer == 0)
	{
		return;
	}
	// A light that's off isn't shown, so there's nothing to do but to find out if its
	// owner is gone. Doing that once in a while is enough. (There can be thousands of
	// these, and it means waiting for the memory of each light and of its owner.)
	if (!IsActive() && ((level.maptime + (unsigned int)((size_t)this >> 8)) & 15) != 0)
	{
		return;
	}
	if (IsOwned())
	{
		if (!target || !target->state)
		{
			this->Destroy();
			return;
		}
		if (target->flags & MF_UNMORPHED) return;
	}

	// Don't bother if the light won't be shown
	if (!IsActive()) return;

	// I am doing this with a type field so that I can dynamically alter the type of light
	// without having to create or maintain multiple objects.
	switch(lighttype)
	{
	case PulseLight:
	{
		float diff = (level.maptime - m_lastUpdate) / (float)TICRATE;
		
		m_lastUpdate = level.maptime;
		m_cycler.Update(diff);
		m_currentIntensity = m_cycler.GetVal();
		break;
	}

	case FlickerLight:
	{
		BYTE rnd = randLight();
		float pct = ANGLE_TO_FLOAT(angle)/360.f;
		
		m_currentIntensity = float(m_intensity[rnd >= pct * 255]);
		break;
	}

	case RandomFlickerLight:
	{
		int flickerRange = m_intensity[1] - m_intensity[0];
		float amt = randLight() / 255.f;
		
		m_tickCount++;
		
		if (m_tickCount > ANGLE_TO_FLOAT(angle))
		{
			m_currentIntensity = float(m_intensity[0] + (amt * flickerRange));
			m_tickCount = 0;
		}
		break;
	}

#if 0
	// These need some more work elsewhere
	case ColorFlickerLight:
	{
		BYTE rnd = randLight();
		float pct = ANGLE_TO_FLOAT(angle)/360.f;
		
		m_currentIntensity = m_intensity[rnd >= pct * 255];
		break;
	}

	case RandomColorFlickerLight:
	{
		int flickerRange = m_intensity[1] - m_intensity[0];
		float amt = randLight() / 255.f;
		
		m_tickCount++;
		
		if (m_tickCount > ANGLE_TO_FLOAT(angle))
		{
			m_currentIntensity = m_intensity[0] + (amt * flickerRange);
			m_tickCount = 0;
		}
		break;
	}
#endif

	case SectorLight:
	{
		float intensity;
		float scale = args[LIGHT_SCALE] / 8.f;
		
		if (scale == 0.f) scale = 1.f;
		
		intensity = Sector->lightlevel * scale;
		intensity = clamp<float>(intensity, 0.f, 255.f);
		
		m_currentIntensity = intensity;
		break;
	}

	case PointLight:
		m_currentIntensity = float(m_intensity[0]);
		break;
	}

	UpdateLocation();
}




//==========================================================================
//
//
//
//==========================================================================
void ADynamicLight::UpdateLocation()
{
	fixed_t oldx=x;
	fixed_t oldy=y;
	float intensity;

	if (IsActive())
	{
		if (target)
		{
			angle_t angle = target->angle>>ANGLETOFINESHIFT;
			PrevX = x = target->x + FixedMul(m_offX, finecosine[angle]) + FixedMul(m_offZ, finesine[angle]);
			PrevY = y = target->y + FixedMul(m_offX, finesine[angle]) - FixedMul(m_offZ, finecosine[angle]);
			PrevZ = z = target->z + m_offY + target->GetBobOffset();
			// Finding the subsector means walking down the BSP tree. This is done
			// at least once per tic for every attached light, so skip it if the
			// light didn't move.
			if (x != oldx || y != oldy || subsector == NULL)
			{
				subsector = R_PointInSubsector(x, y);
				Sector = subsector->sector;
			}
		}


		// The radius being used here is always the maximum possible with the
		// current settings. This avoids constant relinking of flickering lights

		if (lighttype == FlickerLight || lighttype == RandomFlickerLight) 
		{
			intensity = float(m_intensity[1]);
		}
		else
		{
			intensity = m_currentIntensity;
		}

		// [AK] Take care of gl_lights_size and ZADF_FORCE_VIDEO_DEFAULTS.
		OVERRIDE_LIGHTS_SIZE_IF_NECESSARY

		radius = FLOAT2FIXED(intensity * 2.0f * gl_lights_size);

		// Relinking is expensive. If the light only got a bit smaller (e.g. animations
		// that use different lights for each frame) the old lists can be kept. They then
		// contain a few surfaces too many, but everything that uses them checks the
		// real distance and radius anyway.
		if (x!=oldx || y!=oldy || radius > m_linkedRadius || radius < m_linkedRadius / 2) 
		{
			// Update the light lists, but only when the next frame is drawn: a
			// light can move several times before that (several tics per frame,
			// and state changes of its actor within one tic).
			QueueRelink();
		}
	}
}


//==========================================================================
//
//
//
//==========================================================================
void ADynamicLight::SetOffset(fixed_t x, fixed_t y, fixed_t z)
{
	m_offX = x;
	m_offY = y;
	m_offZ = z;
	UpdateLocation();
}


//==========================================================================
//
// Nearly all the time for ticking a light is spent on waiting for the memory
// of the light and of its owner, see DThinker::TickLights.
//
//==========================================================================

void ADynamicLight::PrefetchLight() const
{
	PREFETCH_MEMORY(&ObjectFlags);
	PREFETCH_MEMORY(&x);
	PREFETCH_MEMORY(&flags2);
	PREFETCH_MEMORY(&PrevX);
	PREFETCH_MEMORY(&Sector);
	PREFETCH_MEMORY(&target);
	PREFETCH_MEMORY(&m_linkedRadius);
	PREFETCH_MEMORY(&m_intensity[1]);
	PREFETCH_MEMORY(&owned);
}

void ADynamicLight::PrefetchTarget() const
{
	// It isn't read, so it doesn't matter if it has been destroyed.
	const AActor *owner = *(AActor *const *)&target;
	if (owner == NULL) return;
	PREFETCH_MEMORY(&owner->ObjectFlags);
	PREFETCH_MEMORY(&owner->x);
	PREFETCH_MEMORY(&owner->flags);
	PREFETCH_MEMORY(&owner->state);
}


//==========================================================================
//
// Does what Spawn does, as far as it matters for a light that takes its
// position from its owner. It isn't linked into a sector, because nothing
// looks for it there, and all that goes through the sector's actors would
// have to skip it. It has no network ID, either.
//
//==========================================================================

ADynamicLight *ADynamicLight::SpawnAttached(AActor *owner)
{
	ADynamicLight *light = static_cast<ADynamicLight *>(RUNTIME_CLASS(ADynamicLight)->CreateNew());

	light->EffectSlot = 0;
	light->ConversationRoot = -1;
	light->Conversation = NULL;
	light->x = light->PrevX = light->lastX = light->SpawnPoint[0] = owner->x;
	light->y = light->PrevY = light->lastY = light->SpawnPoint[1] = owner->y;
	light->z = light->PrevZ = light->lastZ = owner->z;
	light->picnum.SetInvalid();
	light->health = light->SpawnHealth();
	light->flags |= MF_NOGRAVITY | MF_NOSECTOR;

	FState *st = light->SpawnState;
	light->state = light->InitialState = st;
	light->tics = st->GetTics();
	light->sprite = st->sprite;
	light->frame = st->GetFrame();
	light->renderflags = (light->renderflags & ~RF_FULLBRIGHT) | st->GetFullbright();

	light->touching_sectorlist = NULL;
	light->Sector = light->floorsector = light->ceilingsector = owner->Sector;
	light->AActor::subsector = owner->subsector;
	light->floorz = light->dropoffz = owner->floorz;
	light->ceilingz = owner->ceilingz;
	light->floorpic = owner->Sector->GetTexture(sector_t::floor);
	light->ceilingpic = owner->Sector->GetTexture(sector_t::ceiling);
	light->floorclip = 0;
	light->NetID = 0;
	light->FixedColormap = NOFIXEDCOLORMAP;
	light->target = owner;
	light->owned = true;
	light->BeginPlay();
	return light;
}


//==========================================================================
//
// The target pointer in dynamic lights should never be substituted unless 
// notOld is NULL (which indicates that the object was destroyed by force.)
//
//==========================================================================
size_t ADynamicLight::PointerSubstitution (DObject *old, DObject *notOld)
{
	AActor *saved_target = target;
	size_t ret = Super::PointerSubstitution(old, notOld);
	if (notOld != NULL) target = saved_target;
	return ret;
}

//==========================================================================
//
// The light lists
//
// Each subsector and sidedef has two lists (blended and additive) of the
// lights that may reach it. Each list is an array with the newest light last.
//
// Lights that moved are handled all at once: first they're taken out of
// their old lists, going through each list only once, however many of its
// lights moved. Then they're added to the lists of the surfaces they touch
// now. The lists come out in the same order as if the lights had been taken
// out and put in one after the other.
//
//==========================================================================

#if defined(__SSE__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 1)
#include <xmmintrin.h>
#define LIGHT_PREFETCH(p) _mm_prefetch((const char *)(p), _MM_HINT_T0)
#else
#define LIGHT_PREFETCH(p) (void)0
#endif

struct FLightList
{
	FLightNode *nodes;
	unsigned count, size;
};

struct FLightSlot
{
	unsigned *lists;			// the lists that the light is in
	unsigned count, size;
};

static TArray<FLightList> LightLists;		// subsectors' lists, then sidedefs' lists
static unsigned FirstSideList;
static TArray<FLightSlot> LightSlots;
static TArray<BYTE> SlotRemoved;			// per slot: take its light out of the changed lists
static TArray<unsigned> RemovedSlots;		// where SlotRemoved is set
static TArray<unsigned> DestroyedSlots;		// slots of destroyed lights, can be used again when they're out of the lists
static TArray<unsigned> FreeSlots;
static TArray<unsigned> ChangedLists;
static std::atomic<BYTE> *ListChanged;		// per list: in ChangedLists, or found by one of the threads
static unsigned ListChangedSize;
int gl_numadditivelightnodes;

// M_Realloc counts for the garbage collector, which only the main thread may do.
static void *LightRealloc(void *block, size_t size)
{
	block = realloc(block, size);
	if (block == NULL) I_FatalError("Could not allocate %u bytes for the light lists", (unsigned)size);
	return block;
}

// What the search for touched surfaces needs from the map, in the order it is
// read. It doesn't change during a level, except for polyobject lines.
struct FLightSeg
{
	fixed_t x, y, dx, dy;		// start, and from start to end
	float fx, fy, fdx, fdy;
	float lengthsq;
	int line;					// -1: no wall
	unsigned side;
	int partnersub;				// -1: none
	bool moves;					// has a polyobject's vertex: read the map's
};

struct FLightSubsector
{
	unsigned firstseg, numsegs;
};

static TArray<FLightSeg> LightSegs;
static TArray<FLightSubsector> LightSubsectors;
static unsigned LightMapCount;				// changes with the map

// Which subsectors and lines the current light has been checked with. Each thread needs its own.
struct FLightVisits
{
	unsigned *subs, *lines;
	unsigned count, map;

	// Must be called before each light.
	void Next()
	{
		if (map != LightMapCount || ++count == 0)
		{
			subs = (unsigned *)LightRealloc(subs, (numsubsectors + 1) * sizeof(unsigned));
			lines = (unsigned *)LightRealloc(lines, (numlines + 1) * sizeof(unsigned));
			memset(subs, 0, numsubsectors * sizeof(unsigned));
			memset(lines, 0, numlines * sizeof(unsigned));
			map = LightMapCount;
			count = 1;
		}
	}
};
static thread_local FLightVisits LightVisits;

// The level that all this is for
static unsigned LightLevelGen;
static subsector_t *LightLevelSubsectors;
static seg_t *LightLevelSegs;
static side_t *LightLevelSides;

unsigned gl_NumLightSlots()
{
	return LightSlots.Size();
}

ADynamicLight **gl_DrawnLights;
unsigned gl_NumDrawnLights;
ADynamicLight *gl_NoLight;

unsigned ADynamicLight::GetSlot()
{
	if (m_lightSlot == 0)
	{
		unsigned slot;
		if (!FreeSlots.Pop(slot))
		{
			FLightSlot ls = { NULL, 0, 0 };
			slot = LightSlots.Push(ls);
			SlotRemoved.Push(false);
		}
		m_lightSlot = slot + 1;
	}
	return m_lightSlot - 1;
}

static void SetLightSegGeometry(FLightSeg &ls, const seg_t *seg)
{
	ls.x = seg->v1->x;
	ls.y = seg->v1->y;
	ls.dx = seg->v2->x - seg->v1->x;
	ls.dy = seg->v2->y - seg->v1->y;
	ls.fx = FIXED2FLOAT(ls.x);
	ls.fy = FIXED2FLOAT(ls.y);
	ls.fdx = FIXED2FLOAT(ls.dx);
	ls.fdy = FIXED2FLOAT(ls.dy);
	ls.lengthsq = ls.fdx * ls.fdx + ls.fdy * ls.fdy;
}

//==========================================================================
//
// Starts over if this is a new level. Its subsectors and sidedefs have no
// lights yet, and those of the old one are gone.
//
//==========================================================================

static void CheckLightLevel()
{
	if (LightLevelGen == PointInSubsectorGen && LightLevelSubsectors == subsectors &&
		LightLevelSegs == segs && LightLevelSides == sides) return;
	LightLevelGen = PointInSubsectorGen;
	LightLevelSubsectors = subsectors;
	LightLevelSegs = segs;
	LightLevelSides = sides;

	for (unsigned i = 0; i < LightLists.Size(); i++)
	{
		free(LightLists[i].nodes);
	}
	FirstSideList = 2 * numsubsectors;
	LightLists.Resize(2 * (numsubsectors + numsides));
	if (LightLists.Size() > 0) memset(&LightLists[0], 0, LightLists.Size() * sizeof(FLightList));
	if (ListChangedSize < LightLists.Size())
	{
		delete[] ListChanged;
		ListChanged = NULL;
		ListChangedSize = 0;
		ListChanged = new std::atomic<BYTE>[LightLists.Size()];
		ListChangedSize = LightLists.Size();
	}
	for (unsigned i = 0; i < ListChangedSize; i++) ListChanged[i].store(false, std::memory_order_relaxed);
	ChangedLists.Clear();
	gl_numadditivelightnodes = 0;

	for (unsigned i = 0; i < LightSlots.Size(); i++) LightSlots[i].count = 0;
	for (unsigned i = 0; i < RemovedSlots.Size(); i++) SlotRemoved[RemovedSlots[i]] = false;
	for (unsigned i = 0; i < DestroyedSlots.Size(); i++) FreeSlots.Push(DestroyedSlots[i]);
	RemovedSlots.Clear();
	DestroyedSlots.Clear();

	TArray<BYTE> polyvertex;
	polyvertex.Resize(numvertexes);
	if (numvertexes > 0) memset(&polyvertex[0], 0, numvertexes);
	for (int i = 0; polyobjs != NULL && i < po_NumPolyobjs; i++)
	{
		for (unsigned j = 0; j < polyobjs[i].Vertices.Size(); j++)
		{
			const size_t v = polyobjs[i].Vertices[j] - vertexes;
			if (v < (size_t)numvertexes) polyvertex[(unsigned)v] = true;
		}
	}

	LightSegs.Resize(numsegs);
	for (int i = 0; i < numsegs; i++)
	{
		const seg_t *seg = &segs[i];
		FLightSeg &ls = LightSegs[i];
		SetLightSegGeometry(ls, seg);
		const bool wall = seg->sidedef != NULL && seg->linedef != NULL;
		ls.line = wall ? int(seg->linedef - lines) : -1;
		ls.side = wall ? unsigned(seg->sidedef - sides) : 0;
		ls.partnersub = seg->PartnerSeg != NULL && seg->PartnerSeg->Subsector != NULL ? int(seg->PartnerSeg->Subsector - subsectors) : -1;
		const size_t v1 = seg->v1 - vertexes, v2 = seg->v2 - vertexes;
		ls.moves = v1 >= (size_t)numvertexes || v2 >= (size_t)numvertexes || polyvertex[(unsigned)v1] || polyvertex[(unsigned)v2];
	}
	LightSubsectors.Resize(numsubsectors);
	for (int i = 0; i < numsubsectors; i++)
	{
		LightSubsectors[i].numsegs = subsectors[i].numlines;
		LightSubsectors[i].firstseg = subsectors[i].numlines > 0 ? unsigned(subsectors[i].firstline - segs) : 0;
	}
	LightMapCount++;
}

static inline void MarkListChanged(unsigned l)
{
	if (!ListChanged[l].load(std::memory_order_relaxed))
	{
		ListChanged[l].store(true, std::memory_order_relaxed);
		ChangedLists.Push(l);
	}
}

// The light will be taken out of its lists by RemoveMarkedLights.
static void MarkLightRemoved(unsigned slot)
{
	FLightSlot &ls = LightSlots[slot];
	if (ls.count == 0) return;
	for (unsigned i = 0; i < ls.count; i++) MarkListChanged(ls.lists[i]);
	ls.count = 0;
	SlotRemoved[slot] = true;
	RemovedSlots.Push(slot);
}

// Takes the marked lights out of a list. Returns how many there were.
static unsigned RemoveFromList(FLightList &list, const BYTE *removed)
{
	FLightNode *nodes = list.nodes;
	unsigned n = 0;
	while (n < list.count && !removed[nodes[n].slot]) n++;
	// Lights move down in the array. nextLight stays: it's the same for each place.
	for (unsigned k = n; k < list.count; k++)
	{
		const unsigned slot = nodes[k].slot;
		nodes[n].lightsource = nodes[k].lightsource;
		nodes[n].slot = slot;
		n += !removed[slot];
	}
	const unsigned count = list.count - n;
	list.count = n;
	return count;
}

static inline void AddToList(FLightList &list, ADynamicLight *light, unsigned slot)
{
	if (list.count == list.size)
	{
		list.size = list.size > 0 ? list.size * 2 : 4;
		list.nodes = (FLightNode *)LightRealloc(list.nodes, list.size * sizeof(FLightNode));
		for (unsigned i = 0; i < list.size; i++) list.nodes[i].nextLight = i > 0 ? &list.nodes[i - 1] : NULL;
	}
	FLightNode &node = list.nodes[list.count++];
	node.lightsource = light;
	node.slot = slot;
}

// Shows a changed list to the renderer.
static inline void FinishList(unsigned l)
{
	FLightList &list = LightLists[l];
	FLightNode *head = list.count > 0 ? list.nodes + list.count - 1 : NULL;
	if (l < FirstSideList) rsubsectors[l >> 1].lighthead[l & 1] = head;
	else rsides[(l - FirstSideList) >> 1].lighthead[l & 1] = head;
	ListChanged[l].store(false, std::memory_order_relaxed);
}

void gl_ShowLightLists()
{
	if (LightLevelSubsectors != subsectors || LightLists.Size() != 2u * (numsubsectors + numsides)) return;
	for (unsigned l = 0; l < LightLists.Size(); l++)
	{
		const FLightList &list = LightLists[l];
		FLightNode *head = list.count > 0 ? list.nodes + list.count - 1 : NULL;
		if (l < FirstSideList) rsubsectors[l >> 1].lighthead[l & 1] = head;
		else rsides[(l - FirstSideList) >> 1].lighthead[l & 1] = head;
	}
}

static void ForgetRemovedSlots()
{
	for (unsigned i = 0; i < RemovedSlots.Size(); i++) SlotRemoved[RemovedSlots[i]] = false;
	RemovedSlots.Clear();
	for (unsigned i = 0; i < DestroyedSlots.Size(); i++) FreeSlots.Push(DestroyedSlots[i]);
	DestroyedSlots.Clear();
}

static void RemoveMarkedLights()
{
	if (RemovedSlots.Size() > 0)
	{
		const BYTE *removed = &SlotRemoved[0];
		for (unsigned i = 0; i < ChangedLists.Size(); i++)
		{
			if (i + 8 < ChangedLists.Size()) LIGHT_PREFETCH(&LightLists[ChangedLists[i + 8]]);
			if (i + 2 < ChangedLists.Size())
			{
				const FLightNode *next = LightLists[ChangedLists[i + 2]].nodes;
				LIGHT_PREFETCH(next);
				LIGHT_PREFETCH((const char *)next + 64);
			}
			const unsigned l = ChangedLists[i];
			const unsigned n = RemoveFromList(LightLists[l], removed);
			if (l & 1) gl_numadditivelightnodes -= n;
		}
	}
	ForgetRemovedSlots();
}

// Shows the changed lists to the renderer.
static void FinishChangedLists()
{
	for (unsigned i = 0; i < ChangedLists.Size(); i++) FinishList(ChangedLists[i]);
	ChangedLists.Clear();
}

//==========================================================================
//
// Collect all touched sidedefs and subsectors
// to sidedefs and sector parts.
//
//==========================================================================

// What's needed of a light that must be linked again
struct FMovedLight
{
	ADynamicLight *light;
	unsigned slot;
	fixed_t x, y, radius;
	unsigned additive;
};

struct FLightCollector
{
	FLightSlot *slot;			// gets the lists
	FLightVisits *visits;
	fixed_t x, y;
	float fx, fy;
	float radiussq;
	unsigned additive;

	void AddTo(unsigned l)
	{
		FLightSlot &ls = *slot;
		if (ls.count == ls.size)
		{
			ls.size = ls.size > 0 ? ls.size * 2 : 16;
			ls.lists = (unsigned *)LightRealloc(ls.lists, ls.size * sizeof(unsigned));
		}
		ls.lists[ls.count++] = l;
	}

	// The light's squared distance to a line
	float DistToSeg(const FLightSeg &seg) const
	{
		float u = (FIXED2FLOAT(x - seg.x) * seg.fdx + FIXED2FLOAT(y - seg.y) * seg.fdy) / seg.lengthsq;
		if (u < 0.f) u = 0.f; // clamp the test point to the line segment
		if (u > 1.f) u = 1.f;

		float px = seg.fx + (u * seg.fdx);
		float py = seg.fy + (u * seg.fdy);

		px -= fx;
		py -= fy;

		return (px*px) + (py*py);
	}

	void Collect(unsigned s)
	{
		visits->subs[s] = visits->count;
		AddTo(2 * s + additive);

		const unsigned first = LightSubsectors[s].firstseg, last = first + LightSubsectors[s].numsegs;
		for (unsigned i = first; i < last; i++)
		{
			const FLightSeg *seg = &LightSegs[i];
			FLightSeg moved;
			if (seg->moves)
			{
				moved = *seg;
				SetLightSegGeometry(moved, &segs[i]);
				seg = &moved;
			}

			if (seg->line >= 0 && visits->lines[seg->line] != visits->count)
			{
				// light is in front of the seg
				if (DMulScale32 (y-seg->y, seg->dx, seg->x-x, seg->dy) <=0)
				{
					visits->lines[seg->line] = visits->count;
					AddTo(FirstSideList + 2 * seg->side + additive);
				}
			}

			if (seg->partnersub >= 0 && visits->subs[seg->partnersub] != visits->count)
			{
				// check distance from x/y to seg and if within radius add opposing subsector (lather/rinse/repeat)
				if (DistToSeg(*seg) <= radiussq) Collect(seg->partnersub);
			}
		}
	}
};

//==========================================================================
//
// Link lights into the world
//
//==========================================================================

// Finds the lists of a light. They're stored in its slot, which must be empty.
static void FindLists(const FMovedLight &moved, FLightVisits &visits)
{
	if (moved.radius <= 0) return;
	subsector_t *subSec = R_PointInSubsector(moved.x, moved.y);
	if (subSec == NULL) return;

	// passing in radius*radius allows us to do a distance check without any calls to sqrtf
	const float fradius = FIXED2FLOAT(moved.radius);
	FLightCollector c;
	c.slot = &LightSlots[moved.slot];
	c.visits = &visits;
	c.x = moved.x;
	c.y = moved.y;
	c.fx = FIXED2FLOAT(moved.x);
	c.fy = FIXED2FLOAT(moved.y);
	c.radiussq = fradius * fradius;
	c.additive = moved.additive;
	visits.Next();
	c.Collect(unsigned(subSec - subsectors));
}

//==========================================================================
//
// In a big fight there are thousands of lights that move all the time, each
// in dozens of lists. For so many, several threads share the work: at first
// they find the lists for some of the lights each, and then each one changes
// some of the lists. Every list gets its lights in the same order as if this
// was done by one thread.
//
//==========================================================================

struct FLinkLightsJob
{
	enum
	{
		MINLIGHTS = 512,		// less aren't worth it
		CHUNK = 64,				// so many lights at a time
		GROUPS = 32,			// the lists are divided into so many groups ...
		GROUPSHIFT = 6,			// ... by turns, always this many (as a shift) in a row
	};

	// What the lights of a chunk add to the lists, sorted by group
	struct FEntry
	{
		unsigned list;
		unsigned light;
	};
	struct FChunk
	{
		FEntry *entries;
		unsigned size;
		unsigned start[GROUPS + 1];
	};

	const FMovedLight *lights;
	const BYTE *removed;
	FChunk *chunks;
	unsigned numlights, numchunks;
	int additive[GROUPS];		// how many additive lights were added to the lists of a group

	static unsigned Group(unsigned l) { return (l >> GROUPSHIFT) % GROUPS; }

	static void MarkList(unsigned l)
	{
		if (!ListChanged[l].load(std::memory_order_relaxed)) ListChanged[l].store(true, std::memory_order_relaxed);
	}

	void FindChunk(unsigned c)
	{
		FLightVisits &visits = LightVisits;
		FChunk &chunk = chunks[c];
		const unsigned first = c * CHUNK, last = MIN<unsigned>(first + CHUNK, numlights);
		unsigned count[GROUPS] = { 0 }, total = 0;

		for (unsigned i = first; i < last; i++)
		{
			FLightSlot &slot = LightSlots[lights[i].slot];
			for (unsigned k = 0; k < slot.count; k++) MarkList(slot.lists[k]);
			slot.count = 0;
			FindLists(lights[i], visits);
			for (unsigned k = 0; k < slot.count; k++)
			{
				MarkList(slot.lists[k]);
				count[Group(slot.lists[k])]++;
			}
			total += slot.count;
		}
		if (total > chunk.size)
		{
			chunk.size = total + total / 2;
			chunk.entries = (FEntry *)LightRealloc(chunk.entries, chunk.size * sizeof(FEntry));
		}
		unsigned pos[GROUPS];
		chunk.start[0] = 0;
		for (unsigned g = 0; g < GROUPS; g++)
		{
			pos[g] = chunk.start[g];
			chunk.start[g + 1] = chunk.start[g] + count[g];
		}
		for (unsigned i = first; i < last; i++)
		{
			const FLightSlot &slot = LightSlots[lights[i].slot];
			for (unsigned k = 0; k < slot.count; k++)
			{
				FEntry &e = chunk.entries[pos[Group(slot.lists[k])]++];
				e.list = slot.lists[k];
				e.light = i;
			}
		}
	}

	void ChangeGroup(unsigned g)
	{
		const unsigned numlists = LightLists.Size(), step = 1u << GROUPSHIFT;
		int added = 0;

		for (unsigned from = g * step; from < numlists; from += GROUPS * step)
		{
			const unsigned to = MIN(from + step, numlists);
			for (unsigned l = from; l < to; l++)
			{
				if (!ListChanged[l].load(std::memory_order_relaxed)) continue;
				const unsigned n = RemoveFromList(LightLists[l], removed);
				if (l & 1) added -= n;
			}
		}
		for (unsigned c = 0; c < numchunks; c++)
		{
			const FChunk &chunk = chunks[c];
			for (unsigned i = chunk.start[g]; i < chunk.start[g + 1]; i++)
			{
				const FEntry &e = chunk.entries[i];
				AddToList(LightLists[e.list], lights[e.light].light, lights[e.light].slot);
				added += e.list & 1;
			}
		}
		for (unsigned from = g * step; from < numlists; from += GROUPS * step)
		{
			const unsigned to = MIN(from + step, numlists);
			for (unsigned l = from; l < to; l++)
			{
				if (ListChanged[l].load(std::memory_order_relaxed)) FinishList(l);
			}
		}
		additive[g] = added;
	}

	static void FindFunc(void *job, unsigned from, unsigned to)
	{
		for (unsigned i = from; i < to; i++) ((FLinkLightsJob *)job)->FindChunk(i);
	}
	static void ChangeFunc(void *job, unsigned from, unsigned to)
	{
		for (unsigned i = from; i < to; i++) ((FLinkLightsJob *)job)->ChangeGroup(i);
	}

	void Run()
	{
		static FChunk *allchunks;
		static unsigned numallchunks;

		numchunks = (numlights + CHUNK - 1) / CHUNK;
		if (numchunks > numallchunks)
		{
			allchunks = (FChunk *)LightRealloc(allchunks, numchunks * sizeof(FChunk));
			memset(allchunks + numallchunks, 0, (numchunks - numallchunks) * sizeof(FChunk));
			numallchunks = numchunks;
		}
		chunks = allchunks;
		gl_RunParallel(numchunks, 1, FindFunc, this);
		gl_RunParallel(GROUPS, 1, ChangeFunc, this);
		for (unsigned g = 0; g < GROUPS; g++) gl_numadditivelightnodes += additive[g];
	}
};

//==========================================================================
//
// Link lights into the world
//
//==========================================================================

static void LinkLights(ADynamicLight **lights, unsigned count)
{
	static TArray<FMovedLight> Moved;

	CheckLightLevel();
	const bool parallel = count >= FLinkLightsJob::MINLIGHTS && gl_CanRunParallel();
	Moved.Resize(count);
	for (unsigned i = 0; i < count; i++)
	{
		if (i + 12 < count)
		{
			const ADynamicLight *next = lights[i + 12];
			LIGHT_PREFETCH(&next->m_lightSlot);
			LIGHT_PREFETCH(&next->x);
			LIGHT_PREFETCH(&next->radius);
			LIGHT_PREFETCH(&next->flags4);
		}
		if (!parallel && i + 6 < count && lights[i + 6]->m_lightSlot != 0) LIGHT_PREFETCH(LightSlots[lights[i + 6]->m_lightSlot - 1].lists);
		ADynamicLight *light = lights[i];
		if (light->m_lightSlot == 0) light->GetSlot();
		else if (parallel)
		{
			// The lists that it was in are marked by FindChunk.
			SlotRemoved[light->m_lightSlot - 1] = true;
			RemovedSlots.Push(light->m_lightSlot - 1);
		}
		else MarkLightRemoved(light->m_lightSlot - 1);

		FMovedLight &moved = Moved[i];
		moved.light = light;
		moved.slot = light->m_lightSlot - 1;
		moved.x = light->x;
		moved.y = light->y;
		moved.radius = light->radius;
		moved.additive = (light->flags4&MF4_ADDITIVE) || gl_lights_additive;
		light->m_linkedRadius = light->radius;
	}

	if (parallel)
	{
		FLinkLightsJob job;
		job.lights = &Moved[0];
		job.numlights = count;
		job.removed = &SlotRemoved[0];
		job.Run();
		ForgetRemovedSlots();
		ChangedLists.Clear();
		return;
	}

	RemoveMarkedLights();
	for (unsigned i = 0; i < count; i++)
	{
		const FMovedLight &moved = Moved[i];
		FindLists(moved, LightVisits);
		const FLightSlot &slot = LightSlots[moved.slot];
		for (unsigned k = 0; k < slot.count; k++)
		{
			const unsigned l = slot.lists[k];
			AddToList(LightLists[l], moved.light, moved.slot);
			gl_numadditivelightnodes += moved.additive;
			MarkListChanged(l);
		}
	}
	FinishChangedLists();
}

void ADynamicLight::LinkLight()
{
	ADynamicLight *self = this;
	LinkLights(&self, 1);
}


//==========================================================================
//
// Takes the light out of the lists. That's done before the next frame is
// drawn, together with the lights that moved. Until then nothing reads them.
//
//==========================================================================
void ADynamicLight::UnlinkLight ()
{
	if (owned && target != NULL)
	{
		// Delete reference in owning actor
		for(int c=target->dynamiclights.Size()-1; c>=0; c--)
		{
			if (target->dynamiclights[c] == this)
			{
				target->dynamiclights.Delete(c);
				break;
			}
		}
	}
	if (m_lightSlot != 0)
	{
		MarkLightRemoved(m_lightSlot - 1);
		DestroyedSlots.Push(m_lightSlot - 1);
		m_lightSlot = 0;
	}
}

//==========================================================================
//
// Lights that moved are relinked once before a frame is drawn. Only the
// renderer uses the light lists, and only the main thread changes them:
// gl_LinkQueuedLights is called before the scene is set up.
//
//==========================================================================

static TArray<ADynamicLight *> RelinkQueue;

void ADynamicLight::QueueRelink()
{
	if (m_relinkSlot == 0) m_relinkSlot = RelinkQueue.Push(this) + 1;
}

void ADynamicLight::DequeueRelink()
{
	if (m_relinkSlot == 0) return;
	const unsigned i = m_relinkSlot - 1;
	ADynamicLight *last = RelinkQueue.Last();
	RelinkQueue[i] = last;
	last->m_relinkSlot = i + 1;
	RelinkQueue.Pop();
	m_relinkSlot = 0;
}

bool gl_LinkQueuedLights()
{
	// The game moves them right now, and what's drawn doesn't change meanwhile.
	if (D_StepIsRunning()) return false;

	// With lights off, nothing reads the lists. They're updated when lights are turned on again.
	const unsigned count = gl_lights ? RelinkQueue.Size() : 0;
	if (count == 0 && DestroyedSlots.Size() == 0) return false;
	LightLinking.Clock();
	for (unsigned i = 0; i < count; i++) RelinkQueue[i]->m_relinkSlot = 0;
	LinkLights(count > 0 ? &RelinkQueue[0] : NULL, count);
	if (count > 0) RelinkQueue.Clear();
	LightLinking.Unclock();
	return true;
}

void ADynamicLight::Destroy()
{
	DequeueRelink();
	UnlinkLight();
	Super::Destroy();
}


//==========================================================================
//
// Needed for garbage collection
//
//==========================================================================

size_t AActor::PropagateMark()
{
	for (unsigned i=0; i<dynamiclights.Size(); i++)
	{
		GC::Mark(dynamiclights[i]);
	}
	return Super::PropagateMark();
}



CCMD(listlights)
{
	int walls, sectors;
	int allwalls=0, allsectors=0;
	int i=0;
	ADynamicLight * dl;
	TThinkerIterator<ADynamicLight> it;

	while ((dl=it.Next()))
	{
		walls=0;
		sectors=0;
		Printf("%s at (%f, %f, %f), color = 0x%02x%02x%02x, radius = %f ",
			dl->target? dl->target->GetClass()->TypeName.GetChars() : dl->GetClass()->TypeName.GetChars(),
			FIXED2FLOAT(dl->x), FIXED2FLOAT(dl->y), FIXED2FLOAT(dl->z), dl->args[LIGHT_RED], 
			dl->args[LIGHT_GREEN], dl->args[LIGHT_BLUE], FIXED2FLOAT(dl->radius));
		i++;

		if (dl->target)
		{
			FTextureID spr = gl_GetSpriteFrame(dl->target->sprite, dl->target->frame, 0, 0, NULL);
			Printf(", frame = %s ", TexMan[spr]->Name);
		}


		if (dl->m_lightSlot != 0)
		{
			const FLightSlot &ls = LightSlots[dl->m_lightSlot - 1];
			for (unsigned k = 0; k < ls.count; k++)
			{
				if (ls.lists[k] < FirstSideList) sectors++;
				else walls++;
			}
			allwalls += walls;
			allsectors += sectors;
		}

		Printf("- %d walls, %d subsectors\n", walls, sectors);

	}
	Printf("%i dynamic lights, %d walls, %d subsectors\n\n\n", i, allwalls, allsectors);
}

CCMD(listsublights)
{
	gl_LinkQueuedLights();
	for(int i=0;i<numsubsectors;i++)
	{
		subsector_t *sub = &subsectors[i];
		int lights = 0;
		int addlights = 0;

		FLightNode * node = sub->lighthead[0];
		while (node != NULL)
		{
			lights++;
			node = node->nextLight;
		}

		node = sub->lighthead[1];
		while (node != NULL)
		{
			addlights++;
			node = node->nextLight;
		}
		Printf(PRINT_LOG, "Subsector %d - %d lights, %d additive lights\n", i, lights, addlights);
	}
}

