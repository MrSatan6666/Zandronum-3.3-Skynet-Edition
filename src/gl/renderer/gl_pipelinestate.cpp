/*
** gl_pipelinestate.cpp
**
**/

#include "gl/system/gl_system.h"
#include "tarray.h"
#include "doomtype.h"
#include "gl/renderer/gl_pipelinestate.h"
#include "gl/vulkan/vk_renderer.h"

FPipelineState gl_State;

//==========================================================================
//==========================================================================

FPipelineState::FPipelineState()
{
	mBits = STB_MULTISAMPLE;
	mDepthMask = mColorMask = true;
	mDepthFunc = GL_LESS;
	mFrontFace = GL_CCW;
	mStencilFunc = GL_ALWAYS;
	mStencilRef = 0;
	mStencilFail = mStencilDepthFail = mStencilPass = GL_KEEP;
	mOffsetFactor = mOffsetUnits = 0;
	mDepthRange[0] = 0;
	mDepthRange[1] = 1;
	memset(mViewport, 0, sizeof(mViewport));
	memset(mScissor, 0, sizeof(mScissor));
	memset(mClearColor, 0, sizeof(mClearColor));
	memset(mClipPlanes, 0, sizeof(mClipPlanes));
	mMatrixChange = 1;
	mMatrixMode = GL_MODELVIEW;
	mActiveTexture = 0;

	FMatrix identity;
	identity.SetIdentity();
	for (int i = 0; i < 2 + NUM_TEXTUREMATRICES; i++) mStacks[i].Push(identity);
}

unsigned int FPipelineState::GetBit(int cap)
{
	switch (cap)
	{
	case GL_DEPTH_TEST:				return STB_DEPTHTEST;
	case GL_STENCIL_TEST:			return STB_STENCILTEST;
	case GL_CULL_FACE:				return STB_CULLFACE;
	case GL_POLYGON_OFFSET_FILL:	return STB_OFFSETFILL;
	case GL_DEPTH_CLAMP:			return STB_DEPTHCLAMP;
	case GL_SCISSOR_TEST:			return STB_SCISSORTEST;
	case GL_MULTISAMPLE:			return STB_MULTISAMPLE;
	default:
		// [Karto] The portals ask for the plane before the first one.
		return cap >= GL_CLIP_PLANE0 && cap < GL_CLIP_PLANE0 + MAX_CLIPPLANES ? STB_CLIPPLANE0 << (cap - GL_CLIP_PLANE0) : 0;
	}
}

void FPipelineState::SetBit(int cap, bool on)
{
	if (on) mBits |= GetBit(cap);
	else mBits &= ~GetBit(cap);
	if (gl.vulkan) return;
	if (on) glEnable(cap);
	else glDisable(cap);
}

void FPipelineState::Viewport(int x, int y, int w, int h)
{
	mViewport[0] = x;
	mViewport[1] = y;
	mViewport[2] = w;
	mViewport[3] = h;
	if (!gl.vulkan) glViewport(x, y, w, h);
}

void FPipelineState::Scissor(int x, int y, int w, int h)
{
	mScissor[0] = x;
	mScissor[1] = y;
	mScissor[2] = w;
	mScissor[3] = h;
	if (!gl.vulkan) glScissor(x, y, w, h);
}

void FPipelineState::ClearColor(float r, float g, float b, float a)
{
	mClearColor[0] = r;
	mClearColor[1] = g;
	mClearColor[2] = b;
	mClearColor[3] = a;
	if (!gl.vulkan) glClearColor(r, g, b, a);
}

void FPipelineState::Clear(int buffers)
{
	if (gl.vulkan) vk->Clear(buffers);
	else glClear(buffers);
}

void FPipelineState::ClipPlane(int plane, const double *equation)
{
	if (!gl.vulkan)
	{
		glClipPlane(GL_CLIP_PLANE0 + plane, equation);
		return;
	}
	// [Karto] The equation is for the current modelview matrix. A plane is a row, so it needs the inverse of it.
	const float *m = ModelView().m;
	double inv[9];
	const double det = double(m[0]) * (double(m[5]) * m[10] - double(m[9]) * m[6]) -
		double(m[4]) * (double(m[1]) * m[10] - double(m[9]) * m[2]) + double(m[8]) * (double(m[1]) * m[6] - double(m[5]) * m[2]);
	if (det == 0) return;
	inv[0] = (double(m[5]) * m[10] - double(m[9]) * m[6]) / det;
	inv[1] = (double(m[8]) * m[6] - double(m[4]) * m[10]) / det;
	inv[2] = (double(m[4]) * m[9] - double(m[8]) * m[5]) / det;
	inv[3] = (double(m[9]) * m[2] - double(m[1]) * m[10]) / det;
	inv[4] = (double(m[0]) * m[10] - double(m[8]) * m[2]) / det;
	inv[5] = (double(m[8]) * m[1] - double(m[0]) * m[9]) / det;
	inv[6] = (double(m[1]) * m[6] - double(m[5]) * m[2]) / det;
	inv[7] = (double(m[4]) * m[2] - double(m[0]) * m[6]) / det;
	inv[8] = (double(m[0]) * m[5] - double(m[4]) * m[1]) / det;
	double w = equation[3];
	for (int i = 0; i < 3; i++)
	{
		const double v = equation[0] * inv[i] + equation[1] * inv[3 + i] + equation[2] * inv[6 + i];
		mClipPlanes[plane][i] = float(v);
		w -= v * m[12 + i];
	}
	mClipPlanes[plane][3] = float(w);
	mMatrixChange++;
}

