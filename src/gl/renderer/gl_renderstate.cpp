/*
** gl_renderstate.cpp
** Render state maintenance
**
**---------------------------------------------------------------------------
** Copyright 2009 Christoph Oelckers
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
#include "gl/system/gl_interface.h"
#include "gl/data/gl_data.h"
#include "gl/system/gl_cvars.h"
#include "gl/shaders/gl_shader.h"
#include "gl/renderer/gl_renderer.h"
#include "gl/renderer/gl_renderstate.h"
#include "gl/renderer/gl_colormap.h"
#include "gl/dynlights/gl_dynlight.h"
#include "gl/vulkan/vk_renderer.h"

// [EP] New #includes.
#include "gl/gl_functions.h"

void gl_SetTextureMode(int type);

FRenderState gl_RenderState;
int FStateAttr::ChangeCounter;

CVAR(Bool, gl_direct_state_change, true, 0)


//==========================================================================
//
//
//
//==========================================================================

void FRenderState::Reset()
{
	mTextureEnabled = true;
	mBrightmapEnabled = mFogEnabled = mGlowEnabled = mLightEnabled = mPremultiplied = false;
	ffTextureEnabled = ffFogEnabled = false;
	mSpecialEffect = ffSpecialEffect = EFF_NONE;
	mFogColor.d = ffFogColor.d = -1;
	mFogDensity = ffFogDensity = 0;
	mTextureMode = ffTextureMode = -1;
	mSrcBlend = GL_SRC_ALPHA;
	mDstBlend = GL_ONE_MINUS_SRC_ALPHA;
	glSrcBlend = glDstBlend = -1;
	glAlphaFunc = -1;
	mAlphaFunc = GL_GEQUAL;
	mAlphaThreshold = 0.5f;
	mBlendEquation = GL_FUNC_ADD;
	glBlendEquation = -1;
	m2D = true;
	mBatchKeyValid = false;
}


//==========================================================================
//
// Set texture shader info
//
//==========================================================================

int FRenderState::SetupShader(bool cameratexture, int &shaderindex, int &cm, float warptime)
{
	bool usecmshader;
	int softwarewarp = 0;

	if (shaderindex == 3)
	{
		// Brightmap should not be used.
		if (!mBrightmapEnabled || cm >= CM_FIRSTSPECIALCOLORMAP)
		{
			shaderindex = 0;
		}
	}

	if (gl.shadermodel == 4)
	{
		usecmshader = cm > CM_DEFAULT && cm < CM_MAXCOLORMAP && mTextureMode != TM_MASK;
	}
	else if (gl.shadermodel == 3)
	{
		usecmshader = (cameratexture || gl_colormap_shader) && 
			cm > CM_DEFAULT && cm < CM_MAXCOLORMAP && mTextureMode != TM_MASK;

		if (!gl_brightmap_shader && shaderindex == 3) 
		{
			shaderindex = 0;
		}
		else if (!gl_warp_shader && shaderindex !=3)
		{
			if (shaderindex <= 2) softwarewarp = shaderindex;
			shaderindex = 0;
		}
	}
	else
	{
		usecmshader = cameratexture;
		softwarewarp = shaderindex > 0 && shaderindex < 3? shaderindex : 0;
		shaderindex = 0;
	}

	mEffectState = shaderindex;
	mColormapState = usecmshader? cm : CM_DEFAULT;
	if (usecmshader) cm = CM_DEFAULT;
	mWarpTime = warptime;
	return softwarewarp;
}


//==========================================================================
//
// Apply shader settings
//
//==========================================================================

bool FRenderState::ApplyShader()
{
	// [BB/EP] Take care of gl_fogmode and ZADF_FORCE_VIDEO_DEFAULTS.
	OVERRIDE_FOGMODE_IF_NECESSARY

	bool useshaders = false;
	FShader *activeShader = NULL;

	if (mSpecialEffect > 0 && gl.shadermodel > 2)
	{
		activeShader = GLRenderer->mShaderManager->BindEffect(mSpecialEffect);
	}
	else
	{
		switch (gl.shadermodel)
		{
		case 2:
			useshaders = (mTextureEnabled && mColormapState != CM_DEFAULT);
			break;

		case 3:
			useshaders = (
				mEffectState != 0 ||	// special shaders
				(mFogEnabled && (gl_fogmode == 2 || gl_fog_shader) && gl_fogmode != 0) || // fog requires a shader
				(mTextureEnabled && (mEffectState != 0 || mColormapState)) ||		// colormap
				mGlowEnabled		// glow requires a shader
				);
			break;

		case 4:
			useshaders = (!m2D || mEffectState != 0 || mColormapState); // all 3D rendering and 2D with texture effects.
			break;

		default:
			break;
		}

		if (useshaders)
		{
			FShaderContainer *shd = GLRenderer->mShaderManager->Get(mTextureEnabled? mEffectState : 4);

			if (shd != NULL)
			{
				activeShader = shd->Bind(mColormapState, mGlowEnabled, mWarpTime, mLightEnabled, mPremultiplied);
			}
		}
	}

	if (activeShader)
	{
		int fogset = 0;
		if (mFogEnabled)
		{
			if ((mFogColor & 0xffffff) == 0)
			{
				fogset = gl_fogmode;
			}
			else
			{
				fogset = -gl_fogmode;
			}
		}
		if (gl.vulkan)
		{
			ApplyVulkanParams(fogset);
			return true;
		}

		if (fogset != activeShader->currentfogenabled)
		{
			glUniform1i(activeShader->fogenabled_index, (activeShader->currentfogenabled = fogset)); 
		}
		if (mTextureMode != activeShader->currenttexturemode)
		{
			glUniform1i(activeShader->texturemode_index, (activeShader->currenttexturemode = mTextureMode)); 
		}
		if (activeShader->currentcamerapos.Update(&mCameraPos))
		{
			glUniform3fv(activeShader->camerapos_index, 1, mCameraPos.vec); 
		}
		/*if (mLightParms[0] != activeShader->currentlightfactor || 
			mLightParms[1] != activeShader->currentlightdist ||
			mFogDensity != activeShader->currentfogdensity)*/
		{
			const float LOG2E = 1.442692f;	// = 1/log(2)
			//activeShader->currentlightdist = mLightParms[1];
			//activeShader->currentlightfactor = mLightParms[0];
			//activeShader->currentfogdensity = mFogDensity;
			// premultiply the density with as much as possible here to reduce shader
			// execution time.
			glVertexAttrib4f(VATTR_FOGPARAMS, mLightParms[0], mLightParms[1], mFogDensity * (-LOG2E / 64000.f), 0);
		}
		if (mFogColor != activeShader->currentfogcolor)
		{
			activeShader->currentfogcolor = mFogColor;

			glUniform4f (activeShader->fogcolor_index, mFogColor.r/255.f, mFogColor.g/255.f, 
							mFogColor.b/255.f, 0);
		}
		if (mGlowEnabled)
		{
			glUniform4fv(activeShader->glowtopcolor_index, 1, mGlowTop.vec);
			glUniform4fv(activeShader->glowbottomcolor_index, 1, mGlowBottom.vec);
		}
		if (mLightEnabled && activeShader->lightrange_index >= 0)
		{
			// Without the light buffer, each surface's lights are uniforms.
			glUniform3iv(activeShader->lightrange_index, 1, mNumLights);
			glUniform4fv(activeShader->lights_index, mNumLights[2], mLightData);
		}
		if (glset.lightmode == 8)
		{
			glUniform3fv(activeShader->dlightcolor_index, 1, mDynLight);
		}

		return true;
	}
	return false;
}


