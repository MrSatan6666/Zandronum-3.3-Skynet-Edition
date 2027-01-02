/*
** gl_pipelinestate.h
** The state of the graphics card that isn't part of a draw call: depth,
** stencil, clipping, the viewport and the matrices.
**
**/

#ifndef __GL_PIPELINESTATE_H
#define __GL_PIPELINESTATE_H

#include "gl/system/gl_system.h"
#include "gl/system/gl_interface.h"

//==========================================================================
// [Karto] The renderer must set all of this here and never with OpenGL directly.
// With OpenGL it's passed on at once. With Vulkan there is no such state, it's
// part of a pipeline or a buffer, so it's only stored until the next draw.
//
//==========================================================================

struct FMatrix
{
	float m[16];	// [Karto] by columns

	void SetIdentity();
	void Multiply(const float *other);
};

enum EStateBits
{
	STB_DEPTHTEST = 1,
	STB_STENCILTEST = 2,
	STB_CULLFACE = 4,
	STB_OFFSETFILL = 8,
	STB_DEPTHCLAMP = 16,
	STB_SCISSORTEST = 32,
	STB_MULTISAMPLE = 64,
	STB_CLIPPLANE0 = 256,
};

class FPipelineState
{
public:
	enum { MAX_CLIPPLANES = 8, NUM_TEXTUREMATRICES = 8 };

	unsigned int mBits;
	bool mDepthMask;
	bool mColorMask;
	int mDepthFunc;
	int mFrontFace;
	int mStencilFunc, mStencilRef;
	int mStencilFail, mStencilDepthFail, mStencilPass;
	float mOffsetFactor, mOffsetUnits;
	float mDepthRange[2];
	int mViewport[4];
	int mScissor[4];
	float mClearColor[4];
	float mClipPlanes[MAX_CLIPPLANES][4];	// [Karto] in eye coordinates
	unsigned int mMatrixChange;

	FPipelineState();

	void Enable(int cap) { SetBit(cap, true); }
	void Disable(int cap) { SetBit(cap, false); }
	bool IsEnabled(int cap) const { return !!(mBits & GetBit(cap)); }

	void DepthMask(bool on)
	{
		mDepthMask = on;
		if (!gl.vulkan) glDepthMask(on);
	}

	void DepthFunc(int func)
	{
		mDepthFunc = func;
		if (!gl.vulkan) glDepthFunc(func);
	}

	void DepthRange(float n, float f)
	{
		mDepthRange[0] = n;
		mDepthRange[1] = f;
		if (!gl.vulkan) glDepthRange(n, f);
	}

	void ColorMask(bool on)
	{
		mColorMask = on;
		if (!gl.vulkan) glColorMask(on, on, on, on);
	}

	void StencilFunc(int func, int ref)
	{
		mStencilFunc = func;
		mStencilRef = ref;
		if (!gl.vulkan) glStencilFunc(func, ref, ~0);
	}

	void StencilOp(int fail, int depthfail, int pass)
	{
		mStencilFail = fail;
		mStencilDepthFail = depthfail;
		mStencilPass = pass;
		if (!gl.vulkan) glStencilOp(fail, depthfail, pass);
	}

	void PolygonOffset(float factor, float units)
	{
		mOffsetFactor = factor;
		mOffsetUnits = units;
		if (!gl.vulkan) glPolygonOffset(factor, units);
	}

	void FrontFace(int mode)
	{
		mFrontFace = mode;
		if (!gl.vulkan) glFrontFace(mode);
	}

	void Viewport(int x, int y, int w, int h);
	void Scissor(int x, int y, int w, int h);
	void ClearColor(float r, float g, float b, float a);
	void Clear(int buffers);
	void ClipPlane(int plane, const double *equation);

	void ActiveTexture(int unit);
	unsigned int GenTexture();
	void DeleteTexture(unsigned int texture);
	void BindTexture(unsigned int texture);
	void TexParameter(int parameter, int value);
	void TexImage(int format, int w, int h, bool mipmap, const void *data);
	void TexSubImage(int x, int y, int w, int h, const void *data);
	void CopyScreen(int w, int h);

	unsigned int GenQuery();
	void BeginQuery(unsigned int query);
	void EndQuery(unsigned int query);
	bool QueryReady(unsigned int query);
	unsigned int GetQuery(unsigned int query);

	void Flush();
	void ReadPixels(int x, int y, int w, int h, unsigned char *rgb);

	void MatrixMode(int mode);
	void LoadIdentity();
	void PushMatrix();
	void PopMatrix();
	void Rotate(float angle, float x, float y, float z);
	void Translate(float x, float y, float z);
	void Scale(float x, float y, float z);
	void Ortho(double left, double right, double bottom, double top, double znear, double zfar);
	void Frustum(double left, double right, double bottom, double top, double znear, double zfar);
	void Perspective(double fovy, double aspect, double znear, double zfar);
	void GetMatrix(int which, float *m) const;

	const FMatrix &ModelView() const { return mStacks[0].Last(); }
	const FMatrix &Projection() const { return mStacks[1].Last(); }
	const FMatrix &TextureMatrix(int unit) const { return mStacks[2 + unit].Last(); }

private:
	TArray<FMatrix> mStacks[2 + NUM_TEXTUREMATRICES];
	int mMatrixMode, mActiveTexture;

	FMatrix &Current()
	{
		mMatrixChange++;
		return mStacks[mMatrixMode == GL_TEXTURE ? 2 + mActiveTexture : mMatrixMode == GL_PROJECTION].Last();
	}

	static unsigned int GetBit(int cap);
	void SetBit(int cap, bool on);
};

extern FPipelineState gl_State;

#endif
