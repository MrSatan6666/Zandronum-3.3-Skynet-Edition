/*
** gl_light.cpp
** Light level / fog management / dynamic lights
**
**---------------------------------------------------------------------------
** Copyright 2002-2005 Christoph Oelckers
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
** 4. When not used as part of GZDoom or a GZDoom derivative, this code will be
**    covered by the terms of the GNU Lesser General Public License as published
**    by the Free Software Foundation; either version 2.1 of the License, or (at
**    your option) any later version.
** 5. Full disclosure of the entire project's source code, except for third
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

#include <atomic>
#include <vector>
#include "gl/system/gl_system.h"
#include "c_dispatch.h"
#include "p_local.h"
#include "r_drawworld.h"
#include "p_effect.h"
#include "vectors.h"
#include "gl/gl_functions.h"
#include "g_level.h"

#include "gl/system/gl_cvars.h"
#include "gl/renderer/gl_renderer.h"
#include "gl/renderer/gl_lightdata.h"
#include "gl/data/gl_data.h"
#include "gl/dynlights/gl_dynlight.h"
#include "gl/scene/gl_drawinfo.h"
#include "gl/scene/gl_portal.h"
#include "gl/shaders/gl_shader.h"
#include "gl/textures/gl_material.h"
#include <float.h>


//==========================================================================
//
// Gets the light for a sprite - takes dynamic lights into account
//
//==========================================================================

//==========================================================================
//
// A subsector's lights for sprites, made once per viewpoint. With hundreds
// of lights in an area (a fireball storm) every sprite there went through
// all of them in the linked lists, reading each light object. The list here
// has what that loop reads, in the same order, so the result is the same to
// the last bit; and most lights are out of reach, which a cheap check finds.
//
//==========================================================================

struct FSpriteLightEntry
{
	fixed_t x, y, z;
	float radius;
	float r, g, b;
	AActor *target;		// for lights that don't light their owner, else NULL
};

// Each thread that makes lists has its own.
struct FSpriteLightStore
{
	TArray<FSpriteLightEntry> entries;
	TArray<unsigned> cells;
	TArray<unsigned> cellitems;
	TArray<unsigned> pos;	// only for MakeSpriteLightGrid

	void Clear()
	{
		entries.Clear();
		cells.Clear();
		cellitems.Clear();
	}
};

struct FSubsectorSpriteLights
{
	unsigned frame;
	const FSpriteLightStore *store;
	unsigned start, count;
	// With many lights, a grid over them: each cell lists the lights that
	// can reach into it, in list order (see MakeSpriteLightGrid).
	int gw, gh;				// 0: no grid
	float x0, y0, cellsize;
	unsigned cells;			// into the store's cells: gw*gh+1 offsets into its cellitems
};

static TArray<FSpriteLightEntry> SpriteLights;		// by light slot, see SpriteLightStates
static std::vector<std::atomic<BYTE> > SpriteLightStates;	// by light slot
enum
{
	SPRITELIGHT_NOTYET,
	SPRITELIGHT_VALID,
	SPRITELIGHT_NONE
};

static TArray<FSubsectorSpriteLights> SpriteLightSubsectors;
static TArray<FSpriteLightStore *> SpriteLightStores;	// the first one is for the main thread, they are never deleted
static unsigned SpriteLightFrame;

enum
{
	SPRITELIGHT_GRIDMIN = 24,		// lights in a subsector before a grid is made
	SPRITELIGHT_GRIDMAXCELLS = 64	// cells per side at most
};

// Light boxes are made this much bigger, so that rounding can't leave out a
// light the distance check would let through.
static const float SPRITELIGHT_MARGIN = 4.f;

static inline float SpriteLightReach(float radius)
{
	return radius * 1.001f + 1.f;
}

static void MakeSpriteLightGrid(FSubsectorSpriteLights &sl, FSpriteLightStore &store)
{
	sl.gw = sl.gh = 0;
	if (sl.count < SPRITELIGHT_GRIDMIN) return;
	float x0 = FLT_MAX, y0 = FLT_MAX, x1 = -FLT_MAX, y1 = -FLT_MAX, maxreach = 0;
	for (unsigned i = 0; i < sl.count; i++)
	{
		const FSpriteLightEntry &e = store.entries[sl.start + i];
		const float r = SpriteLightReach(e.radius) + SPRITELIGHT_MARGIN;
		const float lx = FIXED2FLOAT(e.x), ly = FIXED2FLOAT(e.y);
		x0 = MIN(x0, lx - r); x1 = MAX(x1, lx + r);
		y0 = MIN(y0, ly - r); y1 = MAX(y1, ly + r);
		maxreach = MAX(maxreach, r);
	}
	float cellsize = MAX(64.f, maxreach);
	cellsize = MAX(cellsize, MAX(x1 - x0, y1 - y0) / SPRITELIGHT_GRIDMAXCELLS);
	const int gw = MIN<int>(SPRITELIGHT_GRIDMAXCELLS, int((x1 - x0) / cellsize) + 1);
	const int gh = MIN<int>(SPRITELIGHT_GRIDMAXCELLS, int((y1 - y0) / cellsize) + 1);

	// Count, then fill: lights go in in list order, so each cell stays in it.
	TArray<unsigned> &pos = store.pos;
	pos.Resize(gw * gh);
	memset(&pos[0], 0, gw * gh * sizeof(unsigned));
	for (int pass = 0; pass < 2; pass++)
	{
		for (unsigned i = 0; i < sl.count; i++)
		{
			const FSpriteLightEntry &e = store.entries[sl.start + i];
			const float r = SpriteLightReach(e.radius) + SPRITELIGHT_MARGIN;
			const float lx = FIXED2FLOAT(e.x), ly = FIXED2FLOAT(e.y);
			const int cx0 = clamp<int>(int((lx - r - x0) / cellsize), 0, gw - 1), cx1 = clamp<int>(int((lx + r - x0) / cellsize), 0, gw - 1);
			const int cy0 = clamp<int>(int((ly - r - y0) / cellsize), 0, gh - 1), cy1 = clamp<int>(int((ly + r - y0) / cellsize), 0, gh - 1);
			for (int cy = cy0; cy <= cy1; cy++)
			{
				for (int cx = cx0; cx <= cx1; cx++)
				{
					if (pass == 0) pos[cy * gw + cx]++;
					else store.cellitems[pos[cy * gw + cx]++] = i;
				}
			}
		}
		if (pass == 0)
		{
			sl.cells = store.cells.Reserve(gw * gh + 1);
			unsigned *cells = &store.cells[sl.cells];
			unsigned total = store.cellitems.Size();
			for (int c = 0; c < gw * gh; c++)
			{
				cells[c] = total;
				total += pos[c];
				pos[c] = cells[c];
			}
			cells[gw * gh] = total;
			store.cellitems.Resize(total);
		}
	}
	sl.gw = gw;
	sl.gh = gh;
	sl.x0 = x0;
	sl.y0 = y0;
	sl.cellsize = cellsize;
}
static unsigned gl_spritelightframe = 1;	// see gl_UpdateSpriteLights

//==========================================================================
//
// [Karto] Sprites are lit at their real position, not the interpolated one,
// so between two tics nothing changes and frames can use the lists of the
// last one. Clients also move things when a packet arrives.
//
//==========================================================================

void gl_UpdateSpriteLights(bool relinked)
{
	OVERRIDE_LIGHTS_SIZE_IF_NECESSARY

	extern unsigned CLIENT_PacketsParsed;
	static int lasttic = -1;
	static unsigned lastpackets;
	static float lastsize, lastintensity;

	if (!relinked && lasttic == R_WorldNumber() && lastpackets == CLIENT_PacketsParsed && lastsize == gl_lights_size && lastintensity == gl_lights_intensity) return;
	lasttic = R_WorldNumber();
	lastpackets = CLIENT_PacketsParsed;
	lastsize = gl_lights_size;
	lastintensity = gl_lights_intensity;
	gl_spritelightframe++;
}

unsigned gl_SpriteLightFrame()
{
	return gl_spritelightframe;
}

// Forgets everything if there's a new viewpoint.
static void StartSpriteLights()
{
	if (SpriteLightSubsectors.Size() != (unsigned)numsubsectors)
	{
		SpriteLightSubsectors.Resize(numsubsectors);
		for (int i = 0; i < numsubsectors; i++) SpriteLightSubsectors[i].frame = 0;
	}
	if (SpriteLightStores.Size() == 0) SpriteLightStores.Push(new FSpriteLightStore);
	if (SpriteLightFrame != gl_spritelightframe)
	{
		const unsigned slots = gl_NumLightSlots();
		if (SpriteLightStates.size() < slots)
		{
			std::vector<std::atomic<BYTE> > states(slots + slots / 2);
			SpriteLightStates.swap(states);
			SpriteLights.Resize(slots + slots / 2);
		}
		for (unsigned i = 0; i < slots; i++) SpriteLightStates[i].store(SPRITELIGHT_NOTYET, std::memory_order_relaxed);
		for (unsigned i = 0; i < SpriteLightStores.Size(); i++) SpriteLightStores[i]->Clear();
		SpriteLightFrame = gl_spritelightframe;
	}
}

// Works out the lights of a subsector that haven't been yet. Each light is worked out once per
// viewpoint, the subsectors copy it. Several threads can do this at the same time.
static void FindSubsectorSpriteLights(const subsector_t *subsec, float lights_size)
{
	for (int j = 0; j < 2; j++)
	{
		for (const FLightNode *node = subsec->lighthead[j]; node != NULL; node = node->nextLight)
		{
			std::atomic<BYTE> &state = SpriteLightStates[node->slot];
			if (state.load(std::memory_order_relaxed) != SPRITELIGHT_NOTYET) continue;

			ADynamicLight *light = node->GetLight();
			const BYTE newstate = (light->flags2 & MF2_DORMANT) ? SPRITELIGHT_NONE : SPRITELIGHT_VALID;
			// Only one thread can get it.
			if (state.exchange(newstate, std::memory_order_relaxed) != SPRITELIGHT_NOTYET) continue;
			if (newstate == SPRITELIGHT_NONE) continue;

			FSpriteLightEntry &e = SpriteLights[node->slot];
			e.x = light->x;
			e.y = light->y;
			e.z = light->z;
			e.radius = light->GetRadius() * lights_size;
			float lr = light->GetRed() / 255.0f * gl_lights_intensity;
			float lg = light->GetGreen() / 255.0f * gl_lights_intensity;
			float lb = light->GetBlue() / 255.0f * gl_lights_intensity;
			if (light->IsSubtractive())
			{
				float bright = FVector3(lr, lg, lb).Length();
				lr = (bright - lr) * -1;
				lg = (bright - lg) * -1;
				lb = (bright - lb) * -1;
			}
			e.r = lr;
			e.g = lg;
			e.b = lb;
			e.target = (light->flags4 & MF4_DONTLIGHTSELF) ? R_LightOwner(light) : NULL;
		}
	}
}

// Makes the list of a subsector. All of its lights must have been worked out.
static void MakeSubsectorSpriteLights(const subsector_t *subsec, FSpriteLightStore &store)
{
	FSubsectorSpriteLights &sl = SpriteLightSubsectors[subsec - rsubsectors];
	sl.store = &store;
	sl.start = store.entries.Size();
	for (int j = 0; j < 2; j++)
	{
		for (const FLightNode *node = subsec->lighthead[j]; node != NULL; node = node->nextLight)
		{
			if (SpriteLightStates[node->slot].load(std::memory_order_relaxed) == SPRITELIGHT_VALID) store.entries.Push(SpriteLights[node->slot]);
		}
	}
	sl.count = store.entries.Size() - sl.start;
	MakeSpriteLightGrid(sl, store);
	sl.frame = gl_spritelightframe;
}

static const FSubsectorSpriteLights &GetSubsectorSpriteLights(subsector_t *subsec, float lights_size)
{
	StartSpriteLights();
	const FSubsectorSpriteLights &sl = SpriteLightSubsectors[subsec - rsubsectors];
	if (sl.frame != gl_spritelightframe)
	{
		FindSubsectorSpriteLights(subsec, lights_size);
		MakeSubsectorSpriteLights(subsec, *SpriteLightStores[0]);
	}
	return sl;
}

static void DesaturateSpriteLight(int desaturation, float *out)
{
	// Desaturate dynamic lighting if applicable
	if (desaturation>0 && desaturation<=CM_DESAT31)
	{
		float gray=(out[0]*77 + out[1]*143 + out[2]*37)/257;

		out[0]= (out[0]*(31-desaturation)+ gray*desaturation)/31;
		out[1]= (out[1]*(31-desaturation)+ gray*desaturation)/31;
		out[2]= (out[2]*(31-desaturation)+ gray*desaturation)/31;
	}
}

// Adds up the lights in the subsector that reach this position. Changes nothing, so any thread can use it.
static bool AddSpriteLights(const FSubsectorSpriteLights &sl, const AActor *self, fixed_t x, fixed_t y, fixed_t z, int desaturation, float *out, const line_t *line = NULL, int side = 0)
{
	bool changed = false;
	out[0] = out[1] = out[2] = 0;
	// The lights to look at: all, or with a grid those that reach into the
	// sprite's cell. Either way in list order, so the sums come out the same.
	const unsigned *items = NULL;
	unsigned count = sl.count;
	if (sl.gw > 0)
	{
		const int cx = int((FIXED2FLOAT(x) - sl.x0) / sl.cellsize);
		const int cy = int((FIXED2FLOAT(y) - sl.y0) / sl.cellsize);
		const float fx = FIXED2FLOAT(x) - sl.x0, fy = FIXED2FLOAT(y) - sl.y0;
		if (fx < 0 || fy < 0 || cx >= sl.gw || cy >= sl.gh)
		{
			count = 0;	// outside every light's box
		}
		else
		{
			const unsigned *cells = &sl.store->cells[sl.cells];
			const unsigned c = cy * sl.gw + cx;
			count = cells[c + 1] - cells[c];
			items = count > 0 ? &sl.store->cellitems[cells[c]] : NULL;
		}
	}
	const FSpriteLightEntry *first = sl.count > 0 ? &sl.store->entries[sl.start] : NULL;
	for (unsigned i = 0; i < count; i++)
	{
		const FSpriteLightEntry *e = items != NULL ? first + items[i] : first + i;
		if (e->target != NULL && e->target == R_OriginalOf(self)) continue;
		const float dx = FIXED2FLOAT(x - e->x), dy = FIXED2FLOAT(y - e->y), dz = FIXED2FLOAT(z - e->z);
		// Far out of reach on one axis: the distance below can't be smaller
		// than the radius (with room to spare for rounding).
		const float reach = SpriteLightReach(e->radius);
		if (fabsf(dx) > reach || fabsf(dy) > reach || fabsf(dz) > reach) continue;
		if (line != NULL && P_PointOnLineSide(e->x, e->y, line) != side) continue;
		float dist = FVector3(dx, dy, dz).Length();
		float radius = e->radius;
		if (dist < radius)
		{
			float frac = 1.0f - (dist / radius);
			if (frac > 0)
			{
				out[0] += e->r * frac;
				out[1] += e->g * frac;
				out[2] += e->b * frac;
				changed = true;
			}
		}
	}
	DesaturateSpriteLight(desaturation, out);
	return changed;
}

bool gl_GetSpriteLight(AActor *self, fixed_t x, fixed_t y, fixed_t z, subsector_t * subsec, int desaturation, float * out, line_t *line, int side)
{
	// [AK] Take care of gl_lights_size and ZADF_FORCE_VIDEO_DEFAULTS.
	OVERRIDE_LIGHTS_SIZE_IF_NECESSARY

	return AddSpriteLights(GetSubsectorSpriteLights(subsec, gl_lights_size), self, x, y, z, desaturation, out, line, side);
}


static bool gl_GetKeptSpriteLight(AActor *self, fixed_t x, fixed_t y, fixed_t z, subsector_t *subsec, int desaturation, float *out)
{
	if (self != NULL && self->SpriteLight.frame == gl_spritelightframe && self->SpriteLight.x == x && self->SpriteLight.y == y &&
		self->SpriteLight.z == z && self->SpriteLight.desaturation == desaturation)
	{
		memcpy(out, self->SpriteLight.color, sizeof(self->SpriteLight.color));
		return self->SpriteLight.changed;
	}
	const bool res = gl_GetSpriteLight(self, x, y, z, subsec, desaturation, out);
	if (self != NULL)
	{
		self->SpriteLight.frame = gl_spritelightframe;
		self->SpriteLight.x = x;
		self->SpriteLight.y = y;
		self->SpriteLight.z = z;
		self->SpriteLight.desaturation = desaturation;
		memcpy(self->SpriteLight.color, out, sizeof(self->SpriteLight.color));
		self->SpriteLight.changed = res;
	}
	return res;
}

// [Karto] Several threads can prepare sprites, but only while nobody lists the lights of a subsector.
void gl_ListSpriteLights(subsector_t *subsec)
{
	OVERRIDE_LIGHTS_SIZE_IF_NECESSARY
	GetSubsectorSpriteLights(subsec, gl_lights_size);
}

void gl_PrepareSpriteLight(AActor *thing, int desaturation)
{
	float light[3];
	gl_GetKeptSpriteLight(thing, thing->x, thing->y, thing->z+(thing->height>>1), thing->subsector, desaturation, light);
}

//==========================================================================
//
// Sets the light for a sprite - takes dynamic lights into account
//
//==========================================================================

static int AddLightToColor(const float *result, PalEntry ThingColor, float &r, float &g, float &b)
{
	// Note: Due to subtractive lights the values can easily become negative so we have to clamp both
	// at the low and top end of the range!
	r = clamp<float>(result[0]+r, 0, 1.0f);
	g = clamp<float>(result[1]+g, 0, 1.0f);
	b = clamp<float>(result[2]+b, 0, 1.0f);

	float dlightlevel = r*77 + g*143 + b*35;

	r *= ThingColor.r/255.f;
	g *= ThingColor.g/255.f;
	b *= ThingColor.b/255.f;

	if (dlightlevel == 0) return 0;

	if (glset.lightmode&2 && dlightlevel<192.f) 
	{
		return xs_CRoundToInt(192.f - (192.f - dlightlevel) / 1.95f);
	}
	else
	{
		return xs_CRoundToInt(dlightlevel);
	}
}

static int gl_SetSpriteLight(AActor *self, fixed_t x, fixed_t y, fixed_t z, subsector_t * subsec, 
                              int lightlevel, int rellight, FColormap * cm, float alpha, 
							  PalEntry ThingColor, bool weapon)
{
	float r,g,b;
	float result[4]; // Korshun.

	gl_GetLightColor(lightlevel, rellight, cm, &r, &g, &b, weapon);
	const bool res = gl_GetKeptSpriteLight(self, x, y, z, subsec, cm? cm->colormap : 0, result);
	if (!res || glset.lightmode == 8)
	{
		r *= ThingColor.r/255.f;
		g *= ThingColor.g/255.f;
		b *= ThingColor.b/255.f;
		gl_Batch.Color(r, g, b, alpha);
		if (glset.lightmode == 8) 
		{
			gl_Batch.LightLevel(gl_CalcLightLevel(lightlevel, rellight, weapon) / 255.0f); // Korshun.
			gl_RenderState.SetDynLight(result[0], result[1], result[2]);
		}
		return lightlevel;
	}
	else
	{
		lightlevel = AddLightToColor(result, ThingColor, r, g, b);
		gl_Batch.Color(r, g, b, alpha);
		return lightlevel;
	}
}

struct FSpriteLightJob
{
	enum { PIECE = 8 };				// subsectors
	TArray<const subsector_t *> subsecs;
	float lights_size;
};

static void FindSpriteLightsJob(void *context, unsigned from, unsigned to)
{
	const FSpriteLightJob &job = *(const FSpriteLightJob *)context;
	for (unsigned i = from; i < to; i++) FindSubsectorSpriteLights(job.subsecs[i], job.lights_size);
}

static void MakeSpriteLightsJob(void *context, unsigned from, unsigned to)
{
	const FSpriteLightJob &job = *(const FSpriteLightJob *)context;
	// Nobody else has the same piece.
	FSpriteLightStore &store = *SpriteLightStores[1 + from / FSpriteLightJob::PIECE];
	for (unsigned i = from; i < to; i++) MakeSubsectorSpriteLights(job.subsecs[i], store);
}

// Makes the lists for all of these subsectors. There may be some more than once.
void gl_PrepareSpriteLights(const TArray<subsector_t *> &subsecs)
{
	static FSpriteLightJob job;

	// [AK] Take care of gl_lights_size and ZADF_FORCE_VIDEO_DEFAULTS.
	OVERRIDE_LIGHTS_SIZE_IF_NECESSARY

	StartSpriteLights();
	job.lights_size = gl_lights_size;
	job.subsecs.Clear();
	for (unsigned i = 0; i < subsecs.Size(); i++)
	{
		FSubsectorSpriteLights &sl = SpriteLightSubsectors[subsecs[i] - rsubsectors];
		if (sl.frame == gl_spritelightframe) continue;
		sl.frame = gl_spritelightframe;
		job.subsecs.Push(subsecs[i]);
	}
	const unsigned count = job.subsecs.Size();
	if (count == 0) return;
	while (SpriteLightStores.Size() < 1 + (count + FSpriteLightJob::PIECE - 1) / FSpriteLightJob::PIECE) SpriteLightStores.Push(new FSpriteLightStore);
	gl_RunParallel(count, FSpriteLightJob::PIECE, FindSpriteLightsJob, &job);
	gl_RunParallel(count, FSpriteLightJob::PIECE, MakeSpriteLightsJob, &job);
}

// The same without setting anything, and not for lightmode 8. Returns the light level.
int gl_CalcSpriteLight(AActor *self, fixed_t x, fixed_t y, fixed_t z, const subsector_t *subsec, int lightlevel, int rellight,
					   const FColormap *cm, PalEntry ThingColor, float *rgb)
{
	float &r = rgb[0], &g = rgb[1], &b = rgb[2];
	float result[3];

	gl_GetLightColor(lightlevel, rellight, cm, &r, &g, &b, false);
	if (!AddSpriteLights(SpriteLightSubsectors[subsec - rsubsectors], self, x, y, z, cm->colormap, result))
	{
		r *= ThingColor.r/255.f;
		g *= ThingColor.g/255.f;
		b *= ThingColor.b/255.f;
		return lightlevel;
	}
	return AddLightToColor(result, ThingColor, r, g, b);
}

int gl_SetSpriteLight(AActor * thing, int lightlevel, int rellight, FColormap * cm,
					   float alpha, PalEntry ThingColor, bool weapon)
{ 
	subsector_t * subsec = thing->subsector;
	return gl_SetSpriteLight(thing, thing->x, thing->y, thing->z+(thing->height>>1), subsec, 
					  lightlevel, rellight, cm, alpha, ThingColor, weapon);
}

int gl_SetSpriteLight(particle_t * thing, int lightlevel, int rellight, FColormap *cm, float alpha, PalEntry ThingColor)
{ 
	return gl_SetSpriteLight(NULL, thing->x, thing->y, thing->z, thing->subsector, lightlevel, rellight, 
					  cm, alpha, ThingColor, false);
}

//==========================================================================
//
// Modifies the color values depending on the render style
//
//==========================================================================

void gl_GetSpriteLighting(FRenderStyle style, AActor *thing, FColormap *cm, PalEntry &ThingColor)
{
	if (style.Flags & STYLEF_RedIsAlpha)
	{
		cm->colormap = CM_SHADE;
	}
	if (style.Flags & STYLEF_ColorIsFixed)
	{
		if (style.Flags & STYLEF_InvertSource)
		{
			ThingColor = PalEntry(thing->fillcolor).InverseColor();
		}
		else
		{
			ThingColor = thing->fillcolor;
		}
	}

	// This doesn't work like in the software renderer.
	if (style.Flags & STYLEF_InvertSource)
	{
		int gray = (cm->LightColor.r*77 + cm->LightColor.r*143 + cm->LightColor.r*36)>>8;
		cm->LightColor.r = cm->LightColor.g = cm->LightColor.b = gray;
	}
}


//==========================================================================
//
// Sets render state to draw the given render style
//
//==========================================================================

int gl_SetSpriteLighting(FRenderStyle style, AActor *thing, int lightlevel, int rellight, FColormap *cm, 
						  PalEntry ThingColor, float alpha, bool fullbright, bool weapon)
{
	FColormap internal_cm;

	if (style.Flags & STYLEF_RedIsAlpha)
	{
		cm->colormap = CM_SHADE;
	}
	if (style.Flags & STYLEF_ColorIsFixed)
	{
		if (style.Flags & STYLEF_InvertSource)
		{
			ThingColor = PalEntry(thing->fillcolor).InverseColor();
		}
		else
		{
			ThingColor = thing->fillcolor;
		}
		gl_ModifyColor(ThingColor.r, ThingColor.g, ThingColor.b, cm->colormap);
	}

	// This doesn't work like in the software renderer.
	if (style.Flags & STYLEF_InvertSource)
	{
		internal_cm = *cm;
		cm = &internal_cm;

		int gray = (internal_cm.LightColor.r*77 + internal_cm.LightColor.r*143 + internal_cm.LightColor.r*36)>>8;
		cm->LightColor.r = cm->LightColor.g = cm->LightColor.b = gray;
	}

	if (style.BlendOp == STYLEOP_Shadow)
	{
		gl_Batch.Color(0.2f * ThingColor.r / 255.f, 0.2f * ThingColor.g / 255.f, 
					0.2f * ThingColor.b / 255.f, (alpha = 0.33f));
	}
	else
	{
		if (gl_light_sprites && gl_lights && GLRenderer->mLightCount && !fullbright)
		{
			lightlevel = gl_SetSpriteLight(thing, lightlevel, rellight, cm, alpha, ThingColor, weapon);
		}
		else
		{
			gl_SetColor(lightlevel, rellight, cm, alpha, ThingColor, weapon);
		}
	}
	gl_RenderState.AlphaFunc(GL_GEQUAL,alpha*gl_mask_sprite_threshold);
	return lightlevel;
}

