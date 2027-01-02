/*
** vk_renderer.h
** Draws with Vulkan instead of OpenGL
**
**/

#ifndef __VK_RENDERER_H
#define __VK_RENDERER_H

//==========================================================================
// [Karto] The picture is drawn into an image that's laid out like OpenGL's
// framebuffer, with the lowest line first. So all coordinates are the same as
// with OpenGL, and only Present has to turn it around.
//
// Every command buffer has a number. What it used may only be changed or
// deleted when it's done.
//
//==========================================================================

struct FVkImpl;

// [Karto] Must be the same as in shaders/vulkan/uniforms.inc.
struct FVkParams
{
	float fogcolor[4];
	float glowtop[4];
	float glowbottom[4];
	float texgennormal[4];		// [Karto] sphere mapping if [3] isn't 0
	float camerapos[3];
	float desaturation;
	float dlightcolor[3];
	float timer;
	float colormapstart[3];
	int fogenabled;
	float colormaprange[3];
	int texturemode;
	float alphathreshold;
	int lightbase;
	int textured;
	int padding;
	float viewvector[2];		// [Karto] sprites are at a right angle to it
	float padding2[2];
};

struct FVkSprite
{
	float x, y;
	int record;					// [Karto] in units of 16 bytes
};

class FVulkanRenderer
{
	FVkImpl *d;

	FVulkanRenderer(FVkImpl *impl);
	~FVulkanRenderer();

public:
	enum EBufferKind { BUF_VERTEX, BUF_INDEX, NUM_BUFFERKINDS };
	enum { TEXTURE_UNITS = 2 };
	enum { SHADER_FIXED, SHADER_BURN };

	FVkParams mParams;

	static bool Create(void *window, int width, int height, bool debug);
	static void Destroy();

	void SetVSync(bool on);
	void RenewSwapchain();
	void Present(bool finish);
	void Submit();
	void Clear(int buffers);
	void ReadPixels(int x, int y, int w, int h, unsigned char *rgb);

	unsigned int GenTexture();
	void DeleteTexture(unsigned int id);
	void BindTexture(int unit, unsigned int id);
	void TexImage(int unit, int w, int h, bool mipmap, bool alphaonly, const void *data);
	void TexSubImage(int unit, int x, int y, int w, int h, const void *data);
	void TexParameter(int unit, int parameter, int value);
	void CopyScreen(int unit, int x, int y, int w, int h);
	void CopyTexture(int unit, unsigned int from, int w, int h);
	int MaxTextureSize() const;

	unsigned int NewStreamBuffer(EBufferKind kind, unsigned int size, unsigned int oldbuffer, char *&map);
	unsigned int CreateBuffer(EBufferKind kind, unsigned int size);
	void UpdateBuffer(unsigned int id, unsigned int offset, unsigned int size, const void *data);
	void DeleteBuffer(unsigned int id);
	float *NewLights(unsigned int count);

	int CompileShader(const char *name, const char *defines, const char *source);
	void SetShader(int index);

	// [Karto] Each range is a number of indices and the offset of the first one in bytes.
	void SetBlend(int src, int dst, int equation, int alphafunc);
	void Draw(int primtype, unsigned int vertexbuffer, unsigned int indexbuffer, const int *counts, const void *const *offsets, unsigned int ranges);

	char *NewSpriteRecords(unsigned int size, int &base);
	bool SpriteRecordsFit(unsigned int size) const;
	FVkSprite *NewSprites(unsigned int count);
	void DrawSprites(unsigned int first, unsigned int count);
	// [Karto] Changes when the next draw would need other settings than at the last call.
	unsigned int DrawState();

	unsigned int GenQuery();
	void BeginQuery(unsigned int id);
	void EndQuery(unsigned int id);
	bool QueryReady(unsigned int id);
	unsigned int GetQuery(unsigned int id);
};

extern FVulkanRenderer *vk;

#endif