//==========================================================================

void FPipelineState::ActiveTexture(int unit)
{
	mActiveTexture = unit;
	if (!gl.vulkan) glActiveTexture(GL_TEXTURE0 + unit);
}

unsigned int FPipelineState::GenTexture()
{
	if (gl.vulkan) return vk->GenTexture();
	unsigned int texture = 0;
	glGenTextures(1, &texture);
	return texture;
}

void FPipelineState::DeleteTexture(unsigned int texture)
{
	if (!gl.vulkan) glDeleteTextures(1, &texture);
	else if (vk != NULL) vk->DeleteTexture(texture);
}

void FPipelineState::BindTexture(unsigned int texture)
{
	if (gl.vulkan) vk->BindTexture(mActiveTexture, texture);
	else glBindTexture(GL_TEXTURE_2D, texture);
}

void FPipelineState::TexParameter(int parameter, int value)
{
	if (gl.vulkan) vk->TexParameter(mActiveTexture, parameter, value);
	else glTexParameteri(GL_TEXTURE_2D, parameter, value);
}

void FPipelineState::TexImage(int format, int w, int h, bool mipmap, const void *data)
{
	if (gl.vulkan)
	{
		vk->TexImage(mActiveTexture, w, h, mipmap, format == GL_ALPHA8, data);
		return;
	}
	glTexParameteri(GL_TEXTURE_2D, GL_GENERATE_MIPMAP, mipmap);
	glTexImage2D(GL_TEXTURE_2D, 0, format, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
}

void FPipelineState::TexSubImage(int x, int y, int w, int h, const void *data)
{
	if (gl.vulkan)
	{
		vk->TexSubImage(mActiveTexture, x, y, w, h, data);
		return;
	}
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, data);
}

void FPipelineState::CopyScreen(int w, int h)
{
	if (gl.vulkan) vk->CopyScreen(mActiveTexture, 0, 0, w, h);
	else glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, w, h);
}

//==========================================================================

unsigned int FPipelineState::GenQuery()
{
	if (gl.vulkan) return vk->GenQuery();
	unsigned int query = 0;
	glGenQueries(1, &query);
	return query;
}

void FPipelineState::BeginQuery(unsigned int query)
{
	if (gl.vulkan) vk->BeginQuery(query);
	else glBeginQuery(GL_SAMPLES_PASSED, query);
}

void FPipelineState::EndQuery(unsigned int query)
{
	if (gl.vulkan) vk->EndQuery(query);
	else glEndQuery(GL_SAMPLES_PASSED);
}

bool FPipelineState::QueryReady(unsigned int query)
{
	if (gl.vulkan) return vk->QueryReady(query);
	GLuint avail = 0;
	glGetQueryObjectuiv(query, GL_QUERY_RESULT_AVAILABLE, &avail);
	return avail != 0;
}

unsigned int FPipelineState::GetQuery(unsigned int query)
{
	if (gl.vulkan) return vk->GetQuery(query);
	GLuint samples = 1;
	glGetQueryObjectuiv(query, GL_QUERY_RESULT, &samples);
	return samples;
}

//==========================================================================
//==========================================================================

void FPipelineState::Flush()
{
	if (gl.vulkan) vk->Submit();
	else glFlush();
}

void FPipelineState::ReadPixels(int x, int y, int w, int h, unsigned char *rgb)
{
	if (gl.vulkan)
	{
		vk->ReadPixels(x, y, w, h, rgb);
		return;
	}
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	glReadPixels(x, y, w, h, GL_RGB, GL_UNSIGNED_BYTE, rgb);
	glPixelStorei(GL_PACK_ALIGNMENT, 4);
}

//==========================================================================

void FMatrix::SetIdentity()
{
	memset(m, 0, sizeof(m));
	m[0] = m[5] = m[10] = m[15] = 1.f;
}

void FMatrix::Multiply(const float *other)
{
	float r[16];
	for (int c = 0; c < 4; c++)
	{
		for (int i = 0; i < 4; i++)
		{
			r[c * 4 + i] = m[i] * other[c * 4] + m[4 + i] * other[c * 4 + 1] + m[8 + i] * other[c * 4 + 2] + m[12 + i] * other[c * 4 + 3];
		}
	}
	memcpy(m, r, sizeof(m));
}

