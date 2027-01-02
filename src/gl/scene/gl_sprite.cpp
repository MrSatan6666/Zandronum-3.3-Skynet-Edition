/*
** gl_sprite.cpp
** Sprite/Particle rendering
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
#include "gl/system/gl_system.h"
#include "p_local.h"
#include "r_drawworld.h"
#include "p_effect.h"
#include "g_level.h"
#include "doomstat.h"
#include "gl/gl_functions.h"
#include "r_defs.h"
#include "r_sky.h"
#include "r_utility.h"

#include "gl/system/gl_interface.h"
#include "gl/system/gl_framebuffer.h"
#include "gl/system/gl_cvars.h"
#include "gl/renderer/gl_lightdata.h"
#include "gl/renderer/gl_renderstate.h"
#include "gl/data/gl_data.h"
#include "gl/dynlights/gl_glow.h"
#include "gl/scene/gl_drawinfo.h"
#include "gl/scene/gl_portal.h"
#include "gl/scene/gl_spritecache.h"
#include "r_data/r_interpolate.h"
#include "gl/models/gl_models.h"
#include "gl/shaders/gl_shader.h"
#include "gl/textures/gl_material.h"
#include "gl/textures/gl_spriteatlas.h"
#include "gl/utility/gl_clock.h"
// [BB] New #includes.
#include "gamemode.h"
#include "prefetch.h"
#include "c_console.h"

CVAR(Bool, gl_usecolorblending, true, CVAR_ARCHIVE|CVAR_GLOBALCONFIG)
CVAR(Bool, gl_spritebrightfog, false, CVAR_ARCHIVE|CVAR_GLOBALCONFIG);
CVAR(Bool, gl_sprite_blend, false, CVAR_ARCHIVE|CVAR_GLOBALCONFIG);
CVAR(Int, gl_spriteclip, 1, CVAR_ARCHIVE)
CVAR(Float, gl_sclipthreshold, 10.0, CVAR_ARCHIVE)
CVAR(Float, gl_sclipfactor, 1.8, CVAR_ARCHIVE)
CVAR(Int, gl_particles_style, 2, CVAR_ARCHIVE | CVAR_GLOBALCONFIG) // 0 = square, 1 = round, 2 = smooth
CVAR(Int, gl_billboard_mode, 0, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
CVAR(Bool, gl_billboard_particles, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
CVAR(Int, gl_enhanced_nv_stealth, 3, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
CUSTOM_CVAR(Int, gl_fuzztype, 0, CVAR_ARCHIVE)
{
	if (self < 0 || self > 7) self = 0;
}

extern bool r_showviewer;
EXTERN_CVAR (Float, transsouls)

extern TArray<spritedef_t> sprites;
extern TArray<spriteframe_t> SpriteFrames;
extern TArray<PalEntry> BloodTranslationColors;

enum HWRenderStyle
{
	STYLEHW_Normal,			// default
	STYLEHW_Solid,			// drawn solid (needs special treatment for sprites)
	STYLEHW_NoAlphaTest = GLSprite::NoAlphaTest,	// disable alpha test
};


void gl_SetRenderStyle(FRenderStyle style, bool drawopaque, bool allowcolorblending)
{
	int tm, sb, db, be;

	gl_GetRenderStyle(style, drawopaque, allowcolorblending, &tm, &sb, &db, &be);
	gl_RenderState.BlendEquation(be);
	gl_RenderState.BlendFunc(sb, db);
	gl_RenderState.SetTextureMode(tm);
}

CVAR(Bool, gl_nolayer, false, 0)
// Draw normal, additive and opaque sprites in the translucent pass with premultiplied alpha so they can share draw calls
CVAR(Bool, gl_spritepremultiply, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)

//==========================================================================
//
// The rest of the needed checks are done inside gl_SetRenderStyle
//
//==========================================================================
bool GLSprite::AllowColorBlending() const
{
	return trans > 1.f - FLT_EPSILON && gl_usecolorblending && gl_fixedcolormap < CM_FIRSTSPECIALCOLORMAP && actor &&
		fullbright && gltexture && !gltexture->GetTransparent();
}

//==========================================================================
//
// The texture mode if GLSprite::Draw can use premultiplied alpha for this
// sprite in the translucent pass, otherwise -1. Only for sorting, so it
// doesn't have to be exact.
//
//==========================================================================
int GLSprite::PremultipliedTextureMode() const
{
	if (!gl_spritepremultiply || gl.shadermodel != 4) return -1;
	int tm, sb, db, be;
	gl_GetRenderStyle(RenderStyle, false, AllowColorBlending(), &tm, &sb, &db, &be);
	if (be != GL_FUNC_ADD) return -1;
	if (!(sb == GL_SRC_ALPHA && (db == GL_ONE_MINUS_SRC_ALPHA || db == GL_ONE)) && !(sb == GL_ONE && db == GL_ZERO) &&
		!(sb == GL_SRC_COLOR && db == GL_ONE)) return -1;
	return tm;
}

//==========================================================================
//
// [BB] Checks if this sprite also gets rotated vertically.
//
//==========================================================================
bool GLSprite::UsesXYBillboard() const
{
	return ( (particle && gl_billboard_particles) || (!(actor && actorflags & RF_FORCEYBILLBOARD)
	         //&& GLRenderer->mViewActor != NULL
	         && (gl_billboard_mode == 1 || (actor && actorflags & RF_FORCEXYBILLBOARD ))) );
}

//==========================================================================
//
// The corners in the order of a triangle strip, as x, z, y
//
//==========================================================================

void GLSprite::GetCorners(bool xybillboard, float (*corners)[3]) const
{
	Vector v[4];

	if (xybillboard)
	{
		// Rotate the sprite about the vector starting at the center of the sprite
		// triangle strip and with direction orthogonal to where the player is looking
		// in the x/y plane.
		float xcenter = (x1 + x2)*0.5;
		float ycenter = (y1 + y2)*0.5;
		float zcenter = (z1 + z2)*0.5;
		float angleRad = DEG2RAD(270. - float(GLRenderer->mAngles.Yaw));

		Matrix3x4 mat;
		mat.MakeIdentity();
		mat.Translate(xcenter, zcenter, ycenter);
		mat.Rotate(-sin(angleRad), 0, cos(angleRad), -GLRenderer->mAngles.Pitch);
		mat.Translate(-xcenter, -zcenter, -ycenter);
		v[0] = mat * Vector(x1, z1, y1);
		v[1] = mat * Vector(x2, z1, y2);
		v[2] = mat * Vector(x1, z2, y1);
		v[3] = mat * Vector(x2, z2, y2);
	}
	else
	{
		v[0] = Vector(x1, z1, y1);
		v[1] = Vector(x2, z1, y2);
		v[2] = Vector(x1, z2, y1);
		v[3] = Vector(x2, z2, y2);
	}
	for (int i = 0; i < 4; i++)
	{
		corners[i][0] = v[i][0];
		corners[i][1] = v[i][1];
		corners[i][2] = v[i][2];
	}
}

//==========================================================================
//
// Runs of sprites
//
// [Karto] In a crowd nearly every sprite needs the render state that is
// already set, but finding that out takes longer than all the rest. So what
// Draw came up with is remembered for as long as the current batch lasts,
// and a sprite that goes into Draw with the same values only needs its
// corners and its color.
//
//==========================================================================

struct FSpriteRun
{
	unsigned int serial;	// 0 is never valid
	unsigned int lastused;
	FRenderStyle style;
	FColormap colormap;
	float trans;
	int overrideshader;
	BYTE styleflags;
	bool fullbright, colorblending;
	float threshold, mode;

	// [Karto] What was drawn with this one, without and with a brightmap. Other images on the same page look the same to the card.
	struct FLook
	{
		bool known, nobright;
		signed char bright;
		int page;
	} looks[2];
};

struct FSpriteRunTexture
{
	unsigned int serial;	// the run it belongs to
	const FMaterial *texture;
	int translation;
	float u0, v0, su, sv;
	bool nobright;
	int renderclass;
};

struct FSpriteRunFog
{
	unsigned int serial;	// the run it belongs to
	float params[3];
};

enum
{
	SPRITERUNS = 8,
	SPRITERUN_TEXTURES = 1024
};

static FSpriteRun SpriteRuns[SPRITERUNS];
static FSpriteRunTexture SpriteRunTextures[SPRITERUN_TEXTURES];
static FSpriteRunFog SpriteRunFog[SPRITERUNS][256];
static unsigned int SpriteRunSerial, SpriteRunFlushCount, SpriteRunUse;

void GLSprite::BeginRuns()
{
	for (int i = 0; i < SPRITERUNS; i++) SpriteRuns[i].serial = SpriteRuns[i].lastused = 0;
	SpriteRunUse = 0;
}

static inline FSpriteRunTexture &GetSpriteRunTexture(unsigned int serial, const FMaterial *texture, int translation)
{
	const size_t hash = ((size_t)texture >> 4) * 0x9E3779B1u + translation * 31 + serial;
	return SpriteRunTextures[(hash ^ (hash >> 13)) & (SPRITERUN_TEXTURES - 1)];
}

static inline int FindSpriteRun(const GLSprite *sprite)
{
	for (int i = 0; i < SPRITERUNS; i++)
	{
		FSpriteRun &run = SpriteRuns[i];
		if (run.serial != 0 && run.style.AsDWORD == sprite->RenderStyle.AsDWORD && run.trans == sprite->trans &&
			run.fullbright == sprite->fullbright && run.styleflags == sprite->hw_styleflags &&
			run.overrideshader == sprite->OverrideShader && run.colormap.LightColor == sprite->Colormap.LightColor &&
			run.colormap.FadeColor == sprite->Colormap.FadeColor && run.colormap.colormap == sprite->Colormap.colormap &&
			run.colormap.blendfactor == sprite->Colormap.blendfactor && run.colorblending == sprite->AllowColorBlending())
		{
			run.lastused = ++SpriteRunUse;
			return i;
		}
	}
	return -1;
}

// Draw calls this between BeginPrimitive and EndPrimitive, when nothing can change the render state anymore.
void GLSprite::AddToRuns(const FSpriteAtlasEntry &atlas, float threshold, float mode, bool nobright) const
{
	// Everything that makes Draw change the sprite or that's kept in the render state per sprite
	if (actor == NULL || glset.lightmode == 8 || RenderStyle.BlendOp != STYLEOP_Add || (gl_spritebrightfog && fullbright) ||
		(RenderStyle.Flags & (STYLEF_RedIsAlpha | STYLEF_ColorIsFixed | STYLEF_InvertSource | STYLEF_InvertOverlay | STYLEF_FadeToBlack)))
	{
		return;
	}

	gl_SpriteCache.UpdateState();
	if (SpriteRunFlushCount != gl_SpriteCache.State())
	{
		SpriteRunFlushCount = gl_SpriteCache.State();
		BeginRuns();
	}
	int i = FindSpriteRun(this);
	if (i < 0)
	{
		i = 0;
		for (int j = 1; j < SPRITERUNS; j++)
		{
			if (SpriteRuns[j].lastused < SpriteRuns[i].lastused) i = j;
		}
		if (++SpriteRunSerial == 0) SpriteRunSerial = 1;
		const FSpriteRun run = { SpriteRunSerial, ++SpriteRunUse, RenderStyle, Colormap, trans, OverrideShader, hw_styleflags, fullbright, AllowColorBlending(), threshold, mode };
		SpriteRuns[i] = run;
	}
	const unsigned int serial = SpriteRuns[i].serial;
	const int renderclass = gl_SpriteCache.IsActive() ? gl_SpriteCache.GetClass(this, PremultipliedTextureMode()) : -1;
	if (renderclass >= 0) gl_SpriteCache.ClassIsSet(renderclass);
	const FSpriteRun::FLook look = { true, nobright, atlas.bright, atlas.page };
	SpriteRuns[i].looks[gltexture->HasBrightmapShader()] = look;
	const FSpriteRunTexture texture = { serial, gltexture, translation, atlas.u0, atlas.v0, atlas.su, atlas.sv, nobright, renderclass };
	GetSpriteRunTexture(serial, gltexture, translation) = texture;
	SpriteRunFog[i][foglevel].serial = serial;
	memcpy(SpriteRunFog[i][foglevel].params, gl_Batch.CurrentFogParams(), sizeof(SpriteRunFog[i][foglevel].params));
}

//==========================================================================
//
// Does the same as Draw in the translucent pass if a sprite like this is
// in the current batch. Otherwise nothing is drawn and it returns false.
//
//==========================================================================

bool GLSprite::DrawInRun()
{
	if (actor == NULL || modelframe != NULL || gltexture == NULL) return false;
	if (SpriteRunFlushCount != gl_SpriteCache.State() || (gl_SpriteCache.OnCard() && UsesXYBillboard())) return false;
	const int i = FindSpriteRun(this);
	if (i < 0) return false;
	const FSpriteRun &run = SpriteRuns[i];
	FSpriteRunTexture &texture = GetSpriteRunTexture(run.serial, gltexture, translation);
	if (texture.serial != run.serial || texture.texture != gltexture || texture.translation != translation)
	{
		const FSpriteRun::FLook &look = run.looks[gltexture->HasBrightmapShader()];
		FSpriteAtlasEntry atlas;
		if (!look.known || !gltexture->FindInSpriteAtlas(Colormap.colormap, translation, OverrideShader, atlas) || atlas.page != look.page || atlas.bright != look.bright) return false;
		const int renderclass = gl_SpriteCache.IsActive() ? gl_SpriteCache.GetClass(this, PremultipliedTextureMode()) : -1;
		const FSpriteRunTexture newtexture = { run.serial, gltexture, translation, atlas.u0, atlas.v0, atlas.su, atlas.sv, look.nobright, renderclass };
		texture = newtexture;
	}

	const int rel = getExtraLight();
	BYTE light = lightlevel;
	if (gl_light_sprites && gl_lights && GLRenderer->mLightCount && !fullbright && gl_fixedcolormap < CM_FIRSTSPECIALCOLORMAP)
	{
		light = gl_SetSpriteLight(actor, lightlevel, rel, &Colormap, trans, ThingColor, false);
	}
	else
	{
		gl_SetColor(lightlevel, rel, &Colormap, trans, ThingColor, false);
	}
	const FSpriteRunFog &fog = SpriteRunFog[i][gl_isBlack(Colormap.FadeColor) ? light : foglevel];
	if (fog.serial != run.serial) return false;

	float corners[4][3];
	GetCorners(UsesXYBillboard(), corners);
	gl_Batch.FogParams(fog.params[0], fog.params[1], fog.params[2]);
	gl_Batch.SaveBlend();
	gl_Batch.GlowDistance(run.threshold, texture.nobright ? run.mode + 4.f : run.mode);
	const float aul = texture.u0 + ul * texture.su, aur = texture.u0 + ur * texture.su, avt = texture.v0 + vt * texture.sv, avb = texture.v0 + vb * texture.sv;
	if (cacheable) gl_SpriteCache.Store(this, texture.renderclass, aul, aur, avt, avb);
	if (!gl_SpriteCache.DrawOnCard(this, aul, aur, avt, avb)) gl_Batch.AddQuad(corners, aul, aur, avt, avb, gl_Batch.CurrentAttributes());
	gl_Batch.RestoreBlend();
	return true;
}

void GLSprite::Prefetch() const
{
	for (size_t line = 0; line < sizeof(GLSprite); line += 64) PREFETCH_MEMORY((const char *)this + line);
}

void GLSprite::PrefetchActor() const
{
	if (actor == NULL) return;
	PREFETCH_MEMORY(&actor->x);
	PREFETCH_MEMORY(&actor->renderflags);
	PREFETCH_MEMORY(&actor->SpriteLight.color);
}

//==========================================================================
//
// 
//
//==========================================================================
void GLSprite::Draw(int pass)
{
	if (pass!=GLPASS_PLAIN && pass != GLPASS_ALL && pass!=GLPASS_TRANSLUCENT) return;

	// Hack to enable bright sprites in faded maps
	uint32 backupfade = Colormap.FadeColor.d;
	if (gl_spritebrightfog && fullbright)
		Colormap.FadeColor = 0;


	bool additivefog = false;
	bool foglayer = false;
	int rel = getExtraLight();

	if (pass==GLPASS_TRANSLUCENT)
	{
		// The translucent pass requires special setup for the various modes.

		// Brightmaps will only be used when doing regular drawing ops and having no fog
		if (!gl_spritebrightfog && (!gl_isBlack(Colormap.FadeColor) || level.flags&LEVEL_HASFADETABLE || 
			RenderStyle.BlendOp != STYLEOP_Add))
		{
			gl_RenderState.EnableBrightmap(false);
		}

		gl_SetRenderStyle(RenderStyle, false, AllowColorBlending());

		if (hw_styleflags == STYLEHW_NoAlphaTest)
		{
			gl_RenderState.EnableAlphaTest(false);
		}
		else
		{
			gl_RenderState.AlphaFunc(GL_GEQUAL,trans*gl_mask_sprite_threshold);
		}

		if (RenderStyle.BlendOp == STYLEOP_Shadow)
		{
			float fuzzalpha=0.44f;
			float minalpha=0.1f;

			// fog + fuzz don't work well without some fiddling with the alpha value!
			if (!gl_isBlack(Colormap.FadeColor))
			{
				float xcamera=FIXED2FLOAT(viewx);
				float ycamera=FIXED2FLOAT(viewy);

				float dist=Dist2(xcamera,ycamera, x,y);

				if (!Colormap.FadeColor.a) Colormap.FadeColor.a=clamp<int>(255-lightlevel,60,255);

				// this value was determined by trial and error and is scale dependent!
				float factor=0.05f+exp(-Colormap.FadeColor.a*dist/62500.f);
				fuzzalpha*=factor;
				minalpha*=factor;
			}

			gl_RenderState.AlphaFunc(GL_GEQUAL,minalpha*gl_mask_sprite_threshold);
			gl_Batch.Color(0.2f,0.2f,0.2f,fuzzalpha);
			additivefog = true;
		}
		else if (RenderStyle.BlendOp == STYLEOP_Add && RenderStyle.DestAlpha == STYLEALPHA_One)
		{
			additivefog = true;
		}
	}
	if (RenderStyle.BlendOp!=STYLEOP_Shadow)
	{
		if (actor)
		{
			lightlevel = gl_SetSpriteLighting(RenderStyle, actor, lightlevel, rel, &Colormap, ThingColor, trans,
							 fullbright || gl_fixedcolormap >= CM_FIRSTSPECIALCOLORMAP, false);
		}
		else if (particle)
		{
			if (gl_light_particles)
			{
				lightlevel = gl_SetSpriteLight(particle, lightlevel, rel, &Colormap, trans, ThingColor);
			}
			else 
			{
				gl_SetColor(lightlevel, rel, &Colormap, trans, ThingColor);
			}
		}
		else return;
	}

	if (gl_isBlack(Colormap.FadeColor)) foglevel=lightlevel;

	if (RenderStyle.Flags & STYLEF_FadeToBlack) 
	{
		Colormap.FadeColor=0;
		additivefog = true;
	}

	if (RenderStyle.Flags & STYLEF_InvertOverlay) 
	{
		Colormap.FadeColor = Colormap.FadeColor.InverseColor();
		additivefog=false;
	}
	if (RenderStyle.BlendOp == STYLEOP_RevSub || RenderStyle.BlendOp == STYLEOP_Sub)
	{
		if (!modelframe)
		{
			// non-black fog with subtractive style needs special treatment
			if (!gl_isBlack(Colormap.FadeColor))
			{
				if (gl.shadermodel >= 4 && !gl_nolayer)
				{
					// fog layer only works on modern hardware. 
					foglayer = true;
					// Due to the two-layer approach we need to force an alpha test that lets everything pass
					gl_RenderState.AlphaFunc(GL_GREATER, 0);
				}
				else
				{
					// this at least partially handles the fog issue
					Colormap.FadeColor = Colormap.FadeColor.InverseColor();
				}
			}
		}
		else RenderStyle.BlendOp = STYLEOP_Fuzz;	// subtractive with models is not going to work.
	}

	if (!foglayer) gl_SetFog(foglevel, rel, &Colormap, additivefog);
	else
	{
		gl_RenderState.EnableFog(false);
		gl_RenderState.SetFog(0, 0);
	}

	// With the sprite atlas only the texture coordinates change from sprite to sprite.
	float aul = ul, aur = ur, avt = vt, avb = vb;
	float premulthreshold = 0, premulmode = 0;
	bool white = false, inatlas = false;
	FSpriteAtlasEntry atlas;
	bool sharedbright = pass == GLPASS_TRANSLUCENT && !foglayer && gl_spritepremultiply &&
		gl_Batch.GetPremultiplyParams(premulthreshold, premulmode) && gl_RenderState.CanShareBrightmapShader();
	if (gltexture)
	{
		inatlas = !modelframe && gltexture->BindSpriteAtlas(Colormap.colormap, translation, OverrideShader, atlas, sharedbright);
		if (inatlas)
		{
			aul = atlas.u0 + ul * atlas.su;
			aur = atlas.u0 + ur * atlas.su;
			avt = atlas.v0 + vt * atlas.sv;
			avb = atlas.v0 + vb * atlas.sv;
		}
		else gltexture->BindPatch(Colormap.colormap, translation, OverrideShader);
	}
	else if (!modelframe)
	{
		// A particle. Untextured, it would need its own draw call.
		if (pass == GLPASS_TRANSLUCENT && !foglayer && gl_spritepremultiply && RenderStyle.BlendOp == STYLEOP_Add &&
			Colormap.colormap == CM_DEFAULT && gl_fixedcolormap == CM_DEFAULT &&
			gl_Batch.GetPremultiplyParams(premulthreshold, premulmode) && gl_RenderState.CanPremultiplyShader(0) &&
			FMaterial::BindSpriteAtlasWhite(atlas, sharedbright))
		{
			aul = aur = atlas.u0;
			avt = avb = atlas.v0;
			white = true;
		}
		else gl_RenderState.EnableTexture(false);
	}

	if (!modelframe)
	{
		// [BB] Billboard stuff
		const bool drawWithXYBillboard = UsesXYBillboard();

		// Sprites in the translucent pass with different styles or alpha used to need a draw call
		// each. With premultiplied alpha the blend settings are the same for all of them.
		const bool premultiply = pass == GLPASS_TRANSLUCENT && !foglayer && gl_spritepremultiply &&
			gl_Batch.GetPremultiplyParams(premulthreshold, premulmode) && gl_RenderState.CanPremultiply();
		if (premultiply)
		{
			gl_Batch.SaveBlend();
			gl_RenderState.SetPremultiplied(true);
			gl_RenderState.BlendEquation(GL_FUNC_ADD);
			gl_RenderState.BlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
			gl_RenderState.AlphaFunc(GL_GEQUAL, 0.f);
			gl_RenderState.EnableAlphaTest(false);
			gl_Batch.GlowDistance(premulthreshold, sharedbright ? premulmode + 4.f : premulmode);
		}
		gl_RenderState.Apply();

		float corners[4][3];
		GetCorners(drawWithXYBillboard, corners);
		const float *v1 = corners[0], *v2 = corners[1], *v3 = corners[2], *v4 = corners[3];

		gl_Batch.BeginPrimitive(GL_TRIANGLE_STRIP);
		if (premultiply && inatlas) AddToRuns(atlas, premulthreshold, premulmode, sharedbright);
		if (gltexture || white)
		{
			gl_Batch.TexCoord(aul, avt); gl_Batch.Vertex(v1[0], v1[1], v1[2]);
			gl_Batch.TexCoord(aur, avt); gl_Batch.Vertex(v2[0], v2[1], v2[2]);
			gl_Batch.TexCoord(aul, avb); gl_Batch.Vertex(v3[0], v3[1], v3[2]);
			gl_Batch.TexCoord(aur, avb); gl_Batch.Vertex(v4[0], v4[1], v4[2]);
		}
		else	// Particle
		{
			gl_Batch.Vertex(v1[0], v1[1], v1[2]);
			gl_Batch.Vertex(v2[0], v2[1], v2[2]);
			gl_Batch.Vertex(v3[0], v3[1], v3[2]);
			gl_Batch.Vertex(v4[0], v4[1], v4[2]);
		}

		gl_Batch.EndPrimitive();

		if (premultiply)
		{
			// Nothing changes on the GL side unless the next thing isn't a premultiplied sprite, too.
			gl_RenderState.SetPremultiplied(false);
			gl_Batch.RestoreBlend();
		}

		if (foglayer)
		{
			// If we get here we know that we have colored fog and no fixed colormap.
			gl_SetFog(foglevel, rel, &Colormap, additivefog);
			gl_RenderState.SetFixedColormap(CM_FOGLAYER);
			gl_RenderState.BlendEquation(GL_FUNC_ADD);
			gl_RenderState.BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
			gl_RenderState.Apply();

			gl_Batch.BeginPrimitive(GL_TRIANGLE_STRIP);
			if (gltexture)
			{
				gl_Batch.TexCoord(aul, avt); gl_Batch.Vertex(v1[0], v1[1], v1[2]);
				gl_Batch.TexCoord(aur, avt); gl_Batch.Vertex(v2[0], v2[1], v2[2]);
				gl_Batch.TexCoord(aul, avb); gl_Batch.Vertex(v3[0], v3[1], v3[2]);
				gl_Batch.TexCoord(aur, avb); gl_Batch.Vertex(v4[0], v4[1], v4[2]);
			}
			else	// Particle
			{
				gl_Batch.Vertex(v1[0], v1[1], v1[2]);
				gl_Batch.Vertex(v2[0], v2[1], v2[2]);
				gl_Batch.Vertex(v3[0], v3[1], v3[2]);
				gl_Batch.Vertex(v4[0], v4[1], v4[2]);
			}
			gl_Batch.EndPrimitive();

		}
	}
	else
	{
		gl_RenderModel(this, Colormap.colormap);
	}

	if (pass==GLPASS_TRANSLUCENT)
	{
		gl_RenderState.EnableBrightmap(true);
		gl_RenderState.BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		gl_RenderState.BlendEquation(GL_FUNC_ADD);
		gl_RenderState.SetTextureMode(TM_MODULATE);

		// [BB] Restore the alpha test after drawing a smooth particle.
		if (hw_styleflags == STYLEHW_NoAlphaTest)
		{
			gl_RenderState.EnableAlphaTest(true);
		}
		else
		{
			gl_RenderState.AlphaFunc(GL_GEQUAL,gl_mask_sprite_threshold);
		}
	}

	// End of gl_sprite_brightfog hack: restore FadeColor to normalcy
	if (backupfade != Colormap.FadeColor.d)
		Colormap.FadeColor = backupfade;

	gl_RenderState.EnableTexture(true);
	gl_RenderState.SetDynLight(0,0,0);
}


//==========================================================================
//
// 
//
//==========================================================================
inline void GLSprite::PutSprite(bool translucent)
{
	int list;
	// [BB] Allow models to be drawn in the GLDL_TRANSLUCENT pass.
	if (translucent || !modelframe)
	{
		list = GLDL_TRANSLUCENT;
	}
	else if ((!gl_isBlack (Colormap.FadeColor) || level.flags&LEVEL_HASFADETABLE))
	{
		list = GLDL_FOGMASKED;
	}
	else
	{
		list = GLDL_MASKED;
	}

	// [TP/BB] This makes sure that actors, which have FixedColormap set, are rendered accordingly.
	// For example a player using a doom sphere is rendered red for the other players.
	if ( this->actor && this->actor->FixedColormap != NOFIXEDCOLORMAP )
		this->Colormap.colormap = CM_FIRSTSPECIALCOLORMAP + this->actor->FixedColormap;

	if (gl_setupsink != NULL) gl_setupsink->AddSprite(this, list);
	else gl_drawinfo->drawlists[list].AddSprite(this);
}

//==========================================================================
//
// 
//
//==========================================================================
void GLSprite::SplitSprite(sector_t * frontsector, bool translucent)
{
	GLSprite copySprite;
	fixed_t lightbottom;
	float maplightbottom;
	unsigned int i;
	bool put=false;
	TArray<lightlist_t> & lightlist=frontsector->e->XFloor.lightlist;

	for(i=0;i<lightlist.Size();i++)
	{
		// Particles don't go through here so we can safely assume that actor is not NULL
		if (i<lightlist.Size()-1) lightbottom=lightlist[i+1].plane.ZatPoint(actor->x,actor->y);
		else lightbottom=frontsector->floorplane.ZatPoint(actor->x,actor->y);

		maplightbottom=FIXED2FLOAT(lightbottom);
		if (maplightbottom<z2) maplightbottom=z2;

		if (maplightbottom<z1)
		{
			copySprite=*this;
			copySprite.lightlevel = gl_ClampLight(*lightlist[i].p_lightlevel);
			copySprite.Colormap.CopyLightColor(lightlist[i].extra_colormap);

			if (glset.nocoloredspritelighting)
			{
				int v = (copySprite.Colormap.LightColor.r + copySprite.Colormap.LightColor.g + copySprite.Colormap.LightColor.b )/3;
				copySprite.Colormap.LightColor.r=
				copySprite.Colormap.LightColor.g=
				copySprite.Colormap.LightColor.b=(255+v+v)/3;
			}

			if (!gl_isWhite(ThingColor))
			{
				copySprite.Colormap.LightColor.r=(copySprite.Colormap.LightColor.r*ThingColor.r)>>8;
				copySprite.Colormap.LightColor.g=(copySprite.Colormap.LightColor.g*ThingColor.g)>>8;
				copySprite.Colormap.LightColor.b=(copySprite.Colormap.LightColor.b*ThingColor.b)>>8;
			}

			z1=copySprite.z2=maplightbottom;
			vt=copySprite.vb=copySprite.vt+ 
				(maplightbottom-copySprite.z1)*(copySprite.vb-copySprite.vt)/(z2-copySprite.z1);
			copySprite.PutSprite(translucent);
			put=true;
		}
	}
}


void GLSprite::SetSpriteColor(sector_t *sector, fixed_t center_y)
{
	fixed_t lightbottom;
	float maplightbottom;
	unsigned int i;
	TArray<lightlist_t> & lightlist=actor->Sector->e->XFloor.lightlist;

	for(i=0;i<lightlist.Size();i++)
	{
		// Particles don't go through here so we can safely assume that actor is not NULL
		if (i<lightlist.Size()-1) lightbottom=lightlist[i+1].plane.ZatPoint(actor->x,actor->y);
		else lightbottom=sector->floorplane.ZatPoint(actor->x,actor->y);

		//maplighttop=FIXED2FLOAT(lightlist[i].height);
		maplightbottom=FIXED2FLOAT(lightbottom);
		if (maplightbottom<z2) maplightbottom=z2;

		if (maplightbottom<center_y)
		{
			lightlevel=*lightlist[i].p_lightlevel;
			Colormap.CopyLightColor(lightlist[i].extra_colormap);

			if (glset.nocoloredspritelighting)
			{
				int v = (Colormap.LightColor.r + Colormap.LightColor.g + Colormap.LightColor.b )/3;
				Colormap.LightColor.r=
				Colormap.LightColor.g=
				Colormap.LightColor.b=(255+v+v)/3;
			}

			if (!gl_isWhite(ThingColor))
			{
				Colormap.LightColor.r=(Colormap.LightColor.r*ThingColor.r)>>8;
				Colormap.LightColor.g=(Colormap.LightColor.g*ThingColor.g)>>8;
				Colormap.LightColor.b=(Colormap.LightColor.b*ThingColor.b)>>8;
			}
			return;
		}
	}
}

//==========================================================================
//
// 
//
//==========================================================================

// [Karto] Only if nothing but the interpolated x and y and the view can change until the next tic
bool GLSprite::IsCacheable(sector_t *sector, sector_t *rendersector) const
{
	if (!gl_SpriteCache.IsActive() || GLRenderer->mCurrentPortal != NULL || rendersector != sector || sector != &rsectors[sector->sectornum] || sector != actor->Sector) return false;
	if (actor->z != actor->PrevZ || (actor->flags2 & MF2_FLOATBOB) || (actor->flags & MF_MISSILE) || RenderStyle.BlendOp != STYLEOP_Add) return false;
	if (sector->heightsec != NULL || sector->e->XFloor.ffloors.Size() > 0 || (sector->floorplane.a | sector->floorplane.b | sector->ceilingplane.a | sector->ceilingplane.b) != 0) return false;
	for (int i = 0; i < 4; i++)
	{
		if ((DInterpolation *)sector->interpolations[i] != NULL) return false;
	}
	FTexture *floor = TexMan[sector->GetTexture(sector_t::floor)];
	return floor == NULL || !floor->isGlowing();
}

// In a big open sector most things can be outside of the view. This finds out about nearly all of
// them with only a part of what Process does, and without reading as much of the thing's memory.
// Process checks the remaining ones when it knows the exact size.
bool GLSprite::IsThingOutOfView(const AActor *thing)
{
	if (thing->player != NULL || (thing->flags2 & MF2_FLOATBOB) || thing->sprite == 0) return false;

	const fixed_t ticFracToUse = C_ShouldForceInterpolation() ? FRACUNIT : r_TicFrac;
	const fixed_t thingx = thing->PrevX + FixedMul (ticFracToUse, thing->x - thing->PrevX);
	const fixed_t thingy = thing->PrevY + FixedMul (ticFracToUse, thing->y - thing->PrevY);
	const fixed_t thingz = thing->PrevZ + FixedMul (ticFracToUse, thing->z - thing->PrevZ);
	const float dist = GLRenderer->DistanceOutOfView(FIXED2FLOAT(thingx), FIXED2FLOAT(thingy), FIXED2FLOAT(thingz - thing->floorclip));
	if (dist <= 1.f) return false;

	if (gl_HasModels())
	{
		const FSpriteModelFrame *model = gl_FindModelFrame(RUNTIME_TYPE(thing), thing->sprite, thing->frame, !!(thing->flags & MF_DROPPED));
		if (model != NULL) return dist > gl_GetModelRadius(model, thing) * 1.01f + 1.f;
	}

	const FTextureID patch = gl_GetSpriteFrame(thing->sprite, thing->frame, -1, R_PointToAngle(thingx, thingy) - thing->angle, NULL);
	if (!patch.isValid()) return false;
	const FMaterial *tex = FMaterial::ValidateTexture(patch, false);
	if (tex == NULL) return false;

	// How far the image can reach from the thing's position, no matter how it's turned.
	FloatRect r;
	tex->GetRect(&r, (gl.flags & RFL_NPOT_TEXTURE) ? GLUSE_SPRITE : GLUSE_PATCH);
	const float cx = MAX(fabsf(r.left), fabsf(r.left + r.width)), cy = r.top + r.height * 0.5f;
	const float radius = sqrtf(cx*cx + cy*cy) + sqrtf(r.width*r.width + r.height*r.height) * 0.5f;
	const float scale = FIXED2FLOAT(MAX(abs(thing->scaleX), abs(thing->scaleY)));
	// gl_spriteclip can move it up or down by less than twice the threshold.
	const float clip = gl_spriteclip > 0 ? fabsf((float)gl_sclipthreshold) * 2.f : 0.f;
	return dist > radius * scale * 1.01f + clip + 1.f;
}

void GLSprite::Process(AActor* thing,sector_t * sector)
{
	sector_t rs;
	sector_t * rendersector;
	// don't draw the thing that's used as camera (for viewshifts during quakes!)
	if (thing==GLRenderer->mViewActor) return;

	// Don't waste time projecting sprites that are definitely not visible.
	if (thing == NULL || thing->sprite == 0 || IsThingOutOfView(thing) || !thing->IsVisibleToPlayer(rplayers))
	{
		return;
	}

	int spritenum = thing->sprite;
	fixed_t spritescaleX = thing->scaleX;
	fixed_t spritescaleY = thing->scaleY;
	if (thing->player != NULL)
	{
		P_CheckPlayerSprite(thing, spritenum, spritescaleX, spritescaleY);
	}

	if (thing->renderflags & RF_INVISIBLE || !thing->RenderStyle.IsVisible(thing->alpha)) 
	{
		if (!(thing->flags & MF_STEALTH) || !gl_fixedcolormap || !gl_enhanced_nightvision)
			return; 
	}

	// If this thing is in a map section that's not in view it can't possibly be visible
	if (!(currentmapsection[thing->subsector->mapsection>>3] & (1 << (thing->subsector->mapsection & 7)))) return;

	// [AK] Unless the sprite's in a horizontal mirror or the local player's using
	// the chasecam, don't render icons above the heads of players being spied on.
	// TODO: Use the ONLYVISIBLEINMIRRORS actor flag from GZDoom when we support it.
	if ((GLRenderer->mCurrentPortal == nullptr) || ((GLRenderer->mCurrentPortal->MirrorFlag == 0) && (GLRenderer->mCurrentPortal->PlaneMirrorFlag == 0)))
	{
		if (((rplayers[consoleplayer].cheats & CF_CHASECAM) == false) && (rplayers[consoleplayer].camera != nullptr))
		{
			if ((rplayers[consoleplayer].camera->player != nullptr) && (thing == rplayers[consoleplayer].camera->player->pIcon))
				return;
		}
	}

	// [RH] Interpolate the sprite's position to make it look smooth
	// [AK] Don't do this if the game is supposed to be paused but the console
	// is still interpolated. Otherwise, any moving sprites will appear jittery.
	cacheable = false;
	const fixed_t ticFracToUse = C_ShouldForceInterpolation() ? FRACUNIT : r_TicFrac;
	fixed_t thingx = thing->PrevX + FixedMul (ticFracToUse, thing->x - thing->PrevX);
	fixed_t thingy = thing->PrevY + FixedMul (ticFracToUse, thing->y - thing->PrevY);
	fixed_t thingz = thing->PrevZ + FixedMul (ticFracToUse, thing->z - thing->PrevZ);

	// Too close to the camera. This doesn't look good if it is a sprite.
	if (P_AproxDistance(thingx-viewx, thingy-viewy)<2*FRACUNIT)
	{
		// exclude vertically moving objects from this check.
		if (!(thing->velx==0 && thing->vely==0 && thing->velz!=0))
		{
			if (!gl_FindModelFrame(RUNTIME_TYPE(thing), spritenum, thing->frame, false))
			{
				return;
			}
		}
	}

	// don't draw first frame of a player missile
	if (thing->flags&MF_MISSILE && thing->target==GLRenderer->mViewActor && GLRenderer->mViewActor != NULL)
	{
		if (P_AproxDistance(thingx-viewx, thingy-viewy) < thing->Speed ) return;
	}

	if (GLRenderer->mCurrentPortal)
	{
		int clipres = GLRenderer->mCurrentPortal->ClipPoint(thingx, thingy);
		if (clipres == GLPortal::PClip_InFront) return;
	}

	player_t *player=&rplayers[consoleplayer];
	FloatRect r;

	if (sector->sectornum!=thing->Sector->sectornum)
	{
		rendersector=gl_FakeFlat(thing->Sector, &rs, false);
	}
	else
	{
		rendersector=sector;
	}
	

	x = FIXED2FLOAT(thingx);
	z = FIXED2FLOAT(thingz-thing->floorclip);
	y = FIXED2FLOAT(thingy);

	// [RH] Make floatbobbing a renderer-only effect.
	if (thing->flags2 & MF2_FLOATBOB)
	{
		float fz = FIXED2FLOAT(thing->GetBobOffset(r_TicFrac));
		z += fz;
	}
	
	modelframe = gl_FindModelFrame(RUNTIME_TYPE(thing), spritenum, thing->frame, !!(thing->flags & MF_DROPPED));
	if (!modelframe)
	{
		angle_t ang = R_PointToAngle(thingx, thingy);
		viewangle = ang;

		bool mirror;
		FTextureID patch = gl_GetSpriteFrame(spritenum, thing->frame, -1, ang - thing->angle, &mirror);
		if (!patch.isValid()) return;
		gltexture=FMaterial::ValidateTexture(patch, false);
		if (!gltexture) return;

		if (gl.flags & RFL_NPOT_TEXTURE)	// trimming only works if non-power-of-2 textures are supported
		{
			vt = gltexture->GetSpriteVT();
			vb = gltexture->GetSpriteVB();
			gltexture->GetRect(&r, GLUSE_SPRITE);
			if (mirror)
			{
				r.left=-r.width-r.left;	// mirror the sprite's x-offset
				ul = gltexture->GetSpriteUL();
				ur = gltexture->GetSpriteUR();
			}
			else
			{
				ul = gltexture->GetSpriteUR();
				ur = gltexture->GetSpriteUL();
			}
		}
		else
		{
			vt = gltexture->GetVT();
			vb = gltexture->GetVB();
			gltexture->GetRect(&r, GLUSE_PATCH);
			if (mirror)
			{
				r.left=-r.width-r.left;	// mirror the sprite's x-offset
				ul = gltexture->GetUL();
				ur = gltexture->GetUR();
			}
			else
			{
				ul = gltexture->GetUR();
				ur = gltexture->GetUL();
			}
		}

		r.Scale(FIXED2FLOAT(spritescaleX),FIXED2FLOAT(spritescaleY));

		rightfac=-r.left;
		leftfac=rightfac-r.width;

		z1=z-r.top;
		z2=z1-r.height;

		float spriteheight = FIXED2FLOAT(spritescaleY) * gltexture->GetScaledHeightFloat(GLUSE_SPRITE);
		
		// Tests show that this doesn't look good for many decorations and corpses
		// [RK] tests also show this looks terrible for floatbob items
		if (spriteheight>0 && gl_spriteclip>0 && !(thing->flags2 & MF2_FLOATBOB))
		{
			bool smarterclip = false; // Set to true if one condition triggers the test below
			if (((thing->player || thing->flags3&MF3_ISMONSTER ||
				thing->IsKindOf(RUNTIME_CLASS(AInventory)))	&& (thing->flags&MF_ICECORPSE ||
				!(thing->flags&MF_CORPSE))) || (gl_spriteclip==3 && (smarterclip = true)) || gl_spriteclip > 1)
			{
				float btm= 1000000.0f;
				float top=-1000000.0f;
				extsector_t::xfloor &x = thing->Sector->e->XFloor;

				if (x.ffloors.Size())
				{
					for(unsigned int i=0;i<x.ffloors.Size();i++)
					{
						F3DFloor * ff=x.ffloors[i];
						fixed_t floorh=ff->top.plane->ZatPoint(thingx, thingy);
						fixed_t ceilingh=ff->bottom.plane->ZatPoint(thingx, thingy);
						if (floorh==thing->floorz) 
						{
							btm=FIXED2FLOAT(floorh);
						}
						if (ceilingh==thing->ceilingz) 
						{
							top=FIXED2FLOAT(ceilingh);
						}
						if (btm != 1000000.0f && top != -1000000.0f)
						{
							break;
						}
					}
				}
				else if (thing->Sector->heightsec && !(thing->Sector->heightsec->MoreFlags & SECF_IGNOREHEIGHTSEC))
				{
					if (thing->flags2&MF2_ONMOBJ && thing->floorz==
						thing->Sector->heightsec->floorplane.ZatPoint(thingx, thingy))
					{
						btm=FIXED2FLOAT(thing->floorz);
						top=FIXED2FLOAT(thing->ceilingz);
					}
				}
				if (btm==1000000.0f) 
					btm= FIXED2FLOAT(thing->Sector->floorplane.ZatPoint(thingx, thingy)-thing->floorclip);
				if (top==-1000000.0f)
					top= FIXED2FLOAT(thing->Sector->ceilingplane.ZatPoint(thingx, thingy));

				float diffb = z2 - btm;
				float difft = z1 - top;
				if (diffb >= 0 /*|| !gl_sprite_clip_to_floor*/) diffb = 0;
				// Adjust sprites clipping into ceiling and adjust clipping adjustment for tall graphics
				if (smarterclip)
				{
					// Reduce slightly clipping adjustment of corpses
					if (thing->flags & MF_CORPSE || spriteheight > abs(diffb))
					{
						float ratio = clamp<float>((abs(diffb) * (float)gl_sclipfactor/(spriteheight+1)), 0.5, 1.0);
						diffb*=ratio;
					}
					if (!diffb)
					{
						if (difft <= 0) difft = 0;
						if (difft >= (float)gl_sclipthreshold) 
						{
							// dumb copy of the above.
							if (!(thing->flags3&MF3_ISMONSTER) || (thing->flags&MF_NOGRAVITY) || (thing->flags&MF_CORPSE) || difft > (float)gl_sclipthreshold)
							{
								difft=0;
							}
						}
						if (spriteheight > abs(difft))
						{
							float ratio = clamp<float>((abs(difft) * (float)gl_sclipfactor/(spriteheight+1)), 0.5, 1.0);
							difft*=ratio;
						}
						z2-=difft;
						z1-=difft;
					}
				}
				if (diffb <= (0 - (float)gl_sclipthreshold))	// such a large displacement can't be correct! 
				{
					// for living monsters standing on the floor allow a little more.
					if (!(thing->flags3&MF3_ISMONSTER) || (thing->flags&MF_NOGRAVITY) || (thing->flags&MF_CORPSE) || diffb<(-1.8*(float)gl_sclipthreshold))
					{
						diffb=0;
					}
				}
				z2-=diffb;
				z1-=diffb;
			}
		}
		float viewvecX = GLRenderer->mViewVector.X;
		float viewvecY = GLRenderer->mViewVector.Y;

		x1=x-viewvecY*leftfac;
		x2=x-viewvecY*rightfac;
		y1=y+viewvecX*leftfac;
		y2=y+viewvecX*rightfac;		

		// In a big open sector most things can be outside of the view. This is a sphere because
		// the sprite may still be turned around its center.
		const float sx = x2 - x1, sy = y2 - y1, sz = z2 - z1;
		if (GLRenderer->IsOutOfView((x1 + x2) * 0.5f, (y1 + y2) * 0.5f, (z1 + z2) * 0.5f, sqrtf(sx*sx + sy*sy + sz*sz) * 0.5f))
		{
			return;
		}
	}
	else 
	{
		x1 = x2 = x;
		y1 = y2 = y;
		z1 = z2 = z;
		gltexture=NULL;
	}

	depth = DMulScale20 (thing->x-viewx, viewtancos, thing->y-viewy, viewtansin);

	// light calculation

	bool enhancedvision=false;

	// allow disabling of the fullbright flag by a brightmap definition
	// (e.g. to do the gun flashes of Doom's zombies correctly.
	fullbright = (thing->flags5 & MF5_BRIGHT) ||
		((thing->renderflags & RF_FULLBRIGHT) && (!gl_BrightmapsActive() || !gltexture || !gltexture->tex->gl_info.bBrightmapDisablesFullbright));

	lightlevel=fullbright? 255 : 
		gl_ClampLight(rendersector->GetTexture(sector_t::ceiling) == skyflatnum ? 
			rendersector->GetCeilingLight() : rendersector->GetFloorLight());
	foglevel = (BYTE)clamp<short>(rendersector->lightlevel, 0, 255);

	lightlevel = (byte)gl_CheckSpriteGlow(rendersector, lightlevel, thingx, thingy, thingz);

	// colormap stuff is a little more complicated here...
	if (gl_fixedcolormap) 
	{
		if ((gl_enhanced_nv_stealth > 0 && gl_fixedcolormap == CM_LITE)		// Infrared powerup only
			|| (gl_enhanced_nv_stealth == 2 && gl_fixedcolormap >= CM_TORCH)// Also torches
			|| (gl_enhanced_nv_stealth == 3))								// Any fixed colormap
			enhancedvision=true;

		Colormap.GetFixedColormap();

		if (gl_fixedcolormap==CM_LITE)
		{
			if (gl_enhanced_nightvision &&
				(thing->IsKindOf(RUNTIME_CLASS(AInventory)) || thing->flags3&MF3_ISMONSTER || thing->flags&MF_MISSILE || thing->flags&MF_CORPSE))
			{
				Colormap.colormap = CM_FIRSTSPECIALCOLORMAP + INVERSECOLORMAP;
			}
		}
	}
	else 
	{
		Colormap=rendersector->ColorMap;
		if (fullbright)
		{
			if (rendersector == &rsectors[rendersector->sectornum] || in_area != area_below)	
				// under water areas keep their color for fullbright objects
			{
				// Only make the light white but keep everything else (fog, desaturation and Boom colormap.)
				Colormap.LightColor.r=
				Colormap.LightColor.g=
				Colormap.LightColor.b=0xff;
			}
			else
			{
				Colormap.LightColor.r = (3*Colormap.LightColor.r + 0xff)/4;
				Colormap.LightColor.g = (3*Colormap.LightColor.g + 0xff)/4;
				Colormap.LightColor.b = (3*Colormap.LightColor.b + 0xff)/4;
			}
		}
		else if (glset.nocoloredspritelighting)
		{
			int v = (Colormap.LightColor.r /* * 77 */ + Colormap.LightColor.g /**143 */ + Colormap.LightColor.b /**35*/)/3;//255;
			Colormap.LightColor.r=
			Colormap.LightColor.g=
			Colormap.LightColor.b=(255+v+v)/3;
		}
		// [BB] This makes sure that actors, which have FixedColormap set, are renderes accordingly.
		// For example a player using a doom sphere is rendered red for the other players.
		if ( thing->FixedColormap != NOFIXEDCOLORMAP )
		{
			Colormap.colormap = CM_FIRSTSPECIALCOLORMAP + thing->FixedColormap;
		}
	}

	translation=thing->Translation;

	ThingColor=0xffffff;
	RenderStyle = thing->RenderStyle;
	OverrideShader = 0;
	trans = FIXED2FLOAT(thing->alpha);
	hw_styleflags = STYLEHW_Normal;

	if (RenderStyle.BlendOp >= STYLEOP_Fuzz && RenderStyle.BlendOp <= STYLEOP_FuzzOrRevSub)
	{
		RenderStyle.CheckFuzz();
		if (RenderStyle.BlendOp == STYLEOP_Fuzz)
		{
			if (gl.shadermodel >= 4 && gl_fuzztype != 0)
			{
				// Todo: implement shader selection here
				RenderStyle = LegacyRenderStyles[STYLE_Translucent];
				OverrideShader = gl_fuzztype + 4;
				trans = 0.99f;	// trans may not be 1 here
				hw_styleflags |= STYLEHW_NoAlphaTest;
			}
			else
			{
				RenderStyle.BlendOp = STYLEOP_Shadow;
			}
		}
	}

	if (RenderStyle.Flags & STYLEF_TransSoulsAlpha)
	{
		trans = transsouls;
	}
	else if (RenderStyle.Flags & STYLEF_Alpha1)
	{
		trans = 1.f;
	}

	if (trans >= 1.f-FLT_EPSILON && RenderStyle.BlendOp != STYLEOP_Shadow && (
			(RenderStyle.SrcAlpha == STYLEALPHA_One && RenderStyle.DestAlpha == STYLEALPHA_Zero) ||
			(RenderStyle.SrcAlpha == STYLEALPHA_Src && RenderStyle.DestAlpha == STYLEALPHA_InvSrc)
			))
	{
		// This is a non-translucent sprite (i.e. STYLE_Normal or equivalent)
		trans=1.f;
		

		if (!gl_sprite_blend || modelframe)
		{
			RenderStyle.SrcAlpha = STYLEALPHA_One;
			RenderStyle.DestAlpha = STYLEALPHA_Zero;
			hw_styleflags = STYLEHW_Solid;
		}
		else
		{
			RenderStyle.SrcAlpha = STYLEALPHA_Src;
			RenderStyle.DestAlpha = STYLEALPHA_InvSrc;
		}


	}
	if ((gltexture && gltexture->GetTransparent()) || (RenderStyle.Flags & STYLEF_RedIsAlpha))
	{
		if (hw_styleflags == STYLEHW_Solid)
		{
			RenderStyle.SrcAlpha = STYLEALPHA_Src;
			RenderStyle.DestAlpha = STYLEALPHA_InvSrc;
		}
		hw_styleflags = STYLEHW_NoAlphaTest;
 	}

	if (enhancedvision && gl_enhanced_nightvision)
	{
		if (RenderStyle.BlendOp == STYLEOP_Shadow)
		{
			// enhanced vision makes them more visible!
			trans=0.5f;
			RenderStyle = STYLE_Translucent;
		}
		else if (thing->flags & MF_STEALTH)	
		{
			// enhanced vision overcomes stealth!
			if (trans < 0.5f) trans = 0.5f;
		}
	}

	if (trans==0.0f) return;

	// end of light calculation

	actor=thing;
	actorflags = thing->renderflags;
	lightx = thing->x;
	lighty = thing->y;
	lightz = thing->z + (thing->height>>1);
	lightsub = thing->subsector;
	// on a helper thread a stand-in, which is replaced when the sprite goes into the draw list
	index = gl_setupsink != NULL ? gl_setupsink->NextSpriteIndex() : GLRenderer->gl_spriteindex++;
	particle=NULL;
	
	const bool drawWithXYBillboard = ( !(actor->renderflags & RF_FORCEYBILLBOARD)
									   && rplayers[consoleplayer].camera
									   && (gl_billboard_mode == 1 || actor->renderflags & RF_FORCEXYBILLBOARD ) );


	if (drawWithXYBillboard || modelframe)
	{
		if (!gl_fixedcolormap && !fullbright) SetSpriteColor(actor->Sector, actor->y + (actor->height>>1));
		PutSprite(hw_styleflags != STYLEHW_Solid);
	}
	else if (thing->Sector->e->XFloor.lightlist.Size()==0 || gl_fixedcolormap || fullbright) 
	{
		cacheable = IsCacheable(sector, rendersector);
		PutSprite(hw_styleflags != STYLEHW_Solid);
	}
	else
	{
		SplitSprite(thing->Sector, hw_styleflags != STYLEHW_Solid);
	}
	if (!gl_insetuphelper) rendered_sprites++;
}