//==========================================================================
//
//
//==========================================================================

void FRenderState::ApplyVulkanParams(int fogset)
{
	const float LOG2E = 1.442692f;	// = 1/log(2)
	FVkParams &params = vk->mParams;

	params.fogenabled = fogset;
	params.texturemode = mTextureMode;
	memcpy(params.camerapos, mCameraPos.vec, sizeof(params.camerapos));
	gl_Batch.FogParams(mLightParms[0], mLightParms[1], mFogDensity * (-LOG2E / 64000.f));
	params.fogcolor[0] = mFogColor.r / 255.f;
	params.fogcolor[1] = mFogColor.g / 255.f;
	params.fogcolor[2] = mFogColor.b / 255.f;
	params.fogcolor[3] = 0;
	if (mGlowEnabled)
	{
		memcpy(params.glowtop, mGlowTop.vec, sizeof(params.glowtop));
		memcpy(params.glowbottom, mGlowBottom.vec, sizeof(params.glowbottom));
	}
	if (glset.lightmode == 8) memcpy(params.dlightcolor, mDynLight, sizeof(params.dlightcolor));
}

//==========================================================================
//
// Apply State while the render batch is active
//
// As long as nothing has changed the next primitive can be a part of the
// current batch.
//
//==========================================================================

bool FRenderState::ApplyBatched()
{
	// [BB/EP] Take care of gl_fogmode and ZADF_FORCE_VIDEO_DEFAULTS.
	OVERRIDE_FOGMODE_IF_NECESSARY

	const float LOG2E = 1.442692f;	// = 1/log(2)

	int fogset = !mFogEnabled ? 0 : ((mFogColor & 0xffffff) == 0) ? gl_fogmode : -gl_fogmode;
	PalEntry keyfogcolor = mFogColor;

	// Having no fog is the same as having fog with a density of 0. Since the density is a vertex attribute
	// this can be used to draw fullbright things together with the rest.
	const bool nofog = fogset == 0 && gl_fogmode != 0 && mSpecialEffect == EFF_NONE && mColormapState < CM_FIRSTSPECIALCOLORMAP;
	if (nofog)
	{
		if (mBatchKeyValid && mBatchKey.FogSet != 0)
		{
			fogset = mBatchKey.FogSet;
			keyfogcolor = mBatchKey.FogColor;
		}
		else
		{
			fogset = gl_fogmode;
			keyfogcolor = 0;
		}
	}

	const bool changed = !mBatchKeyValid ||
		mBatchKey.SpecialEffect != mSpecialEffect ||
		mBatchKey.TextureEnabled != mTextureEnabled ||
		mBatchKey.EffectState != mEffectState ||
		mBatchKey.ColormapState != mColormapState ||
		mBatchKey.TextureMode != mTextureMode ||
		mBatchKey.WarpTime != mWarpTime ||
		mBatchKey.FogSet != fogset ||
		mBatchKey.FogColor != keyfogcolor ||
		mBatchKey.CameraPos != mCameraPos.mLastChange ||
		mBatchKey.GlowEnabled != mGlowEnabled ||
		mBatchKey.LightEnabled != mLightEnabled ||
		mBatchKey.Premultiplied != mPremultiplied ||
		(mGlowEnabled && (memcmp(mBatchKey.GlowTop, mGlowTop.vec, sizeof(mBatchKey.GlowTop)) != 0 ||
						  memcmp(mBatchKey.GlowBottom, mGlowBottom.vec, sizeof(mBatchKey.GlowBottom)) != 0)) ||
		(glset.lightmode == 8 && memcmp(mBatchKey.DynLight, mDynLight, sizeof(mBatchKey.DynLight)) != 0);

	// Without the light buffer, the light data is only valid for one single primitive.
	const bool lightuniforms = mLightEnabled && !gl_UseLightBuffer();
	if (changed || lightuniforms)
	{
		gl_Batch.Flush();
		mBatchKeyValid = false;

		// Make ApplyShader set up the same fog as in the key.
		const bool fogenabled = mFogEnabled;
		const PalEntry fogcolor = mFogColor;
		if (nofog)
		{
			mFogEnabled = true;
			mFogColor = keyfogcolor;
		}
		const bool success = ApplyShader();
		mFogEnabled = fogenabled;
		mFogColor = fogcolor;

		// If there's no usable shader this needs the fixed function pipeline.
		if (!success) return false;

		mBatchKey.SpecialEffect = mSpecialEffect;
		mBatchKey.TextureEnabled = mTextureEnabled;
		mBatchKey.EffectState = mEffectState;
		mBatchKey.ColormapState = mColormapState;
		mBatchKey.TextureMode = mTextureMode;
		mBatchKey.WarpTime = mWarpTime;
		mBatchKey.FogSet = fogset;
		mBatchKey.FogColor = keyfogcolor;
		mBatchKey.CameraPos = mCameraPos.mLastChange;
		mBatchKey.GlowEnabled = mGlowEnabled;
		mBatchKey.LightEnabled = mLightEnabled;
		mBatchKey.Premultiplied = mPremultiplied;
		memcpy(mBatchKey.GlowTop, mGlowTop.vec, sizeof(mBatchKey.GlowTop));
		memcpy(mBatchKey.GlowBottom, mGlowBottom.vec, sizeof(mBatchKey.GlowBottom));
		memcpy(mBatchKey.DynLight, mDynLight, sizeof(mBatchKey.DynLight));
		mBatchKeyValid = !lightuniforms;
	}
	if (nofog) gl_Batch.FogParams(1.f, 0.f, 0.f);
	else gl_Batch.FogParams(mLightParms[0], mLightParms[1], mFogDensity * (-LOG2E / 64000.f));
	return true;
}

