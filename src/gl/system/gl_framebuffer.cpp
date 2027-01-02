/*
** gl_framebuffer.cpp
** Implementation of the non-hardware specific parts of the
** OpenGL frame buffer
**
**---------------------------------------------------------------------------
** Copyright 2000-2007 Christoph Oelckers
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
#include "files.h"
#include "m_swap.h"
#include "v_video.h"
#include "doomstat.h"
#include "m_png.h"
#include "m_crc32.h"
#include "vectors.h"
#include "v_palette.h"
#include "templates.h"
#include "farchive.h"

#include "gl/system/gl_interface.h"
#include "gl/system/gl_framebuffer.h"
#include "gl/renderer/gl_renderer.h"
#include "gl/renderer/gl_lightdata.h"
#include "gl/data/gl_data.h"
#include "gl/textures/gl_hwtexture.h"
#include "gl/textures/gl_texture.h"
#include "gl/textures/gl_translate.h"
#include "gl/textures/gl_skyboxtexture.h"
#include "gl/utility/gl_clock.h"
#include "gl/utility/gl_templates.h"
#include "gl/shaders/gl_shader.h"
#include "gl/gl_functions.h"
#include "gl/renderer/gl_pipelinestate.h"

IMPLEMENT_CLASS(OpenGLFrameBuffer)
EXTERN_CVAR (Float, vid_brightness)
EXTERN_CVAR (Float, vid_contrast)
EXTERN_CVAR (Bool, vid_vsync)

// Waiting for the GPU to finish before each buffer swap means that the CPU and the GPU
// never work at the same time, so a frame takes the CPU time plus the GPU time.
// Without it the CPU can already work on the next frame. The driver may then queue
// a frame, which can add a little input lag, so this can be turned back on.
CVAR (Bool, gl_finishbeforeswap, false, CVAR_ARCHIVE|CVAR_GLOBALCONFIG)

CVAR(Bool, gl_aalines, false, CVAR_ARCHIVE)

// Changes the gamma ramp of the monitor instead of correcting the frames with a shader. This was the
// only way in older versions, but current versions of Windows often limit or ignore it.
CUSTOM_CVAR (Bool, vid_hwgamma, false, CVAR_ARCHIVE|CVAR_GLOBALCONFIG)
{
	if (screen != NULL)
	{
		screen->SetGamma(Gamma);
	}
}

FGLRenderer *GLRenderer;

void gl_SetupMenu();
void gl_LoadExtensions();
void gl_PrintStartupLog();
void gl_InitVulkan();

//==========================================================================
//
//
//
//==========================================================================

OpenGLFrameBuffer::OpenGLFrameBuffer(void *hMonitor, int width, int height, int bits, int refreshHz, bool fullscreen) : 
	Super(hMonitor, width, height, bits, refreshHz, fullscreen) 
{
	mGammaProgram = mGammaVertShader = mGammaFragShader = 0;
	mGammaParms = -1;
	mGammaShaderFailed = false;
	mFrameCopy = 0;
	mFrameCopyWidth = mFrameCopyHeight = 0;
	mFrameCorrected = false;
	mGammaRampSet = false;
	GLRenderer = new FGLRenderer(this);
	memcpy (SourcePalette, GPalette.BaseColors, sizeof(PalEntry)*256);
	UpdatePalette ();
	ScreenshotBuffer = NULL;
	LastCamera = NULL;

	InitializeState();
	gl_SetupMenu();
	gl_GenerateGlobalBrightmapFromColormap();
	DoSetGamma();
	swapped = false;
	Accel2D = true;
	SetVSync(vid_vsync);
}

OpenGLFrameBuffer::~OpenGLFrameBuffer()
{
	if (mFrameCopy != 0) glDeleteTextures(1, &mFrameCopy);
	if (mGammaProgram != 0) glDeleteProgram(mGammaProgram);
	if (mGammaVertShader != 0) glDeleteShader(mGammaVertShader);
	if (mGammaFragShader != 0) glDeleteShader(mGammaFragShader);
	delete GLRenderer;
	GLRenderer = NULL;
}

//==========================================================================
//
// Initializes the GL renderer
//
//==========================================================================

void OpenGLFrameBuffer::InitializeState()
{
	static bool first=true;

	if (gl.vulkan) gl_InitVulkan();
	else gl_LoadExtensions();
	Super::InitializeState();
	if (first)
	{
		first=false;
		// [BB] For some reason this crashes, if compiled with MinGW and optimization. Has to be investigated.
#ifndef __MINGW32__
		if (!gl.vulkan) gl_PrintStartupLog();
#endif

		if (gl.flags&RFL_NPOT_TEXTURE)
		{
			Printf("Support for non power 2 textures enabled.\n");
		}
		if (gl.flags&RFL_OCCLUSION_QUERY)
		{
			Printf("Occlusion query enabled.\n");
		}
	}
	gl_State.ClearColor(0.0f, 0.0f, 0.0f, 0.0f);
	gl_State.DepthFunc(GL_LESS);
	gl_State.Disable(GL_CULL_FACE);
	gl_State.Disable(GL_POLYGON_OFFSET_FILL);
	gl_State.Enable(GL_DEPTH_CLAMP);
	gl_State.Disable(GL_DEPTH_TEST);
	if (!gl.vulkan)
	{
		glClearDepth(1.0f);
		glShadeModel(GL_SMOOTH);

		glEnable(GL_DITHER);
		glEnable(GL_ALPHA_TEST);
		glEnable(GL_POLYGON_OFFSET_LINE);
		glEnable(GL_BLEND);
		glEnable(GL_TEXTURE_2D);
		glDisable(GL_LINE_SMOOTH);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		glAlphaFunc(GL_GEQUAL,0.5f);
		glHint(GL_LINE_SMOOTH_HINT, GL_NICEST);
		glHint(GL_POLYGON_SMOOTH_HINT, GL_NICEST);
		glHint(GL_PERSPECTIVE_CORRECTION_HINT, GL_NICEST);

		// This was to work around a bug in some older driver. Probably doesn't make sense anymore.
		glEnable(GL_FOG);
		glDisable(GL_FOG);

		glHint(GL_FOG_HINT, GL_FASTEST);
		glFogi(GL_FOG_MODE, GL_EXP);
	}

	gl_State.Clear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

	int trueH = GetTrueHeight();
	int h = GetHeight();
	gl_State.Viewport(0, (trueH - h)/2, GetWidth(), GetHeight()); 

	Begin2D(false);
	GLRenderer->Initialize();
}

//==========================================================================
//
// Updates the screen
//
//==========================================================================

// Testing only for now. 
CVAR(Bool, gl_draw_sync, true, 0) //false, CVAR_ARCHIVE|CVAR_GLOBALCONFIG)

void OpenGLFrameBuffer::Update()
{
	if (!CanUpdate()) 
	{
		GLRenderer->Flush();
		return;
	}

	Begin2D(false);

	DrawRateStuff();
	GLRenderer->Flush();

	if (GetTrueHeight() != GetHeight())
	{
		if (GLRenderer != NULL) 
			GLRenderer->ClearBorders();

		Begin2D(false);
	}
	if (gl_draw_sync || !swapped)
	{
		Swap();
	}
	swapped = false;
	Unlock();
	CheckBench();
}


//==========================================================================
//
// Swap the buffers
//
//==========================================================================

void OpenGLFrameBuffer::Swap()
{
	Finish.Reset();
	Finish.Clock();
	if (gl_finishbeforeswap && !gl.vulkan) glFinish();
	mFrameCorrected = NeedsCorrection() && CopyFrame();
	if (mFrameCorrected) DrawFrameCopy(true);
	SwapBuffers();
	Finish.Unclock();
	swapped = true;
	FHardwareTexture::UnbindAll();
}

//===========================================================================
//
// Gamma, brightness and contrast
//
// These are applied to the finished frame, right before it is shown: it's
// copied to a texture and drawn again with a small shader. This always works,
// in a window as well as in fullscreen mode, and it doesn't change the colors
// of anything else on the desktop. With the default settings nothing is done.
//
// The gamma ramp of the monitor is only used if there are no shaders, or if
// vid_hwgamma is on.
//
//===========================================================================

static void GetCorrection(float &gamma, float &contrast, float &bright)
{
	gamma = clamp<float>(Gamma, 0.1f, 4.f);
	contrast = clamp<float>(vid_contrast, 0.1f, 3.f);
	bright = clamp<float>(vid_brightness, -0.8f, 0.8f);
}

bool OpenGLFrameBuffer::InitGammaShader()
{
	if (mGammaProgram != 0) return true;
	if (mGammaShaderFailed) return false;
	mGammaShaderFailed = true;
	if (gl.vulkan || !(gl.flags & RFL_GL_20) || gl.shadermodel == 0) return false;

	static const char *const vertcode =
		"varying vec2 pos;\n"
		"void main()\n"
		"{\n"
		"	pos = gl_Vertex.xy * 0.5 + 0.5;\n"
		"	gl_Position = vec4(gl_Vertex.xy, 0.0, 1.0);\n"
		"}\n";
	// The same formula as in DoSetGamma.
	static const char *const fragcode =
		"uniform sampler2D frame;\n"
		"uniform vec3 parms;\n"		// 1/gamma, contrast, brightness
		"varying vec2 pos;\n"
		"void main()\n"
		"{\n"
		"	vec3 c = texture2D(frame, pos).rgb * parms.y - (parms.y - 1.0) * (127.0 / 255.0);\n"
		"	c = pow(max(c, vec3(0.0)), vec3(parms.x)) + parms.z * (128.0 / 255.0);\n"
		"	gl_FragColor = vec4(clamp(c, 0.0, 1.0), 1.0);\n"
		"}\n";

	mGammaVertShader = glCreateShader(GL_VERTEX_SHADER);
	mGammaFragShader = glCreateShader(GL_FRAGMENT_SHADER);
	glShaderSource(mGammaVertShader, 1, (const GLchar **)&vertcode, NULL);
	glShaderSource(mGammaFragShader, 1, (const GLchar **)&fragcode, NULL);
	glCompileShader(mGammaVertShader);
	glCompileShader(mGammaFragShader);

	unsigned int program = glCreateProgram();
	glAttachShader(program, mGammaVertShader);
	glAttachShader(program, mGammaFragShader);
	glLinkProgram(program);

	mGammaParms = glGetUniformLocation(program, "parms");
	if (mGammaParms < 0)	// it wasn't linked
	{
		char log[1000] = "";
		glGetProgramInfoLog(program, sizeof(log), NULL, log);
		Printf("The gamma shader doesn't work, using the gamma ramp of the monitor:\n%s\n", log);
		glDeleteProgram(program);
		return false;
	}

	mGammaProgram = program;
	mGammaShaderFailed = false;
	FShader *active = GLRenderer->mShaderManager->GetActiveShader();
	glUseProgram(program);
	glUniform1i(glGetUniformLocation(program, "frame"), 0);
	glUseProgram(active == NULL ? 0 : active->GetHandle());
	return true;
}

bool OpenGLFrameBuffer::NeedsCorrection()
{
	float gamma, contrast, bright;
	GetCorrection(gamma, contrast, bright);
	return !vid_hwgamma && (gamma != 1.f || contrast != 1.f || bright != 0.f) && InitGammaShader();
}

// Copies the finished frame, with the borders above and below it if there are any.
bool OpenGLFrameBuffer::CopyFrame()
{
	const int width = GetWidth(), height = GetTrueHeight();

	glPushAttrib(GL_TEXTURE_BIT);
	glActiveTexture(GL_TEXTURE0);
	if (mFrameCopy == 0) glGenTextures(1, &mFrameCopy);
	glBindTexture(GL_TEXTURE_2D, mFrameCopy);
	if (mFrameCopyWidth != width || mFrameCopyHeight != height)
	{
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB8, width, height, 0, GL_RGB, GL_UNSIGNED_BYTE, NULL);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		mFrameCopyWidth = width;
		mFrameCopyHeight = height;
	}
#ifndef _WIN32
	// With antialiasing, sdl12-compat keeps the frame somewhere else, and only its own functions know where.
	typedef void (APIENTRY *CopyFunc)(GLenum, GLint, GLint, GLint, GLint, GLint, GLsizei, GLsizei);
	static CopyFunc copy = (CopyFunc)SDL_GL_GetProcAddress("glCopyTexSubImage2D");
	if (copy != NULL) copy(GL_TEXTURE_2D, 0, 0, 0, 0, 0, width, height);
	else
#endif
	glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, width, height);
	glPopAttrib();
	return true;
}

// Fills the window with the copied frame. All of the renderer's state is the same as before afterwards.
void OpenGLFrameBuffer::DrawFrameCopy(bool corrected)
{
	float gamma = 1.f, contrast = 1.f, bright = 0.f;
	if (corrected) GetCorrection(gamma, contrast, bright);

	glPushAttrib(GL_ALL_ATTRIB_BITS);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, mFrameCopy);
	glViewport(0, 0, mFrameCopyWidth, mFrameCopyHeight);
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_STENCIL_TEST);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_ALPHA_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_CULL_FACE);
	glDepthMask(GL_FALSE);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);

	FShader *active = GLRenderer->mShaderManager->GetActiveShader();
	glUseProgram(mGammaProgram);
	glUniform3f(mGammaParms, 1.f / gamma, contrast, bright);
	// one triangle that's larger than the window
	glBegin(GL_TRIANGLES);
	glVertex2f(-1.f, -1.f);
	glVertex2f(3.f, -1.f);
	glVertex2f(-1.f, 3.f);
	glEnd();
	glUseProgram(active == NULL ? 0 : active->GetHandle());
	glPopAttrib();
}

// Puts the last frame back so that it can be read. After it was shown, there's no guarantee what
// the back buffer contains, and if it's still that frame, then it's the corrected one.
void OpenGLFrameBuffer::RestoreFrame(bool corrected)
{
	if (mFrameCorrected) DrawFrameCopy(corrected);
}

// The view isn't cleared before it's drawn. Where there is nothing, outside of the map or inside
// of a wall, the last frame can still be seen. This has to be the frame before the correction:
// otherwise it gets corrected again and again, and after a few frames all of it is white (or black
// if gamma is below 1).
void OpenGLFrameBuffer::RestoreBackground()
{
	if (mFrameCorrected && mFrameCopyWidth == GetWidth() && mFrameCopyHeight == GetTrueHeight())
	{
		DrawFrameCopy(false);
	}
}

//===========================================================================
//
// DoSetGamma
//
// (Unfortunately Windows has some safety precautions that block gamma ramps
//  that are considered too extreme. As a result this doesn't work flawlessly)
//
//===========================================================================

void OpenGLFrameBuffer::DoSetGamma()
{
	WORD gammaTable[768];

	if (m_supportsGamma)
	{
		if (!vid_hwgamma && InitGammaShader())
		{
			// Undo what an earlier setting did.
			if (mGammaRampSet) SetGammaTable((WORD *)m_origGamma);
			mGammaRampSet = false;
			return;
		}

		// This formula is taken from Doomsday
		float gamma, contrast, bright;
		GetCorrection(gamma, contrast, bright);

		double invgamma = 1 / gamma;
		double norm = pow(255., invgamma - 1);

		for (int i = 0; i < 256; i++)
		{
			double val = i * contrast - (contrast - 1) * 127;
			if(gamma != 1) val = pow(val, invgamma) / norm;
			val += bright * 128;

			gammaTable[i] = gammaTable[i + 256] = gammaTable[i + 512] = (WORD)clamp<double>(val*256, 0, 0xffff);
		}
		SetGammaTable(gammaTable);
		mGammaRampSet = true;
	}
}

bool OpenGLFrameBuffer::SetGamma(float gamma)
{
	DoSetGamma();
	return true;
}

bool OpenGLFrameBuffer::SetBrightness(float bright)
{
	DoSetGamma();
	return true;
}

bool OpenGLFrameBuffer::SetContrast(float contrast)
{
	DoSetGamma();
	return true;
}

//===========================================================================
//
//
//===========================================================================

void OpenGLFrameBuffer::UpdatePalette()
{
	int rr=0,gg=0,bb=0;
	for(int x=0;x<256;x++)
	{
		rr+=GPalette.BaseColors[x].r;
		gg+=GPalette.BaseColors[x].g;
		bb+=GPalette.BaseColors[x].b;
	}
	rr>>=8;
	gg>>=8;
	bb>>=8;

	palette_brightness = (rr*77 + gg*143 + bb*35)/255;
}

void OpenGLFrameBuffer::GetFlashedPalette (PalEntry pal[256])
{
	memcpy(pal, SourcePalette, 256*sizeof(PalEntry));
}

PalEntry *OpenGLFrameBuffer::GetPalette ()
{
	return SourcePalette;
}

bool OpenGLFrameBuffer::SetFlash(PalEntry rgb, int amount)
{
	Flash = PalEntry(amount, rgb.r, rgb.g, rgb.b);
	return true;
}

void OpenGLFrameBuffer::GetFlash(PalEntry &rgb, int &amount)
{
	rgb = Flash;
	rgb.a = 0;
	amount = Flash.a;
}

int OpenGLFrameBuffer::GetPageCount()
{
	return 1;
}


void OpenGLFrameBuffer::GetHitlist(BYTE *hitlist)
{
	Super::GetHitlist(hitlist);

	// check skybox textures and mark the separate faces as used
	for(int i=0;i<TexMan.NumTextures(); i++)
	{
		if (hitlist[i])
		{
			FTexture *tex = TexMan.ByIndex(i);
			if (tex->gl_info.bSkybox)
			{
				FSkyBox *sb = static_cast<FSkyBox*>(tex);
				for(int i=0;i<6;i++) 
				{
					if (sb->faces[i]) 
					{
						int index = sb->faces[i]->id.GetIndex();
						hitlist[index] |= 1;
					}
				}
			}
		}
	}


	// check model skins
}

//==========================================================================
//
// DFrameBuffer :: CreatePalette
//
// Creates a native palette from a remap table, if supported.
//
//==========================================================================

FNativePalette *OpenGLFrameBuffer::CreatePalette(FRemapTable *remap)
{
	return GLTranslationPalette::CreatePalette(remap);
}

//==========================================================================
//
//
//
//==========================================================================
bool OpenGLFrameBuffer::Begin2D(bool)
{
	gl_State.MatrixMode(GL_MODELVIEW);
	gl_State.LoadIdentity();
	gl_State.MatrixMode(GL_PROJECTION);
	gl_State.LoadIdentity();
	gl_State.Ortho(
		(GLdouble) 0,
		(GLdouble) GetWidth(), 
		(GLdouble) GetHeight(), 
		(GLdouble) 0,
		(GLdouble) -1.0, 
		(GLdouble) 1.0 
		);
	gl_State.Disable(GL_DEPTH_TEST);

	// Korshun: ENABLE AUTOMAP ANTIALIASING!!!
	if (gl_aalines && !gl.vulkan)
		glEnable(GL_LINE_SMOOTH);
	else
	{
		gl_State.Disable(GL_MULTISAMPLE);
		if (!gl.vulkan)
		{
			glDisable(GL_LINE_SMOOTH);
			glLineWidth(1.0);
		}
	}

	if (GLRenderer != NULL)
			GLRenderer->Begin2D();
	return true;
}

//==========================================================================
//
// Draws a texture
//
//==========================================================================

template<class T> static void RecordRect(T *rec, int x1, int y1, int x2, int y2, int palcolor, uint32 color)
{
	if (rec == NULL) return;
	rec->x1 = x1;
	rec->y1 = y1;
	rec->x2 = x2;
	rec->y2 = y2;
	rec->palcolor = palcolor;
	rec->color = color;
}

void STACK_ARGS OpenGLFrameBuffer::DrawTextureV(FTexture *img, double x0, double y0, uint32 tag, va_list tags)
{
	DrawParms parms;

	if (ParseDrawTextureTags(img, x0, y0, tag, tags, &parms, true))
	{
		if (FRecorded2D *rec = Record2D(FRecorded2D::Texture))
		{
			rec->tex = img;
			rec->parms = parms;
		}
		if (GLRenderer != NULL) GLRenderer->DrawTexture(img, parms);
	}
}

//==========================================================================
//
//
//
//==========================================================================
void OpenGLFrameBuffer::DrawLine(int x1, int y1, int x2, int y2, int palcolor, uint32 color)
{
	RecordRect(Record2D(FRecorded2D::Line), x1, y1, x2, y2, palcolor, color);
	if (GLRenderer != NULL) 
		GLRenderer->DrawLine(x1, y1, x2, y2, palcolor, color);
}

//==========================================================================
//
//
//
//==========================================================================
void OpenGLFrameBuffer::DrawPixel(int x1, int y1, int palcolor, uint32 color)
{
	RecordRect(Record2D(FRecorded2D::Pixel), x1, y1, 0, 0, palcolor, color);
	if (GLRenderer != NULL) 
		GLRenderer->DrawPixel(x1, y1, palcolor, color);
}

//==========================================================================
//
//
//
//==========================================================================
void OpenGLFrameBuffer::Dim(PalEntry)
{
	// Unlike in the software renderer the color is being ignored here because
	// view blending only affects the actual view with the GL renderer.
	Super::Dim(0);
}

void OpenGLFrameBuffer::Dim(PalEntry color, float damount, int x1, int y1, int w, int h)
{
	if (FRecorded2D *rec = Record2D(FRecorded2D::DimRect))
	{
		RecordRect(rec, x1, y1, w, h, 0, color);
		rec->amount = damount;
	}
	if (GLRenderer != NULL) 
		GLRenderer->Dim(color, damount, x1, y1, w, h);
}

//==========================================================================
//
//
//
//==========================================================================
void OpenGLFrameBuffer::FlatFill (int left, int top, int right, int bottom, FTexture *src, bool local_origin)
{
	if (FRecorded2D *rec = Record2D(FRecorded2D::Flat))
	{
		RecordRect(rec, left, top, right, bottom, 0, 0);
		rec->tex = src;
		rec->local = local_origin;
	}
	if (GLRenderer != NULL) 
		GLRenderer->FlatFill(left, top, right, bottom, src, local_origin);
}

//==========================================================================
//
//
//
//==========================================================================
void OpenGLFrameBuffer::Clear(int left, int top, int right, int bottom, int palcolor, uint32 color)
{
	RecordRect(Record2D(FRecorded2D::Rect), left, top, right, bottom, palcolor, color);
	if (GLRenderer != NULL) 
		GLRenderer->Clear(left, top, right, bottom, palcolor, color);
}

//==========================================================================
//
// D3DFB :: FillSimplePoly
//
// Here, "simple" means that a simple triangle fan can draw it.
//
//==========================================================================

void OpenGLFrameBuffer::FillSimplePoly(FTexture *texture, FVector2 *points, int npoints,
	double originx, double originy, double scalex, double scaley,
	angle_t rotation, FDynamicColormap *colormap, int lightlevel)
{
	if (FRecorded2D *rec = Record2D(FRecorded2D::Poly))
	{
		rec->tex = texture;
		rec->firstpoint = mRecordedPoints.Size();
		rec->npoints = npoints;
		for (int i = 0; i < npoints; i++) mRecordedPoints.Push(points[i]);
		rec->originx = originx;
		rec->originy = originy;
		rec->scalex = scalex;
		rec->scaley = scaley;
		rec->rotation = rotation;
		rec->colormap = colormap;
		rec->lightlevel = lightlevel;
	}
	if (GLRenderer != NULL)
	{
		GLRenderer->FillSimplePoly(texture, points, npoints, originx, originy, scalex, scaley,
			rotation, colormap, lightlevel);
	}
}


//==========================================================================
//
// [Karto] The HUD and messages can only be drawn while the game doesn't run. All the functions above note
// what they did, so that it can be shown again in frames during a step.
//
//==========================================================================

void OpenGLFrameBuffer::StartRecording2D()
{
	mRecorded.Clear();
	mRecordedPoints.Clear();
	mRecording = true;
}

OpenGLFrameBuffer::FRecorded2D *OpenGLFrameBuffer::Record2D(FRecorded2D::EType type)
{
	if (!mRecording) return NULL;
	mRecorded.Reserve(1);
	FRecorded2D *rec = &mRecorded.Last();
	rec->type = type;
	return rec;
}

void OpenGLFrameBuffer::DrawRecorded2D()
{
	if (GLRenderer == NULL) return;
	for (unsigned i = 0; i < mRecorded.Size(); i++)
	{
		FRecorded2D &rec = mRecorded[i];
		switch (rec.type)
		{
		case FRecorded2D::Texture:
			GLRenderer->DrawTexture(rec.tex, rec.parms);
			break;

		case FRecorded2D::Line:
			GLRenderer->DrawLine(rec.x1, rec.y1, rec.x2, rec.y2, rec.palcolor, rec.color);
			break;

		case FRecorded2D::Pixel:
			GLRenderer->DrawPixel(rec.x1, rec.y1, rec.palcolor, rec.color);
			break;

		case FRecorded2D::Rect:
			GLRenderer->Clear(rec.x1, rec.y1, rec.x2, rec.y2, rec.palcolor, rec.color);
			break;

		case FRecorded2D::DimRect:
			GLRenderer->Dim(rec.color, rec.amount, rec.x1, rec.y1, rec.x2, rec.y2);
			break;

		case FRecorded2D::Flat:
			GLRenderer->FlatFill(rec.x1, rec.y1, rec.x2, rec.y2, rec.tex, rec.local);
			break;

		case FRecorded2D::Poly:
			GLRenderer->FillSimplePoly(rec.tex, &mRecordedPoints[rec.firstpoint], rec.npoints, rec.originx, rec.originy,
				rec.scalex, rec.scaley, rec.rotation, rec.colormap, rec.lightlevel);
			break;
		}
	}
}

//===========================================================================
// 
//	Takes a screenshot
//
//===========================================================================

void OpenGLFrameBuffer::GetScreenshotBuffer(const BYTE *&buffer, int &pitch, ESSType &color_type)
{
	int w = SCREENWIDTH;
	int h = SCREENHEIGHT;

	ReleaseScreenshotBuffer();
	ScreenshotBuffer = new BYTE[w * h * 3];

	RestoreFrame(true);
	gl_State.ReadPixels(0, (GetTrueHeight() - GetHeight()) / 2, w, h, ScreenshotBuffer);
	pitch = -w*3;
	color_type = SS_RGB;
	buffer = ScreenshotBuffer + w * 3 * (h - 1);
}

//===========================================================================
// 
// Releases the screenshot buffer.
//
//===========================================================================

void OpenGLFrameBuffer::ReleaseScreenshotBuffer()
{
	if (ScreenshotBuffer != NULL) delete [] ScreenshotBuffer;
	ScreenshotBuffer = NULL;
}


void OpenGLFrameBuffer::GameRestart()
{
	memcpy (SourcePalette, GPalette.BaseColors, sizeof(PalEntry)*256);
	UpdatePalette ();
	ScreenshotBuffer = NULL;
	LastCamera = NULL;
	gl_GenerateGlobalBrightmapFromColormap();
}