//==========================================================================
//
// 
//
//==========================================================================

void GLSprite::ProcessParticle (particle_t *particle, sector_t *sector)//, int shade, int fakeside)
{
	if (GLRenderer->mCurrentPortal)
	{
		int clipres = GLRenderer->mCurrentPortal->ClipPoint(particle->x, particle->y);
		if (clipres == GLPortal::PClip_InFront) return;
	}

	player_t *player=&rplayers[consoleplayer];
	
	if (particle->trans==0) return;

	lightlevel = gl_ClampLight(sector->GetTexture(sector_t::ceiling) == skyflatnum ? 
		sector->GetCeilingLight() : sector->GetFloorLight());
	foglevel = sector->lightlevel;

	if (gl_fixedcolormap) 
	{
		Colormap.GetFixedColormap();
	}
	else if (!particle->bright)
	{
		TArray<lightlist_t> & lightlist=sector->e->XFloor.lightlist;
		int lightbottom;

		Colormap = sector->ColorMap;
		for(unsigned int i=0;i<lightlist.Size();i++)
		{
			if (i<lightlist.Size()-1) lightbottom = lightlist[i+1].plane.ZatPoint(particle->x,particle->y);
			else lightbottom = sector->floorplane.ZatPoint(particle->x,particle->y);

			if (lightbottom < particle->y)
			{
				lightlevel = *lightlist[i].p_lightlevel;
				Colormap.LightColor = (lightlist[i].extra_colormap)->Color;
				break;
			}
		}
	}
	else
	{
		lightlevel = 255;
		Colormap = sector->ColorMap;
		Colormap.ClearColor();
	}

	trans=particle->trans/255.0f;
	RenderStyle = STYLE_Translucent;
	OverrideShader = 0;

	ThingColor = particle->color;
	gl_ModifyColor(ThingColor.r, ThingColor.g, ThingColor.b, Colormap.colormap);
	ThingColor.a=0;

	modelframe=NULL;
	gltexture=NULL;
	cacheable=false;

	// [BB] Load the texture for round or smooth particles
	if (gl_particles_style)
	{
		FTexture *lump = NULL;
		if (gl_particles_style == 1)
		{
			lump = GLRenderer->glpart2;
		}
		else if (gl_particles_style == 2)
		{
			lump = GLRenderer->glpart;
		}

		if (lump != NULL)
		{
			gltexture=FMaterial::ValidateTexture(lump);
			translation = 0;

			ul = gltexture->GetUL();
			ur = gltexture->GetUR();
			vt = gltexture->GetVT();
			vb = gltexture->GetVB();
			FloatRect r;
			gltexture->GetRect(&r, GLUSE_PATCH);
		}
	}

	x= FIXED2FLOAT(particle->x);
	y= FIXED2FLOAT(particle->y);
	z= FIXED2FLOAT(particle->z);
	
	float scalefac=particle->size/4.0f;
	// [BB] The smooth particles are smaller than the other ones. Compensate for this here.
	if (gl_particles_style==2)
		scalefac *= 1.7;

	float viewvecX = GLRenderer->mViewVector.X;
	float viewvecY = GLRenderer->mViewVector.Y;

	x1=x+viewvecY*scalefac;
	x2=x-viewvecY*scalefac;
	y1=y-viewvecX*scalefac;
	y2=y+viewvecX*scalefac;
	z1=z-scalefac;
	z2=z+scalefac;

	depth = DMulScale20 (particle->x-viewx, viewtancos, particle->y-viewy, viewtansin);

	actor=NULL;
	this->particle=particle;
	actorflags = 0;
	lightx = particle->x;
	lighty = particle->y;
	lightz = particle->z;
	lightsub = gl_light_particles ? particle->subsector : NULL;
	
	// [BB] Translucent particles have to be rendered without the alpha test.
	if (gl_particles_style != 2 && trans>=1.0f-FLT_EPSILON) hw_styleflags = STYLEHW_Solid;
	else hw_styleflags = STYLEHW_NoAlphaTest;

	PutSprite(hw_styleflags != STYLEHW_Solid);
	if (!gl_insetuphelper) rendered_sprites++;
}