void FPipelineState::MatrixMode(int mode)
{
	mMatrixMode = mode;
	if (!gl.vulkan) glMatrixMode(mode);
}

void FPipelineState::LoadIdentity()
{
	if (gl.vulkan) Current().SetIdentity();
	else glLoadIdentity();
}

void FPipelineState::PushMatrix()
{
	if (!gl.vulkan)
	{
		glPushMatrix();
		return;
	}
	const FMatrix copy = Current();
	mStacks[mMatrixMode == GL_TEXTURE ? 2 + mActiveTexture : mMatrixMode == GL_PROJECTION].Push(copy);
}

void FPipelineState::PopMatrix()
{
	if (!gl.vulkan)
	{
		glPopMatrix();
		return;
	}
	TArray<FMatrix> &stack = mStacks[mMatrixMode == GL_TEXTURE ? 2 + mActiveTexture : mMatrixMode == GL_PROJECTION];
	if (stack.Size() > 1) stack.Resize(stack.Size() - 1);
	mMatrixChange++;
}

void FPipelineState::Rotate(float angle, float x, float y, float z)
{
	if (!gl.vulkan)
	{
		glRotatef(angle, x, y, z);
		return;
	}
	const double len = sqrt(double(x) * x + double(y) * y + double(z) * z);
	if (len == 0) return;
	const double a = angle * (3.14159265358979323846 / 180), c = cos(a), s = sin(a), t = 1 - c;
	const double dx = x / len, dy = y / len, dz = z / len;
	const float r[16] =
	{
		float(dx * dx * t + c), float(dy * dx * t + dz * s), float(dx * dz * t - dy * s), 0,
		float(dx * dy * t - dz * s), float(dy * dy * t + c), float(dy * dz * t + dx * s), 0,
		float(dx * dz * t + dy * s), float(dy * dz * t - dx * s), float(dz * dz * t + c), 0,
		0, 0, 0, 1
	};
	Current().Multiply(r);
}

void FPipelineState::Translate(float x, float y, float z)
{
	if (!gl.vulkan)
	{
		glTranslatef(x, y, z);
		return;
	}
	float *m = Current().m;
	for (int i = 0; i < 4; i++) m[12 + i] += m[i] * x + m[4 + i] * y + m[8 + i] * z;
}

void FPipelineState::Scale(float x, float y, float z)
{
	if (!gl.vulkan)
	{
		glScalef(x, y, z);
		return;
	}
	float *m = Current().m;
	for (int i = 0; i < 4; i++)
	{
		m[i] *= x;
		m[4 + i] *= y;
		m[8 + i] *= z;
	}
}

void FPipelineState::Ortho(double left, double right, double bottom, double top, double znear, double zfar)
{
	if (!gl.vulkan)
	{
		glOrtho(left, right, bottom, top, znear, zfar);
		return;
	}
	const float o[16] =
	{
		float(2 / (right - left)), 0, 0, 0,
		0, float(2 / (top - bottom)), 0, 0,
		0, 0, float(-2 / (zfar - znear)), 0,
		float(-(right + left) / (right - left)), float(-(top + bottom) / (top - bottom)), float(-(zfar + znear) / (zfar - znear)), 1
	};
	Current().Multiply(o);
}

void FPipelineState::Frustum(double left, double right, double bottom, double top, double znear, double zfar)
{
	if (!gl.vulkan)
	{
		glFrustum(left, right, bottom, top, znear, zfar);
		return;
	}
	const float f[16] =
	{
		float(2 * znear / (right - left)), 0, 0, 0,
		0, float(2 * znear / (top - bottom)), 0, 0,
		float((right + left) / (right - left)), float((top + bottom) / (top - bottom)), float(-(zfar + znear) / (zfar - znear)), -1,
		0, 0, float(-2 * zfar * znear / (zfar - znear)), 0
	};
	Current().Multiply(f);
}

void FPipelineState::Perspective(double fovy, double aspect, double znear, double zfar)
{
	if (!gl.vulkan)
	{
		gluPerspective(fovy, aspect, znear, zfar);
		return;
	}
	const double top = znear * tan(fovy * (3.14159265358979323846 / 360));
	Frustum(-top * aspect, top * aspect, -top, top, znear, zfar);
}

void FPipelineState::GetMatrix(int which, float *m) const
{
	if (!gl.vulkan) glGetFloatv(which == GL_MODELVIEW ? GL_MODELVIEW_MATRIX : GL_PROJECTION_MATRIX, m);
	else memcpy(m, which == GL_MODELVIEW ? ModelView().m : Projection().m, 16 * sizeof(float));
}
