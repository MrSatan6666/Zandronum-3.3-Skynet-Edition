/*
** gl_flat.cpp
** Flat rendering
**
**---------------------------------------------------------------------------
** Copyright 2000-2005 Christoph Oelckers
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

#include "gl/system/gl_system.h"
#include "a_sharedglobal.h"
#include "prefetch.h"
#include "r_defs.h"
#include "r_drawworld.h"
#include "r_sky.h"
#include "r_utility.h"
#include "g_level.h"
#include "doomstat.h"
#include "d_player.h"

#include "gl/system/gl_interface.h"
#include "gl/system/gl_cvars.h"
#include "gl/renderer/gl_renderer.h"
#include "gl/renderer/gl_lightdata.h"
#include "gl/renderer/gl_pipelinestate.h"
#include "gl/renderer/gl_renderstate.h"
#include "gl/data/gl_data.h"
#include "gl/data/gl_vertexbuffer.h"
#include "gl/dynlights/gl_dynlight.h"
#include "gl/dynlights/gl_glow.h"
#include "gl/dynlights/gl_lightbuffer.h"
#include "gl/scene/gl_drawinfo.h"
#include "gl/shaders/gl_shader.h"
#include "gl/scene/gl_levelcache.h"
#include "gl/textures/gl_material.h"
#include "gl/utility/gl_clock.h"
#include "gl/utility/gl_convert.h"
#include "gl/utility/gl_templates.h"

//==========================================================================
//
// Sets the texture matrix according to the plane's texture positioning
// information
//
//==========================================================================

static bool gl_NeedPlaneTextureMatrix(const GLSectorPlane * secplane, FMaterial * gltexture)
{
	// only manipulate the texture matrix if needed.
	if (secplane->xoffs != 0 || secplane->yoffs != 0 ||
		secplane->xscale != FRACUNIT || secplane->yscale != FRACUNIT ||
		secplane->angle != 0 || 
		gltexture->TextureWidth(GLUSE_TEXTURE) != 64 ||
		gltexture->TextureHeight(GLUSE_TEXTURE) != 64)
	{
		return true;
	}
	return false;
}

bool gl_SetPlaneTextureRotation(const GLSectorPlane * secplane, FMaterial * gltexture)
{
	if (gl_NeedPlaneTextureMatrix(secplane, gltexture))
	{
		float uoffs=FIXED2FLOAT(secplane->xoffs)/gltexture->TextureWidth(GLUSE_TEXTURE);
		float voffs=FIXED2FLOAT(secplane->yoffs)/gltexture->TextureHeight(GLUSE_TEXTURE);

		float xscale1=FIXED2FLOAT(secplane->xscale);
		float yscale1=FIXED2FLOAT(secplane->yscale);
		if (gltexture->tex->bHasCanvas)
		{
			yscale1 = 0 - yscale1;
		}
		float angle=-ANGLE_TO_FLOAT(secplane->angle);

		float xscale2=64.f/gltexture->TextureWidth(GLUSE_TEXTURE);
		float yscale2=64.f/gltexture->TextureHeight(GLUSE_TEXTURE);

		gl_State.MatrixMode(GL_TEXTURE);
		gl_State.PushMatrix();
		gl_State.Scale(xscale1 ,yscale1,1.0f);
		gl_State.Translate(uoffs,voffs,0.0f);
		gl_State.Scale(xscale2 ,yscale2,1.0f);
		gl_State.Rotate(angle,0.0f,0.0f,1.0f);
		return true;
	}
	return false;
}

//==========================================================================
//
// This does the same as gl_SetPlaneTextureRotation, but the coordinates are
// transformed here so that planes with a different offset, scale or
// rotation can be a part of the same batch.
//
//==========================================================================

// Keeps the vertices of floors and ceilings in the GPU buffer. Can be turned off in case of problems.
CVAR(Bool, gl_flatcache, true, CVAR_ARCHIVE|CVAR_GLOBALCONFIG)

// One cache slot for each subsector's floor and ceiling, plus one each for
// planes that don't belong to the subsector's own sector (3D floors and the
// workarounds for missing textures). Each of these exists three times because
// with dynamic lights a plane is drawn twice per frame, by GLPASS_BASE and
// GLPASS_TEXTURE, with different colors. With only one slot they would keep
// replacing each other.
enum { FLAT_SLOT_VARIANTS = 3, FLAT_SLOTS_PER_SUBSECTOR = 4 * FLAT_SLOT_VARIANTS };
static TArray<FBatchCacheSlot> FlatCacheSlots;

// The same for each sector's floor and ceiling when they are drawn as a whole.
static TArray<FBatchCacheSlot> SectorCacheSlots;
// And their place in the static buffer (see FBatchStaticSlot in gl_batch.h).
static TArray<FBatchStaticSlot> SectorStaticSlots;

static int FlatSlotVariant(int pass)
{
	return pass == GLPASS_BASE ? 1 : pass == GLPASS_TEXTURE ? 2 : 0;
}

struct FPlaneTextureMatrix
{
	double uu, uv, u0;
	double vu, vv, v0;

	bool Set(const GLSectorPlane * secplane, FMaterial * gltexture)
	{
		if (!gl_NeedPlaneTextureMatrix(secplane, gltexture)) return false;

		const double width = gltexture->TextureWidth(GLUSE_TEXTURE);
		const double height = gltexture->TextureHeight(GLUSE_TEXTURE);
		const double xscale1 = FIXED2FLOAT(secplane->xscale);
		const double yscale1 = gltexture->tex->bHasCanvas ? -FIXED2FLOAT(secplane->yscale) : FIXED2FLOAT(secplane->yscale);
		const double xscale2 = xscale1 * 64. / width;
		const double yscale2 = yscale1 * 64. / height;
		const double angle = -ANGLE_TO_FLOAT(secplane->angle) * (M_PI / 180.);
		// Make sure that this is exact if there's no rotation.
		const double c = secplane->angle == 0 ? 1. : cos(angle);
		const double s = secplane->angle == 0 ? 0. : sin(angle);

		uu = xscale2 * c;
		uv = -xscale2 * s;
		u0 = xscale1 * FIXED2FLOAT(secplane->xoffs) / width;
		vu = yscale2 * s;
		vv = yscale2 * c;
		v0 = yscale1 * FIXED2FLOAT(secplane->yoffs) / height;
		return true;
	}

	void Transform(float &u, float &v) const
	{
		const double iu = u, iv = v;
		u = float(uu * iu + uv * iv + u0);
		v = float(vu * iu + vv * iv + v0);
	}
};

//==========================================================================
//
// Flats 
//
//==========================================================================

// The light setups of the flat whose light pass is being drawn.
struct FFlatLightCacheEntry
{
	ADynamicLight *light;
	bool valid;
	FLightSetup setup;
};
static TArray<FFlatLightCacheEntry> FlatLightCache;

void GLFlat::DrawSubsectorLights(subsector_t * sub, int pass)
{
	Plane p;
	Vector t1;
	unsigned int k;
	seg_t *v;

	FLightNode * node = sub->lighthead[pass==GLPASS_LIGHT_ADDITIVE];
	if (node == NULL) return;
	gl_RenderState.Apply();
	while (node)
	{
		ADynamicLight * light = node->GetLight();
		
		if (light->flags2&MF2_DORMANT)
		{
			node=node->nextLight;
			continue;
		}
		iter_dlightf++;

		// Everything up to the texture coordinates only depends on the plane
		// and the light, so it's only done once per flat for each light.
		FFlatLightCacheEntry *entry = NULL;
		for (unsigned int c = 0; c < FlatLightCache.Size(); c++)
		{
			if (FlatLightCache[c].light == light)
			{
				entry = &FlatLightCache[c];
				break;
			}
		}
		if (entry == NULL)
		{
			entry = &FlatLightCache[FlatLightCache.Reserve(1)];
			entry->light = light;

			// we must do the side check here because gl_SetupLight needs the correct plane orientation
			// which we don't have for Legacy-style 3D-floors
			fixed_t planeh = plane.plane.ZatPoint(light->x, light->y);
			if (gl_lights_checkside && ((planeh<light->z && ceiling) || (planeh>light->z && !ceiling)))
			{
				entry->valid = false;
			}
			else
			{
				p.Set(plane.plane);
				entry->valid = gl_CalcLight(p, light, entry->setup, Colormap.colormap, false, foggy);
			}
		}
		if (!entry->valid)
		{
			node=node->nextLight;
			continue;
		}
		entry->setup.Apply();
		Vector nearPt = entry->setup.nearPt;
		Vector up = entry->setup.up;
		Vector right = entry->setup.right;
		const float scale = entry->setup.scale;

		// Calculate everything first so that the light can be skipped if it doesn't
		// touch this polygon. That's the same check as for walls in GLWall::PrepareLight.
		static TArray<float> lv;
		lv.Resize(sub->numlines * 3);
		int outcnt[4] = { 0, 0, 0, 0 };
		for(k = 0, v = sub->firstline; k < sub->numlines; k++, v++)
		{
			vertex_t *vt = v->v1;
			float zc = plane.plane.ZatPoint(vt->fx, vt->fy) + dz;

			t1.Set(vt->fx, zc, vt->fy);
			Vector nearToVert = t1 - nearPt;
			float u = (nearToVert.Dot(right) * scale) + 0.5f;
			float tv = (nearToVert.Dot(up) * scale) + 0.5f;
			if (u < 0) outcnt[0]++;
			if (u > 1) outcnt[1]++;
			if (tv < 0) outcnt[2]++;
			if (tv > 1) outcnt[3]++;
			lv[k*3] = u;
			lv[k*3+1] = tv;
			lv[k*3+2] = zc;
		}
		const int n = sub->numlines;
		if (outcnt[0] == n || outcnt[1] == n || outcnt[2] == n || outcnt[3] == n)
		{
			node = node->nextLight;
			continue;
		}
		draw_dlightf++;

		// Render the light
		gl_Batch.BeginPrimitive(GL_TRIANGLE_FAN);
		for(k = 0, v = sub->firstline; k < sub->numlines; k++, v++)
		{
			vertex_t *vt = v->v1;
			gl_Batch.TexCoord(lv[k*3], lv[k*3+1]);
			gl_Batch.Vertex(vt->fx, lv[k*3+2], vt->fy);
		}

		gl_Batch.EndPrimitive();
		node = node->nextLight;
	}
}


//==========================================================================
//
// Flats 
//
//==========================================================================
extern FDynLightData lightdata;

bool GLFlat::SetupSubsectorLights(bool lightsapplied, subsector_t * sub)
{
	Plane p;

	lightdata.Clear();
	for(int i=0;i<2;i++)
	{
		FLightNode * node = sub->lighthead[i];
		while (node)
		{
			ADynamicLight * light = node->GetLight();
			
			if (light->flags2&MF2_DORMANT)
			{
				node=node->nextLight;
				continue;
			}
			iter_dlightf++;

			// we must do the side check here because gl_SetupLight needs the correct plane orientation
			// which we don't have for Legacy-style 3D-floors
			fixed_t planeh = plane.plane.ZatPoint(light->x, light->y);
			if (gl_lights_checkside && ((planeh<light->z && ceiling) || (planeh>light->z && !ceiling)))
			{
				node=node->nextLight;
				continue;
			}

			p.Set(plane.plane);
			gl_GetLight(p, light, Colormap.colormap, false, false, lightdata);
			node = node->nextLight;
		}
	}

	int numlights[3];

	lightdata.Combine(numlights, gl.MaxLights());
	if (gl_UseLightBuffer())
	{
		// The shader with lights is already active (see DrawSubsectors). The
		// subsector only needs to point its vertices at its lights.
		int index = -1;
		if (numlights[2] > 0)
		{
			draw_dlightf+=numlights[2]/2;
			index = GLRenderer->mLightBuffer->Add(numlights, &lightdata.arrays[0][0]);
		}
		gl_Batch.LightIndex((float)index);
		return true;
	}
	if (numlights[2] > 0)
	{
		draw_dlightf+=numlights[2]/2;
		gl_RenderState.EnableLight(true);
		gl_RenderState.SetLights(numlights, &lightdata.arrays[0][0]);
		gl_RenderState.Apply();
		return true;
	}
	if (lightsapplied) 
	{
		gl_RenderState.EnableLight(false);
		gl_RenderState.Apply();
	}
	return false;
}

//==========================================================================
//
//
//
//==========================================================================

void GLFlat::DrawSubsector(subsector_t * sub, const FPlaneTextureMatrix *matrix, const FBatchKey *flatkey, int slotkind)
{
	if (flatkey != NULL)
	{
		// The subsector is given by the slot. The vertices also depend on the plane,
		// the texture matrix and the vertex attributes, which the batch adds itself.
		FBatchCacheSlot &slot = FlatCacheSlots[(sub - rsubsectors) * FLAT_SLOTS_PER_SUBSECTOR + slotkind];
		if (gl_Batch.BeginCachedPrimitive(GL_TRIANGLE_FAN, *flatkey, slot))
		{
			flatvertices += sub->numlines;
			flatprimitives++;
			return;
		}
	}
	else gl_Batch.BeginPrimitive(GL_TRIANGLE_FAN);

	for(unsigned int k=0; k<sub->numlines; k++)
	{
		vertex_t *vt = sub->firstline[k].v1;
		float u = vt->fx/64.f;
		float v = -vt->fy/64.f;
		if (matrix != NULL) matrix->Transform(u, v);
		gl_Batch.TexCoord(u, v);
		float zc = plane.plane.ZatPoint(vt->fx, vt->fy) + dz;
		gl_Batch.Vertex(vt->fx, zc, vt->fy);
	}
	gl_Batch.EndPrimitive();

	flatvertices += sub->numlines;
	flatprimitives++;
}

//==========================================================================
//
//
//
//==========================================================================

//==========================================================================
//
// If all subsectors of the sector are visible, they are drawn as one cached
// group. Then nothing needs to be done per subsector if the plane didn't change.
// It must be exactly the subsectors that would be drawn anyway. Drawing hidden
// ones would cover things that are drawn later, e.g. skies.
//
// Not with shader lights because they are set up per subsector.
//
//==========================================================================

bool GLFlat::DrawWholeSector(int pass, bool istrans, const FPlaneTextureMatrix *matrix, const FBatchKey *flatkey)
{
	if (flatkey == NULL || pass == GLPASS_ALL || (renderflags & SSRF_RENDER3DPLANES)) return false;

	if (!istrans)
	{
		// Translucent planes always draw all subsectors.
		const BYTE *ssflags = &gl_drawinfo->ss_renderflags[0];
		for (int i=0; i<sector->subsectorcount; i++)
		{
			if (!(ssflags[sector->subsectors[i] - rsubsectors] & renderflags)) return false;
		}
	}

	if (SectorCacheSlots.Size() != (unsigned)numsectors * 2 * FLAT_SLOT_VARIANTS)
	{
		SectorCacheSlots.Resize(numsectors * 2 * FLAT_SLOT_VARIANTS);
		memset(&SectorCacheSlots[0], 0, SectorCacheSlots.Size() * sizeof(FBatchCacheSlot));
	}
	const unsigned int slotindex = (sector->sectornum * 2 + (ceiling ? 1 : 0)) * FLAT_SLOT_VARIANTS + FlatSlotVariant(pass);

	FBatchCacheSlot &slot = SectorCacheSlots[slotindex];
	if (gl_Batch.BeginCachedGroup(*flatkey, slot))
	{
		flatprimitives++;
		return true;
	}
	for (int i=0; i<sector->subsectorcount; i++)
	{
		DrawSubsector(sector->subsectors[i], matrix);
	}
	gl_Batch.EndCachedGroup();
	return true;
}

//==========================================================================
//
// With the light buffer, a sector whose subsectors have no lights can be
// drawn as a whole, like without shader lights.
//
//==========================================================================

static bool SectorHasLights(sector_t *sector)
{
	for (int i = 0; i < sector->subsectorcount; i++)
	{
		subsector_t *sub = sector->subsectors[i];
		if (sub->lighthead[0] != NULL || sub->lighthead[1] != NULL) return true;
	}
	return false;
}

//==========================================================================
//
// [Karto] Opaque planes come from the static buffer if they didn't change. It
// has all subsectors of the sector one after the other, so the visible ones
// only need the right part of the indices.
//
//==========================================================================

struct FSectorPart
{
	int subsector;
	unsigned int count;
};
static TArray<FSectorPart> SectorParts;
static TArray<unsigned int> SectorPartStart, SectorVertices;
static unsigned int SectorPartsGeneration;

static void MakeSectorParts()
{
	SectorPartsGeneration = gl_Batch.StaticGeneration();
	SectorParts.Clear();
	SectorPartStart.Resize(numsectors);
	SectorVertices.Resize(numsectors);
	for (int i = 0; i < numsectors; i++)
	{
		SectorPartStart[i] = SectorParts.Size();
		SectorVertices[i] = 0;
		for (int j = 0; j < rsectors[i].subsectorcount; j++)
		{
			const subsector_t *sub = rsectors[i].subsectors[j];
			const FSectorPart part = { int(sub - rsubsectors), sub->numlines > 2 ? (sub->numlines - 2) * 3 : 0 };
			SectorParts.Push(part);
			SectorVertices[i] += sub->numlines;
		}
	}
	SectorStaticSlots.Resize(numsectors * 2 * FLAT_SLOT_VARIANTS);
	memset(&SectorStaticSlots[0], 0, SectorStaticSlots.Size() * sizeof(FBatchStaticSlot));
}

void gl_DrawStaticParts(int sectornum, int renderflags, unsigned int first, bool lights)
{
	const BYTE *ssflags = &gl_drawinfo->ss_renderflags[0];
	const FSectorPart *part = &SectorParts[SectorPartStart[sectornum]], *end = part + rsectors[sectornum].subsectorcount;
	unsigned int pos = first, start = pos;
	for (; part < end; part++)
	{
		const subsector_t *sub = &rsubsectors[part->subsector];
		if (!(ssflags[part->subsector] & renderflags) || (lights && (sub->lighthead[0] != NULL || sub->lighthead[1] != NULL)))
		{
			if (pos > start) gl_Batch.QueueStaticRange(start, pos - start);
			start = pos + part->count;
		}
		pos += part->count;
	}
	if (pos > start) gl_Batch.QueueStaticRange(start, pos - start);
	flatprimitives++;
}

bool GLFlat::DrawStaticSector(int pass, const FPlaneTextureMatrix *matrix, const FBatchKey &flatkey, int slotkind)
{
	if (SectorPartsGeneration != gl_Batch.StaticGeneration() || SectorStaticSlots.Size() != (unsigned)numsectors * 2 * FLAT_SLOT_VARIANTS) MakeSectorParts();

	const int sectornum = sector->sectornum;
	if (sector->subsectorcount == 0 || !gl_Batch.ReserveBatch(SectorVertices[sectornum])) return false;
	FBatchStaticSlot &slot = SectorStaticSlots[(sectornum * 2 + (ceiling ? 1 : 0)) * FLAT_SLOT_VARIANTS + FlatSlotVariant(pass)];
	const int result = gl_Batch.BeginStaticGroup(flatkey, slot, false, cacheable);
	if (result == FRenderBatch::STATIC_NONE) return false;
	if (result == FRenderBatch::STATIC_RECORD)
	{
		for (int i = 0; i < sector->subsectorcount; i++) DrawSubsector(sector->subsectors[i], matrix);
		if (!gl_Batch.EndStaticGroup(false)) return false;
	}

	const bool lights = pass == GLPASS_ALL && SectorHasLights(sector);
	gl_DrawStaticParts(sectornum, renderflags, slot.ifirst, lights);
	if (cacheable && (pass == GLPASS_ALL || pass == GLPASS_PLAIN))
	{
		slot.locked = true;
		gl_LevelCache.StoreFlat(this, slot.ifirst);
	}

	const BYTE *ssflags = &gl_drawinfo->ss_renderflags[0];
	for (int i = 0; lights && i < sector->subsectorcount; i++)
	{
		subsector_t *sub = sector->subsectors[i];
		if (!(ssflags[sub - rsubsectors] & renderflags) || (sub->lighthead[0] == NULL && sub->lighthead[1] == NULL)) continue;
		SetupSubsectorLights(false, sub);
		DrawSubsector(sub, matrix, &flatkey, slotkind);
	}
	return true;
}

void GLFlat::DrawSubsectors(int pass, bool istrans, const FPlaneTextureMatrix *matrix)
{
	bool lightsapplied = false;

	// With the light buffer, all flats of this pass use the shader with lights.
	const bool lightbuffer = pass == GLPASS_ALL && gl_UseLightBuffer();
	if (lightbuffer)
	{
		gl_RenderState.EnableLight(true);
		gl_Batch.LightIndex(-1.f);
	}

	// Everything that goes into the vertices except the subsector itself.
	FBatchKey flatkey;
	const FBatchKey *pkey = NULL;
	if (gl_flatcache && gl_Batch.IsActive())
	{
		if (FlatCacheSlots.Size() != (unsigned)numsubsectors * FLAT_SLOTS_PER_SUBSECTOR)
		{
			FlatCacheSlots.Resize(numsubsectors * FLAT_SLOTS_PER_SUBSECTOR);
			memset(&FlatCacheSlots[0], 0, FlatCacheSlots.Size() * sizeof(FBatchCacheSlot));
		}
		flatkey.Add(plane.plane.a);
		flatkey.Add(plane.plane.b);
		flatkey.Add(plane.plane.c);
		flatkey.Add(plane.plane.d);
		flatkey.Add(plane.plane.ic);
		flatkey.Add(dz);
		if (matrix != NULL)
		{
			flatkey.Add(matrix->uu); flatkey.Add(matrix->uv); flatkey.Add(matrix->u0);
			flatkey.Add(matrix->vu); flatkey.Add(matrix->vv); flatkey.Add(matrix->v0);
		}
		else flatkey.Add(0x5ca1ab1eU);
		pkey = &flatkey;
	}
	const int ownslot = (ceiling ? 1 : 0) * FLAT_SLOT_VARIANTS + FlatSlotVariant(pass);
	const int otherslot = ownslot + 2 * FLAT_SLOT_VARIANTS;

	gl_RenderState.Apply();
	if (sub)
	{
		// This represents a single subsector
		if (pass == GLPASS_ALL) lightsapplied = SetupSubsectorLights(lightsapplied, sub);
		DrawSubsector(sub, matrix, pkey, otherslot);
	}
	else
	{
		// Copying the vertices into a batch is a lot faster than having one draw call per subsector.
		if (vboindex >= 0 && !gl_Batch.IsActive())
		{
			//glColor3f( 1.f,.5f,.5f);
			int index = vboindex;
			for (int i=0; i<sector->subsectorcount; i++)
			{
				subsector_t * sub = sector->subsectors[i];
				// This is just a quick hack to make translucent 3D floors and portals work.
				if (gl_drawinfo->ss_renderflags[sub-rsubsectors]&renderflags || istrans)
				{
					if (pass == GLPASS_ALL) lightsapplied = SetupSubsectorLights(lightsapplied, sub);
					glDrawArrays(GL_TRIANGLE_FAN, index, sub->numlines);
					flatvertices += sub->numlines;
					flatprimitives++;
				}
				index += sub->numlines;
			}
		}
		else if (!istrans && pkey != NULL && (pass != GLPASS_ALL || lightbuffer) && !(renderflags & SSRF_RENDER3DPLANES) && DrawStaticSector(pass, matrix, flatkey, ownslot))
		{
			// done
		}
		else if ((pass != GLPASS_ALL || (lightbuffer && !SectorHasLights(sector))) &&
			DrawWholeSector(pass == GLPASS_ALL ? GLPASS_PLAIN : pass, istrans, matrix, pkey))
		{
			// done
		}
		else
		{
			//glColor3f( .5f,1.f,.5f); // these are for testing the VBO stuff.
			// Draw the subsectors belonging to this sector
			for (int i=0; i<sector->subsectorcount; i++)
			{
				subsector_t * sub = sector->subsectors[i];
				if (i + 4 < sector->subsectorcount)
				{
					const subsector_t *next = sector->subsectors[i + 4];
					PREFETCH_MEMORY(&next->lighthead[0]);
					if (pkey != NULL) PREFETCH_MEMORY(&FlatCacheSlots[(next - rsubsectors) * FLAT_SLOTS_PER_SUBSECTOR + ownslot]);
				}
				if (gl_drawinfo->ss_renderflags[sub-rsubsectors]&renderflags || istrans)
				{
					if (pass == GLPASS_ALL) lightsapplied = SetupSubsectorLights(lightsapplied, sub);
					DrawSubsector(sub, matrix, pkey, (renderflags & SSRF_RENDER3DPLANES) ? otherslot : ownslot);
				}
			}
		}

		// Draw the subsectors assigned to it due to missing textures
		if (!(renderflags&SSRF_RENDER3DPLANES))
		{
			gl_subsectorrendernode * node = (renderflags&SSRF_RENDERFLOOR)?
				gl_drawinfo->GetOtherFloorPlanes(sector->sectornum) :
				gl_drawinfo->GetOtherCeilingPlanes(sector->sectornum);

			while (node)
			{
				if (pass == GLPASS_ALL) lightsapplied = SetupSubsectorLights(lightsapplied, node->sub);
				DrawSubsector(node->sub, matrix, pkey, otherslot);
				node = node->next;
			}
		}
	}
	gl_RenderState.EnableLight(false);
	if (lightbuffer) gl_Batch.LightIndex(-1.f);
}


//==========================================================================
//
//
//
//==========================================================================
void GLFlat::Draw(int pass)
{
	int i;
	int rel = getExtraLight();

#ifdef _DEBUG
	if (sector->sectornum == 2)
	{
		int a = 0;
	}
#endif


	switch (pass)
	{
	case GLPASS_BASE:
		gl_SetColor(lightlevel, rel, &Colormap,1.0f);
		if (!foggy) gl_SetFog(lightlevel, rel, &Colormap, false);
		DrawSubsectors(pass, false);
		break;

	case GLPASS_PLAIN:			// Single-pass rendering
	case GLPASS_ALL:
	case GLPASS_BASE_MASKED:
		gl_SetColor(lightlevel, rel, &Colormap,1.0f);
		if (!foggy || pass != GLPASS_BASE_MASKED) gl_SetFog(lightlevel, rel, &Colormap, false);
		// fall through
	case GLPASS_TEXTURE:
	{
		gltexture->Bind(Colormap.colormap);
		FPlaneTextureMatrix matrix;
		if (gl_Batch.IsActive())
		{
			DrawSubsectors(pass, false, matrix.Set(&plane, gltexture) ? &matrix : NULL);
			break;
		}
		bool pushed = gl_SetPlaneTextureRotation(&plane, gltexture);
		DrawSubsectors(pass, false);
		if (pushed) 
		{
			gl_State.PopMatrix();
			gl_State.MatrixMode(GL_MODELVIEW);
		}
		break;
	}

	case GLPASS_LIGHT:
	case GLPASS_LIGHT_ADDITIVE:

		if (!foggy)	gl_SetFog((255+lightlevel)>>1, 0, &Colormap, false);
		else gl_SetFog(lightlevel, 0, &Colormap, true);	

		// The additive pass goes through all flats. Without additive lights
		// there is nothing to find in their subsectors' lists.
		if (pass == GLPASS_LIGHT_ADDITIVE && gl_numadditivelightnodes == 0) break;

		FlatLightCache.Clear();
		if (sub)
		{
			DrawSubsectorLights(sub, pass);
		}
		else
		{
			// Draw the subsectors belonging to this sector
			for (i=0; i<sector->subsectorcount; i++)
			{
				subsector_t * sub = sector->subsectors[i];

				if (gl_drawinfo->ss_renderflags[sub-rsubsectors]&renderflags)
				{
					DrawSubsectorLights(sub, pass);
				}
			}

			// Draw the subsectors assigned to it due to missing textures
			if (!(renderflags&SSRF_RENDER3DPLANES))
			{
				gl_subsectorrendernode * node = (renderflags&SSRF_RENDERFLOOR)?
					gl_drawinfo->GetOtherFloorPlanes(sector->sectornum) :
					gl_drawinfo->GetOtherCeilingPlanes(sector->sectornum);

				while (node)
				{
					DrawSubsectorLights(node->sub, pass);
					node = node->next;
				}
			}
		}
		break;

	case GLPASS_TRANSLUCENT:
		if (renderstyle==STYLE_Add) gl_RenderState.BlendFunc(GL_SRC_ALPHA, GL_ONE);
		gl_SetColor(lightlevel, rel, &Colormap, alpha);
		gl_SetFog(lightlevel, rel, &Colormap, false);
		gl_RenderState.AlphaFunc(GL_GEQUAL,gl_mask_threshold*(alpha));
		if (!gltexture)	
		{
			gl_RenderState.EnableTexture(false);
			DrawSubsectors(pass, true);
			gl_RenderState.EnableTexture(true);
		}
		else 
		{
			if (foggy) gl_RenderState.EnableBrightmap(false);
			gltexture->Bind(Colormap.colormap);
			FPlaneTextureMatrix matrix;
			const bool batched = gl_Batch.IsActive();
			const bool usematrix = batched && matrix.Set(&plane, gltexture);
			bool pushed = !batched && gl_SetPlaneTextureRotation(&plane, gltexture);
			DrawSubsectors(pass, true, usematrix ? &matrix : NULL);
			gl_RenderState.EnableBrightmap(true);
			if (pushed)
			{
				gl_State.PopMatrix();
				gl_State.MatrixMode(GL_MODELVIEW);
			}
		}
		if (renderstyle==STYLE_Add) gl_RenderState.BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		break;
	}
}


//==========================================================================
//
// GLFlat::PutFlat
//
// Checks texture, lighting and translucency settings and puts this
// plane in the appropriate render list.
//
//==========================================================================
inline void GLFlat::PutFlat(bool fog)
{
	int list;
	put = true;

	if (gl_fixedcolormap) 
	{
		Colormap.GetFixedColormap();
	}
	if (renderstyle!=STYLE_Translucent || alpha < 1.f - FLT_EPSILON || fog)
	{
		int list = (renderflags&SSRF_RENDER3DPLANES) ? GLDL_TRANSLUCENT : GLDL_TRANSLUCENTBORDER;
		cacheable = false;
		gl_drawinfo->drawlists[list].AddFlat (this);
	}
	else if (gltexture != NULL)
	{
		static DrawListType list_indices[2][2][2]={
			{ { GLDL_PLAIN, GLDL_FOG      }, { GLDL_MASKED,      GLDL_FOGMASKED      } },
			{ { GLDL_LIGHT, GLDL_LIGHTFOG }, { GLDL_LIGHTMASKED, GLDL_LIGHTFOGMASKED } }
		};

		bool light = gl_forcemultipass;
		bool masked = gltexture->isMasked() && ((renderflags&SSRF_RENDER3DPLANES) || stack);

		if (!gl_fixedcolormap)
		{
			foggy = gl_CheckFog(&Colormap, lightlevel) || level.flags&LEVEL_HASFADETABLE;

			if (gl_lights && !gl_UseShaderLights() && GLRenderer->mLightCount)	// Are lights touching this sector?
			{
				for(int i=0;i<sector->subsectorcount;i++) if (sector->subsectors[i]->lighthead[0] != NULL)
				{
					light=true;
				}
			}
		}
		else foggy = false;

		list = list_indices[light][masked][foggy];
		if (list == GLDL_LIGHT && gltexture->tex->gl_info.Brightmap && gl_BrightmapsActive()) list = GLDL_LIGHTBRIGHT;

		if (list < GLDL_FIRSTNOLIGHT || list > GLDL_LASTNOLIGHT) cacheable = false;
		cachelist = list;
		gl_drawinfo->drawlists[list].AddFlat (this);
	}
}

//==========================================================================
//
// This draws one flat 
// The passed sector does not indicate the area which is rendered. 
// It is only used as source for the plane data.
// The whichplane boolean indicates if the flat is a floor(false) or a ceiling(true)
//
//==========================================================================

void GLFlat::Process(sector_t * model, int whichplane, bool fog)
{
	plane.GetFromSector(model, whichplane);

	if (!fog)
	{
		if (plane.texture==skyflatnum) return;

		gltexture=FMaterial::ValidateTexture(plane.texture, true);
		if (!gltexture) return;
		if (gltexture->tex->isFullbright()) 
		{
			Colormap.LightColor.r = Colormap.LightColor.g = Colormap.LightColor.b = 0xff;
			lightlevel=255;
		}
	}
	else 
	{
		gltexture = NULL;
		lightlevel = abs(lightlevel);
	}

	// get height from vplane
	if (whichplane == sector_t::floor && sector->transdoor) dz = -1;
	else dz = 0;

	z = plane.plane.ZatPoint(0.f, 0.f);
	
	PutFlat(fog);
	rendered_flats++;
}

//==========================================================================
//
// Sets 3D floor info. Common code for all 4 cases 
//
//==========================================================================

void GLFlat::SetFrom3DFloor(F3DFloor *rover, bool top, bool underside)
{
	F3DFloor::planeref & plane = top? rover->top : rover->bottom;

	// FF_FOG requires an inverted logic where to get the light from
	lightlist_t *light = P_GetPlaneLight(sector, plane.plane, underside);
	lightlevel = *light->p_lightlevel;
	
	if (rover->flags & FF_FOG) Colormap.LightColor = (light->extra_colormap)->Fade;
	else Colormap.CopyLightColor(light->extra_colormap);

	alpha = rover->alpha/255.0f;
	renderstyle = rover->flags&FF_ADDITIVETRANS? STYLE_Add : STYLE_Translucent;
	if (plane.model->VBOHeightcheck(plane.isceiling))
	{
		vboindex = plane.vindex;
	}
	else
	{
		vboindex = -1;
	}
}

//==========================================================================
//
// Process a sector's flats for rendering
// This function is only called once per sector.
// Subsequent subsectors are just quickly added to the ss_renderflags array
//
//==========================================================================

void GLFlat::ProcessSector(sector_t * frontsector)
{
	lightlist_t * light;

#ifdef _DEBUG
	if (frontsector->sectornum==0)
	{
		int a = 0;
	}
#endif

	// Get the real sector for this one.
	sector=&rsectors[frontsector->sectornum];	
	extsector_t::xfloor &x = sector->e->XFloor;
	this->sub=NULL;

	const bool recording = gl_LevelCache.BeginFlats(frontsector);
	byte &srf = gl_drawinfo->sectorrenderflags[sector->sectornum];

	//
	//
	//
	// do floors
	//
	//
	//
	if (frontsector->floorplane.ZatPoint(FIXED2FLOAT(viewx), FIXED2FLOAT(viewy)) <= FIXED2FLOAT(viewz))
	{
		// process the original floor first.

		srf |= SSRF_RENDERFLOOR;

		lightlevel = gl_ClampLight(frontsector->GetFloorLight());
		Colormap=frontsector->ColorMap;
		if ((stack = (frontsector->portals[sector_t::floor] != NULL)))
		{
			gl_drawinfo->AddFloorStack(sector);
			alpha = frontsector->GetAlpha(sector_t::floor)/65536.0f;
		}
		else
		{
			alpha = 1.0f-frontsector->GetReflect(sector_t::floor);
		}
		if (frontsector->VBOHeightcheck(sector_t::floor))
		{
			vboindex = frontsector->vboindex[sector_t::floor];
		}
		else
		{
			vboindex = -1;
		}

		ceiling=false;
		renderflags=SSRF_RENDERFLOOR;

		if (x.ffloors.Size())
		{
			light = P_GetPlaneLight(sector, &frontsector->floorplane, false);
			if ((!(sector->GetFlags(sector_t::floor)&PLANEF_ABSLIGHTING) || light!=&x.lightlist[0])	
				&& (light->p_lightlevel != &frontsector->lightlevel))
			{
				lightlevel = *light->p_lightlevel;
			}

			Colormap.CopyLightColor(light->extra_colormap);
		}
		renderstyle = STYLE_Translucent;
		cacheable = recording;
		put = false;
		if (alpha!=0.0f) Process(frontsector, false, false);
		if (recording && !put) gl_LevelCache.EmptyFlat(sector, false);
	}
	
	//
	//
	//
	// do ceilings
	//
	//
	//
	if (frontsector->ceilingplane.ZatPoint(FIXED2FLOAT(viewx), FIXED2FLOAT(viewy)) >= FIXED2FLOAT(viewz))
	{
		// process the original ceiling first.

		srf |= SSRF_RENDERCEILING;

		lightlevel = gl_ClampLight(frontsector->GetCeilingLight());
		Colormap=frontsector->ColorMap;
		if ((stack = (frontsector->portals[sector_t::ceiling] != NULL))) 
		{
			gl_drawinfo->AddCeilingStack(sector);
			alpha = frontsector->GetAlpha(sector_t::ceiling)/65536.0f;
		}
		else
		{
			alpha = 1.0f-frontsector->GetReflect(sector_t::ceiling);
		}

		if (frontsector->VBOHeightcheck(sector_t::ceiling))
		{
			vboindex = frontsector->vboindex[sector_t::ceiling];
		}
		else
		{
			vboindex = -1;
		}

		ceiling=true;
		renderflags=SSRF_RENDERCEILING;

		if (x.ffloors.Size())
		{
			light = P_GetPlaneLight(sector, &sector->ceilingplane, true);

			if ((!(sector->GetFlags(sector_t::ceiling)&PLANEF_ABSLIGHTING))
				&& (light->p_lightlevel != &frontsector->lightlevel))
			{
				lightlevel = *light->p_lightlevel;
			}
			Colormap.CopyLightColor(light->extra_colormap);
		}
		renderstyle = STYLE_Translucent;
		cacheable = recording;
		put = false;
		if (alpha!=0.0f) Process(frontsector, true, false);
		if (recording && !put) gl_LevelCache.EmptyFlat(sector, true);
	}

	//
	//
	//
	// do 3D floors
	//
	//
	//

	stack=false;
	cacheable = false;
	if (x.ffloors.Size())
	{
		player_t * player=rplayers[consoleplayer].camera->player;

		renderflags=SSRF_RENDER3DPLANES;
		srf |= SSRF_RENDER3DPLANES;
		// 3d-floors must not overlap!
		fixed_t lastceilingheight=sector->CenterCeiling();	// render only in the range of the
		fixed_t lastfloorheight=sector->CenterFloor();		// current sector part (if applicable)
		F3DFloor * rover;	
		int k;
		
		// floors are ordered now top to bottom so scanning the list for the best match
		// is no longer necessary.

		ceiling=true;
		for(k=0;k<(int)x.ffloors.Size();k++)
		{
			rover=x.ffloors[k];
			
			if ((rover->flags&(FF_EXISTS|FF_RENDERPLANES|FF_THISINSIDE))==(FF_EXISTS|FF_RENDERPLANES))
			{
				if (rover->flags&FF_FOG && gl_fixedcolormap) continue;
				if (rover->flags&(FF_INVERTPLANES|FF_BOTHPLANES))
				{
					fixed_t ff_top=rover->top.plane->ZatPoint(CenterSpot(sector));
					if (ff_top<lastceilingheight)
					{
						if (FIXED2FLOAT(viewz) <= rover->top.plane->ZatPoint(FIXED2FLOAT(viewx), FIXED2FLOAT(viewy)))
						{
							SetFrom3DFloor(rover, true, !!(rover->flags&FF_FOG));
							Colormap.FadeColor=frontsector->ColorMap->Fade;
							Process(rover->top.model, rover->top.isceiling, !!(rover->flags&FF_FOG));
						}
						lastceilingheight=ff_top;
					}
				}
				if (!(rover->flags&FF_INVERTPLANES))
				{
					fixed_t ff_bottom=rover->bottom.plane->ZatPoint(CenterSpot(sector));
					if (ff_bottom<lastceilingheight)
					{
						if (FIXED2FLOAT(viewz)<=rover->bottom.plane->ZatPoint(FIXED2FLOAT(viewx), FIXED2FLOAT(viewy)))
						{
							SetFrom3DFloor(rover, false, !(rover->flags&FF_FOG));
							Colormap.FadeColor=frontsector->ColorMap->Fade;
							Process(rover->bottom.model, rover->bottom.isceiling, !!(rover->flags&FF_FOG));
						}
						lastceilingheight=ff_bottom;
						if (rover->alpha<255) lastceilingheight++;
					}
				}
			}
		}
			  
		ceiling=false;
		for(k=x.ffloors.Size()-1;k>=0;k--)
		{
			rover=x.ffloors[k];
			
			if ((rover->flags&(FF_EXISTS|FF_RENDERPLANES|FF_THISINSIDE))==(FF_EXISTS|FF_RENDERPLANES))
			{
				if (rover->flags&FF_FOG && gl_fixedcolormap) continue;
				if (rover->flags&(FF_INVERTPLANES|FF_BOTHPLANES))
				{
					fixed_t ff_bottom=rover->bottom.plane->ZatPoint(CenterSpot(sector));
					if (ff_bottom>lastfloorheight || (rover->flags&FF_FIX))
					{
						if (FIXED2FLOAT(viewz) >= rover->bottom.plane->ZatPoint(FIXED2FLOAT(viewx), FIXED2FLOAT(viewy)))
						{
							SetFrom3DFloor(rover, false, !(rover->flags&FF_FOG));
							Colormap.FadeColor=frontsector->ColorMap->Fade;

							if (rover->flags&FF_FIX)
							{
								lightlevel = gl_ClampLight(rover->model->lightlevel);
								Colormap = rover->GetColormap();
							}

							Process(rover->bottom.model, rover->bottom.isceiling, !!(rover->flags&FF_FOG));
						}
						lastfloorheight=ff_bottom;
					}
				}
				if (!(rover->flags&FF_INVERTPLANES))
				{
					fixed_t ff_top=rover->top.plane->ZatPoint(CenterSpot(sector));
					if (ff_top>lastfloorheight)
					{
						if (FIXED2FLOAT(viewz) >= rover->top.plane->ZatPoint(FIXED2FLOAT(viewx), FIXED2FLOAT(viewy)))
						{
							SetFrom3DFloor(rover, true, !!(rover->flags&FF_FOG));
							Colormap.FadeColor=frontsector->ColorMap->Fade;
							Process(rover->top.model, rover->top.isceiling, !!(rover->flags&FF_FOG));
						}
						lastfloorheight=ff_top;
						if (rover->alpha<255) lastfloorheight--;
					}
				}
			}
		}
	}
}