//==========================================================================
//
// Whether the current settings can be drawn with a premultiplied shader
//
//==========================================================================

bool FRenderState::CanPremultiply() const
{
	if (gl.shadermodel != 4 || m2D || mSpecialEffect != EFF_NONE || mGlowEnabled || mLightEnabled ||
		mColormapState >= CM_FIRSTSPECIALCOLORMAP) return false;
	FShaderContainer *shd = GLRenderer->mShaderManager->Get(mTextureEnabled ? mEffectState : 4);
	return shd != NULL && shd->HasPremultiplied(!!(glset.lightmode & 8));
}

//==========================================================================
//
// Switches a premultiplied sprite without a brightmap to the brightmap shader
//
//==========================================================================

bool FRenderState::ShareBrightmapShader()
{
	if (!mBrightmapEnabled || mEffectState != 0 || !gl_SpritesShareBrightmap()) return false;
	mEffectState = 3;
	if (CanPremultiply()) return true;
	mEffectState = 0;
	return false;
}

//==========================================================================
//
// Apply State
//
//==========================================================================

void FRenderState::Apply(bool forcenoshader)
{
	if (gl_Batch.IsActive() && !forcenoshader && ApplyBatched()) return;

	if (!gl_direct_state_change && !gl_Batch.IsActive())
	{
		if (mSrcBlend != glSrcBlend || mDstBlend != glDstBlend)
		{
			glSrcBlend = mSrcBlend;
			glDstBlend = mDstBlend;
			glBlendFunc(mSrcBlend, mDstBlend);
		}
		if (mAlphaFunc != glAlphaFunc || mAlphaThreshold != glAlphaThreshold)
		{
			glAlphaFunc = mAlphaFunc;
			glAlphaThreshold = mAlphaThreshold;
			::glBlendFunc(mAlphaFunc, mAlphaThreshold);
		}
		if (mAlphaTest != glAlphaTest)
		{
			glAlphaTest = mAlphaTest;
			if (mAlphaTest) glEnable(GL_ALPHA_TEST);
			else glDisable(GL_ALPHA_TEST);
		}
		if (mBlendEquation != glBlendEquation)
		{
			glBlendEquation = mBlendEquation;
			::glBlendEquation(mBlendEquation);
		}
	}

	if (forcenoshader || !ApplyShader())
	{
		GLRenderer->mShaderManager->SetActiveShader(NULL);
		if (gl.vulkan)
		{
			vk->mParams.texturemode = MAX(mTextureMode, 0);
			vk->mParams.textured = mTextureEnabled;
			return;
		}
		if (mTextureMode != ffTextureMode)
		{
			gl_SetTextureMode((ffTextureMode = mTextureMode));
		}
		if (mTextureEnabled != ffTextureEnabled)
		{
			if ((ffTextureEnabled = mTextureEnabled)) glEnable(GL_TEXTURE_2D);
			else glDisable(GL_TEXTURE_2D);
		}
		if (mFogEnabled != ffFogEnabled)
		{
			if ((ffFogEnabled = mFogEnabled)) 
			{
				glEnable(GL_FOG);
			}
			else glDisable(GL_FOG);
		}
		if (mFogEnabled)
		{
			if (ffFogColor != mFogColor)
			{
				ffFogColor = mFogColor;
				GLfloat FogColor[4]={mFogColor.r/255.0f,mFogColor.g/255.0f,mFogColor.b/255.0f,0.0f};
				glFogfv(GL_FOG_COLOR, FogColor);
			}
			if (ffFogDensity != mFogDensity)
			{
				glFogf(GL_FOG_DENSITY, mFogDensity/64000.f);
				ffFogDensity=mFogDensity;
			}
		}
		if (mSpecialEffect != ffSpecialEffect)
		{
			switch (ffSpecialEffect)
			{
			case EFF_SPHEREMAP:
				glDisable(GL_TEXTURE_GEN_T);
				glDisable(GL_TEXTURE_GEN_S);

			default:
				break;
			}
			switch (mSpecialEffect)
			{
			case EFF_SPHEREMAP:
				// Use sphere mapping for this
				glEnable(GL_TEXTURE_GEN_T);
				glEnable(GL_TEXTURE_GEN_S);
				glTexGeni(GL_S,GL_TEXTURE_GEN_MODE,GL_SPHERE_MAP);
				glTexGeni(GL_T,GL_TEXTURE_GEN_MODE,GL_SPHERE_MAP);
				break;

			default:
				break;
			}
			ffSpecialEffect = mSpecialEffect;
		}
	}

}

