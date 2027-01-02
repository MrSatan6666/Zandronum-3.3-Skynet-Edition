/*
** vk_renderer.cpp
** Draws with Vulkan instead of OpenGL
**
**/

#include "gl/system/gl_system.h"
#include "tarray.h"
#include "doomtype.h"
#include "templates.h"
#include "w_wad.h"
#include "i_system.h"
#include "gl/system/gl_interface.h"
#include "gl/renderer/gl_pipelinestate.h"
#include "gl/vulkan/vk_renderer.h"
#include "c_cvars.h"

// [Karto] Same as in gl_system.h: Windows has a different DWORD.
#define DWORD WINDOWS_DWORD
#include <zvulkan/vulkanbuilders.h>
#include <zvulkan/vulkancompatibledevice.h>
#include <zvulkan/vulkanswapchain.h>
#include <zvulkan/vulkansurface.h>
#include "gl/vulkan/vk_dxgi.h"
#undef DWORD

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>

FVulkanRenderer *vk;

CUSTOM_CVAR(Bool, vid_vulkan_dxgi, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG | CVAR_NOINITCALL)
{
	if (vk != NULL) vk->RenewSwapchain();
}

void VulkanPrintLog(const char *typestr, const std::string &msg)
{
	// [Karto] The fixed shaders don't read everything the vertex shader writes.
	if (msg.find("no corresponding Input") != std::string::npos) return;
	Printf("Vulkan %s: %s\n", typestr, msg.c_str());
}

void VulkanError(const char *text)
{
	throw std::runtime_error(text);
}

static void Check(VkResult result, const char *what)
{
	if (result >= VK_SUCCESS) return;
	// [Karto] While it's starting there's still OpenGL.
	if (vk == NULL) CheckVulkanError(result, what);
	I_FatalError("Vulkan: %s failed (%s)", what, VkResultToString(result).c_str());
}

//==========================================================================
//==========================================================================

enum
{
	FRAMES_IN_FLIGHT = 3,	// [Karto] as many as OpenGL drivers normally allow
	UNIFORM_CHUNK = 1024*1024,
	LIGHT_CHUNK = 4*1024*1024,
	STAGING_CHUNK = 8*1024*1024,
	RECORD_CHUNK = 4*1024*1024,
	INSTANCE_CHUNK = 1024*1024,
	SETS_PER_POOL = 1024,
	QUERIES_PER_POOL = 1024,
	NUM_CLIPPLANES = 8,
};

struct FVkMatrices
{
	float mvp[16];
	float modelview[16];
	float model[16];
	float texture[16];
	float clipplanes[NUM_CLIPPLANES][4];
};

struct FVkDescriptorSet
{
	VkDescriptorSet set;
	VkDescriptorPool pool;
};

struct FVkSampler
{
	unsigned int key;
	VkSampler sampler;
};

struct FVkTextureSet : public FVkDescriptorSet
{
	unsigned int samplerkey;
};

struct FVkTexture
{
	VkImage image;
	VmaAllocation allocation;
	VkImageView view;
	int width, height, levels;
	int wraps, wrapt, minfilter, magfilter, anisotropy;
	uint64_t used;
	TArray<FVkTextureSet> sets;
	int lastset;
};

struct FVkBuffer
{
	VkBuffer buffer;
	VmaAllocation allocation;
	char *map;
	unsigned int size;
	int kind;
	uint64_t used;
	bool free;
};

struct FVkChunk
{
	VkBuffer buffer;
	VmaAllocation allocation;
	char *map;
	VkDeviceSize size;
	uint64_t used;
	FVkDescriptorSet set;
};

struct FVkRing
{
	VkBufferUsageFlags usage;
	VkDeviceSize chunksize;
	std::vector<FVkChunk *> old;
	FVkChunk *current;
	VkDeviceSize pos;
};

struct FVkSubmit
{
	uint64_t serial;
	VkCommandBuffer upload, commands;
	VkFence fence;
};

struct FVkJob
{
	FVkSubmit submit;
	bool upload, present, finish;
};

struct FVkPresentSlot
{
	VkCommandBuffer commands;
	VkFence fence;
	std::unique_ptr<VulkanSemaphore> acquired;
};

struct FVkRetired
{
	uint64_t serial;
	VkImage image;
	VmaAllocation allocation;
	VkImageView view;
	VkBuffer buffer;
	TArray<FVkTextureSet> sets;
};

struct FVkShader
{
	VkShaderModule module;
};

//==========================================================================
//==========================================================================

struct FVkDrawState
{
	uint64_t key;
	FVkParams params;
	unsigned int bound[FVulkanRenderer::TEXTURE_UNITS];
	unsigned int matrix;
};

struct FVkImpl
{
	std::shared_ptr<VulkanInstance> instance;
	std::shared_ptr<VulkanSurface> surface;
	std::shared_ptr<VulkanDevice> device;
	std::shared_ptr<VulkanSwapChain> swapchain;
#ifdef _WIN32
	std::unique_ptr<FVkDxgi> dxgi;
#endif
	VkDevice dev;
	VmaAllocator allocator;

	int width, height;
	bool vsync, swapchaindirty;
	VkFormat depthformat;
	VkDeviceSize uniformalign;

	VkCommandPool pool;
	uint64_t serial, done;
	FVkSubmit current;
	bool uploadused, commandsused, inpass;
	std::deque<FVkSubmit> inflight;
	std::vector<FVkSubmit> unused;
	std::deque<uint64_t> frames;
	std::deque<FVkRetired> retired;

	VkImage colorimage, depthimage;
	VmaAllocation colormemory, depthmemory;
	VkImageView colorview, depthview;
	VkRenderPass passload, passclear;
	VkFramebuffer framebuffer;

	VkRenderPass presentpass;
	VkFormat presentformat;
	VkImageLayout presentfinallayout;
	int presentwidth, presentheight;
	VkPipelineLayout presentlayout;
	VkPipeline presentpipeline;
	FVkDescriptorSet presentset;
	std::vector<VkFramebuffer> presentbuffers;
	std::vector<std::unique_ptr<VulkanSemaphore>> presentsemaphores;
	VkCommandPool presentpool;
	FVkPresentSlot presentslots[FRAMES_IN_FLIGHT + 1];
	unsigned int framecount;

	// [Karto] Windows takes a while to accept a picture, so all this happens on its own thread. Only that one uses the queue
	// and, after its creation, the swapchain.
	std::thread worker;
	std::mutex mutex;
	std::condition_variable wake, ready;
	std::deque<FVkJob> jobs;
	uint64_t submitted;
	bool quit;
	std::atomic<bool> presentlost;
	std::string error;

	VkDescriptorSetLayout uniformlayout, lightlayout, texturelayout;
	VkPipelineLayout layout;
	std::vector<VkDescriptorPool> setpools;
	std::vector<FVkSampler> samplers;

	FVkRing uniforms, lights, staging, records, instances;
	VkDeviceSize instancepos;

	TArray<FVkTexture *> textures;
	TArray<unsigned int> freetextures;
	unsigned int bound[FVulkanRenderer::TEXTURE_UNITS];
	unsigned int defaulttexture;

	TArray<FVkBuffer> buffers;

	std::vector<VkQueryPool> querypools;
	TArray<uint64_t> queryserial;

	std::vector<FVkShader> shaders;
	VkShaderModule vertexshader, vertexshaderclip, spriteshader;
	VkPipelineCache pipelinecache;
	std::unordered_map<uint64_t, VkPipeline> pipelines;
	int shader;
	int blendsrc, blenddst, blendeq, alphafunc;

	uint64_t lastkey;
	FVkDrawState drawstate;
	unsigned int drawstates;
	VkPipeline lastpipeline;
	VkBuffer lastvertices, lastindices;
	VkDescriptorSet lastsets[2 + FVulkanRenderer::TEXTURE_UNITS];
	VkViewport lastviewport;
	VkRect2D lastscissor;
	int laststencilref;
	float lastoffset[2];
	unsigned int lastmatrix;
	FVkChunk *matrixchunk, *paramchunk;
	uint32_t matrixoffset, paramoffset, lastoffsets[2];
	FVkParams lastparams;

	void Init(void *window, int w, int h, bool debug);
	void Shutdown();
	void CreateTargets();
	void CreatePresent();
	void CreateLayouts();

	void CreateImage(int w, int h, int levels, VkFormat format, VkImageUsageFlags usage, VkImage &image, VmaAllocation &allocation);
	VkImageView CreateView(VkImage image, VkFormat format, VkImageAspectFlags aspect, int levels, bool alphaonly);
	void CreateMappedBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool readback, VkBuffer &buffer, VmaAllocation &allocation, char *&map);
	FVkDescriptorSet AllocateSet(VkDescriptorSetLayout setlayout);
	VkSampler GetSampler(unsigned int key);
	VkShaderModule Compile(ShaderType type, const char *name, const std::vector<std::string> &source);
	std::string ReadShader(const char *name);

	void BeginCommands();
	void Submit(bool present = false, bool finish = false);
	void RunJobs();
	void RunJob(const FVkJob &job);
	void PresentPicture(const FVkJob *job = NULL);
	void WaitIdle();
	uint64_t LastSent();
	void CheckError();
	void UpdateDone();
	void WaitFor(uint64_t number);
	void FreeRetired();
	void ForgetState();

	VkDeviceSize Allocate(FVkRing &ring, VkDeviceSize size, VkDeviceSize align);
	void RetireTexture(FVkTexture *tex);
	void Barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags srcaccess, VkAccessFlags dstaccess,
		VkPipelineStageFlags srcstage, VkPipelineStageFlags dststage, int level = 0, int levels = VK_REMAINING_MIP_LEVELS, VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT);

	void BeginPass(bool clear = false);
	void EndPass();
	uint64_t PipelineKey(int primtype) const;
	VkPipeline CreatePipeline(uint64_t key);
	void PrepareDraw(int primtype, const FVkRing &storage);
	void BindTextureSet(int unit);
	void UpdateSwapchain();
};

//==========================================================================

FVulkanRenderer::FVulkanRenderer(FVkImpl *impl) : d(impl)
{
	memset(&mParams, 0, sizeof(mParams));
	mParams.textured = 1;
}

FVulkanRenderer::~FVulkanRenderer()
{
	d->Shutdown();
	delete d;
}

bool FVulkanRenderer::Create(void *window, int width, int height, bool debug)
{
	static_assert(sizeof(FVkParams) == 160, "must match uniforms.inc");
	Destroy();
	FVkImpl *impl = new FVkImpl();	// [Karto] all 0, so that Shutdown can always be used
	try
	{
		impl->Init(window, width, height, debug);
	}
	catch (const std::exception &err)
	{
		Printf("Vulkan can't be used: %s\n", err.what());
		if (impl->dev != VK_NULL_HANDLE) impl->Shutdown();	// [Karto] OpenGL needs the window now
		delete impl;
		return false;
	}
	vk = new FVulkanRenderer(impl);

	FMemLump fixedshader = Wads.ReadLump(Wads.GetNumForFullName("shaders/vulkan/fixed.fp"));
	const FString source = fixedshader.GetString().GetChars();
	if (vk->CompileShader("fixed", "", source) != SHADER_FIXED || vk->CompileShader("burn", "#define BURN\n", source) != SHADER_BURN)
	{
		Destroy();
		return false;
	}
	const unsigned char white[] = { 255, 255, 255, 255 };
	impl->defaulttexture = vk->GenTexture();
	vk->BindTexture(0, impl->defaulttexture);
	vk->TexImage(0, 1, 1, false, false, white);
	vk->BindTexture(0, 0);
	return true;
}

void FVulkanRenderer::Destroy()
{
	if (vk != NULL) delete vk;
	vk = NULL;
}

void FVkImpl::Init(void *window, int w, int h, bool debug)
{
	static bool initialized;
	if (!initialized)
	{
		initialized = true;
		ShaderBuilder::Init();
	}

	width = w;
	height = h;
	vsync = false;
	swapchaindirty = true;
	serial = 1;
	done = 0;
	uploadused = commandsused = inpass = false;
	current.serial = 0;
	framecount = 0;
	memset(&drawstate, 0, sizeof(drawstate));
	drawstates = 0;
	presentpass = VK_NULL_HANDLE;
	presentpipeline = VK_NULL_HANDLE;
	presentformat = VK_FORMAT_UNDEFINED;
	presentfinallayout = VK_IMAGE_LAYOUT_UNDEFINED;
	shader = 0;
	blendsrc = GL_SRC_ALPHA;
	blenddst = GL_ONE_MINUS_SRC_ALPHA;
	blendeq = GL_FUNC_ADD;
	alphafunc = 0;
	memset(bound, 0, sizeof(bound));
	matrixchunk = paramchunk = NULL;

	instance = VulkanInstanceBuilder().RequireSurfaceExtensions().DebugLayer(debug).Create();
#ifdef _WIN32
	surface = VulkanSurfaceBuilder().Win32Window((HWND)window).Create(instance);
#else
	VulkanError("not supported on this system yet");
#endif
	VulkanDeviceBuilder builder;
	builder.Surface(surface);
#ifdef _WIN32
	builder.OptionalExtension(VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);
	builder.OptionalExtension(VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME);
	builder.OptionalExtension(VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
#endif
	std::vector<VulkanCompatibleDevice> devices = builder.FindDevices(instance);
	if (devices.empty()) VulkanError("no graphics card with Vulkan support found");
	device = std::make_shared<VulkanDevice>(instance, surface, devices[0]);
	dev = device->device;
	allocator = device->allocator;
	const VkPhysicalDeviceProperties &props = device->PhysicalDevice.Properties.Properties;
	uniformalign = MAX<VkDeviceSize>(props.limits.minUniformBufferOffsetAlignment, 16);
	if (!device->EnabledFeatures.Features.depthClamp || !device->EnabledFeatures.Features.shaderClipDistance) VulkanError("the graphics card can't clip like OpenGL");
	Printf("Vulkan device: %s, Vulkan %d.%d.%d\n", props.deviceName, VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion));

	VkCommandPoolCreateInfo poolinfo = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
	poolinfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	poolinfo.queueFamilyIndex = device->GraphicsFamily;
	Check(vkCreateCommandPool(dev, &poolinfo, NULL, &pool), "vkCreateCommandPool");

	FVkRing *rings[] = { &uniforms, &lights, &staging, &records, &instances };
	const VkBufferUsageFlags usages[] = { VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT };
	const VkDeviceSize sizes[] = { UNIFORM_CHUNK, LIGHT_CHUNK, STAGING_CHUNK, RECORD_CHUNK, INSTANCE_CHUNK };
	for (int i = 0; i < int(countof(rings)); i++)
	{
		rings[i]->usage = usages[i];
		rings[i]->chunksize = sizes[i];
		rings[i]->current = NULL;
		rings[i]->pos = 0;
	}

	CreateLayouts();
	CreateTargets();
	CreatePresent();

	const std::string version = "#version 450\n", inc = ReadShader("uniforms.inc"), vp = ReadShader("main.vp");
	vertexshader = Compile(ShaderType::Vertex, "main.vp", { version, inc, vp });
	vertexshaderclip = Compile(ShaderType::Vertex, "main.vp", { version, "#define CLIPPLANES 8\n", inc, vp });
	spriteshader = Compile(ShaderType::Vertex, "main.vp", { version, "#define SPRITES\n", inc, vp });

	VkPipelineCacheCreateInfo cacheinfo = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
	Check(vkCreatePipelineCache(dev, &cacheinfo, NULL, &pipelinecache), "vkCreatePipelineCache");

	Check(vkCreateCommandPool(dev, &poolinfo, NULL, &presentpool), "vkCreateCommandPool");
	for (int i = 0; i <= FRAMES_IN_FLIGHT; i++)
	{
		FVkPresentSlot &slot = presentslots[i];
		VkCommandBufferAllocateInfo info = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
		info.commandPool = presentpool;
		info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		info.commandBufferCount = 1;
		Check(vkAllocateCommandBuffers(dev, &info, &slot.commands), "vkAllocateCommandBuffers");
		VkFenceCreateInfo fenceinfo = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
		fenceinfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
		Check(vkCreateFence(dev, &fenceinfo, NULL, &slot.fence), "vkCreateFence");
		slot.acquired.reset(new VulkanSemaphore(device.get()));
	}

	// [Karto] There must always be something in the descriptor sets.
	Allocate(uniforms, 16, uniformalign);
	Allocate(lights, 16, 16);

	worker = std::thread([this] { RunJobs(); });
}

void FVkImpl::Shutdown()
{
	if (worker.joinable())
	{
		{
			std::lock_guard<std::mutex> lock(mutex);
			quit = true;
		}
		wake.notify_one();
		worker.join();
	}
	vkDeviceWaitIdle(dev);
	if (current.serial != 0)
	{
		EndPass();
		vkEndCommandBuffer(current.upload);
		vkEndCommandBuffer(current.commands);
		unused.push_back(current);
	}
	for (size_t i = 0; i < inflight.size(); i++) unused.push_back(inflight[i]);
	done = serial;
	for (unsigned int i = 0; i < textures.Size(); i++)
	{
		if (textures[i] == NULL) continue;
		RetireTexture(textures[i]);
		delete textures[i];
	}
	FreeRetired();
	for (unsigned int i = 0; i < buffers.Size(); i++)
	{
		if (buffers[i].buffer != VK_NULL_HANDLE) vmaDestroyBuffer(allocator, buffers[i].buffer, buffers[i].allocation);
	}
	FVkRing *rings[] = { &uniforms, &lights, &staging, &records, &instances };
	for (int i = 0; i < int(countof(rings)); i++)
	{
		if (rings[i]->current != NULL) rings[i]->old.push_back(rings[i]->current);
		for (size_t j = 0; j < rings[i]->old.size(); j++)
		{
			vmaDestroyBuffer(allocator, rings[i]->old[j]->buffer, rings[i]->old[j]->allocation);
			delete rings[i]->old[j];
		}
	}
	for (auto &p : pipelines) vkDestroyPipeline(dev, p.second, NULL);
	vkDestroyPipelineCache(dev, pipelinecache, NULL);
	for (size_t i = 0; i < shaders.size(); i++) vkDestroyShaderModule(dev, shaders[i].module, NULL);
	vkDestroyShaderModule(dev, vertexshader, NULL);
	vkDestroyShaderModule(dev, vertexshaderclip, NULL);
	vkDestroyShaderModule(dev, spriteshader, NULL);
	for (size_t i = 0; i < querypools.size(); i++) vkDestroyQueryPool(dev, querypools[i], NULL);
	for (size_t i = 0; i < samplers.size(); i++) vkDestroySampler(dev, samplers[i].sampler, NULL);
	for (size_t i = 0; i < setpools.size(); i++) vkDestroyDescriptorPool(dev, setpools[i], NULL);
	for (size_t i = 0; i < presentbuffers.size(); i++) vkDestroyFramebuffer(dev, presentbuffers[i], NULL);
#ifdef _WIN32
	dxgi.reset();
#endif
	presentsemaphores.clear();
	for (int i = 0; i <= FRAMES_IN_FLIGHT; i++)
	{
		vkDestroyFence(dev, presentslots[i].fence, NULL);
		presentslots[i].acquired.reset();
	}
	vkDestroyCommandPool(dev, presentpool, NULL);
	if (presentpipeline != VK_NULL_HANDLE) vkDestroyPipeline(dev, presentpipeline, NULL);
	if (presentpass != VK_NULL_HANDLE) vkDestroyRenderPass(dev, presentpass, NULL);
	vkDestroyPipelineLayout(dev, presentlayout, NULL);
	vkDestroyPipelineLayout(dev, layout, NULL);
	vkDestroyDescriptorSetLayout(dev, uniformlayout, NULL);
	vkDestroyDescriptorSetLayout(dev, lightlayout, NULL);
	vkDestroyDescriptorSetLayout(dev, texturelayout, NULL);
	vkDestroyFramebuffer(dev, framebuffer, NULL);
	vkDestroyRenderPass(dev, passload, NULL);
	vkDestroyRenderPass(dev, passclear, NULL);
	vkDestroyImageView(dev, colorview, NULL);
	vkDestroyImageView(dev, depthview, NULL);
	vmaDestroyImage(allocator, colorimage, colormemory);
	vmaDestroyImage(allocator, depthimage, depthmemory);
	for (size_t i = 0; i < unused.size(); i++) vkDestroyFence(dev, unused[i].fence, NULL);
	vkDestroyCommandPool(dev, pool, NULL);
	swapchain.reset();
	device.reset();
	surface.reset();
	instance.reset();
}

void FVkImpl::CreateLayouts()
{
	VkDescriptorSetLayoutBinding bindings[2] = {};
	VkDescriptorSetLayoutCreateInfo info = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
	info.pBindings = bindings;

	info.bindingCount = 2;
	for (int i = 0; i < 2; i++)
	{
		bindings[i].binding = i;
		bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		bindings[i].descriptorCount = 1;
		bindings[i].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
	}
	Check(vkCreateDescriptorSetLayout(dev, &info, NULL, &uniformlayout), "vkCreateDescriptorSetLayout");

	info.bindingCount = 1;
	bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	Check(vkCreateDescriptorSetLayout(dev, &info, NULL, &lightlayout), "vkCreateDescriptorSetLayout");

	bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
	Check(vkCreateDescriptorSetLayout(dev, &info, NULL, &texturelayout), "vkCreateDescriptorSetLayout");

	VkDescriptorSetLayout sets[2 + FVulkanRenderer::TEXTURE_UNITS] = { uniformlayout, lightlayout };
	for (int i = 0; i < FVulkanRenderer::TEXTURE_UNITS; i++) sets[2 + i] = texturelayout;
	VkPipelineLayoutCreateInfo layoutinfo = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
	layoutinfo.setLayoutCount = countof(sets);
	layoutinfo.pSetLayouts = sets;
	Check(vkCreatePipelineLayout(dev, &layoutinfo, NULL, &layout), "vkCreatePipelineLayout");

	layoutinfo.setLayoutCount = 1;
	layoutinfo.pSetLayouts = &texturelayout;
	const VkPushConstantRange constants = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(int) };
	layoutinfo.pushConstantRangeCount = 1;
	layoutinfo.pPushConstantRanges = &constants;
	Check(vkCreatePipelineLayout(dev, &layoutinfo, NULL, &presentlayout), "vkCreatePipelineLayout");
}

void FVkImpl::CreateTargets()
{
	VkFormatProperties props;
	vkGetPhysicalDeviceFormatProperties(device->PhysicalDevice.Device, VK_FORMAT_D24_UNORM_S8_UINT, &props);
	depthformat = (props.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT;

	const VkFormat colorformat = VK_FORMAT_R8G8B8A8_UNORM;
	const VkImageAspectFlags depthaspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
	CreateImage(width, height, 1, colorformat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, colorimage, colormemory);
	CreateImage(width, height, 1, depthformat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, depthimage, depthmemory);
	colorview = CreateView(colorimage, colorformat, VK_IMAGE_ASPECT_COLOR_BIT, 1, false);
	depthview = CreateView(depthimage, depthformat, depthaspect, 1, false);

	VkAttachmentDescription attachments[2] = {};
	attachments[0].format = colorformat;
	attachments[0].samples = VK_SAMPLE_COUNT_1_BIT;
	attachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
	attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	attachments[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	attachments[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	attachments[0].initialLayout = attachments[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	attachments[1].format = depthformat;
	attachments[1].samples = VK_SAMPLE_COUNT_1_BIT;
	attachments[1].loadOp = attachments[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
	attachments[1].storeOp = attachments[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
	attachments[1].initialLayout = attachments[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	const VkAttachmentReference color = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
	const VkAttachmentReference depth = { 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
	VkSubpassDescription subpass = {};
	subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	subpass.colorAttachmentCount = 1;
	subpass.pColorAttachments = &color;
	subpass.pDepthStencilAttachment = &depth;
	const VkPipelineStageFlags stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	VkSubpassDependency dependency = {};
	dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
	dependency.srcStageMask = dependency.dstStageMask = stages;
	dependency.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	dependency.dstAccessMask = dependency.srcAccessMask | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
	VkRenderPassCreateInfo info = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
	info.attachmentCount = 2;
	info.pAttachments = attachments;
	info.subpassCount = 1;
	info.pSubpasses = &subpass;
	info.dependencyCount = 1;
	info.pDependencies = &dependency;
	Check(vkCreateRenderPass(dev, &info, NULL, &passload), "vkCreateRenderPass");
	attachments[1].loadOp = attachments[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	Check(vkCreateRenderPass(dev, &info, NULL, &passclear), "vkCreateRenderPass");

	const VkImageView views[] = { colorview, depthview };
	VkFramebufferCreateInfo fbinfo = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
	fbinfo.renderPass = passload;
	fbinfo.attachmentCount = 2;
	fbinfo.pAttachments = views;
	fbinfo.width = width;
	fbinfo.height = height;
	fbinfo.layers = 1;
	Check(vkCreateFramebuffer(dev, &fbinfo, NULL, &framebuffer), "vkCreateFramebuffer");

	BeginCommands();
	uploadused = true;
	Barrier(current.upload, colorimage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
	Barrier(current.upload, depthimage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, depthaspect);
	const VkClearColorValue black = {};
	const VkClearDepthStencilValue far_ = { 1.f, 0 };
	const VkImageSubresourceRange colorrange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }, depthrange = { depthaspect, 0, 1, 0, 1 };
	vkCmdClearColorImage(current.upload, colorimage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &colorrange);
	vkCmdClearDepthStencilImage(current.upload, depthimage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &far_, 1, &depthrange);
	Barrier(current.upload, colorimage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, dependency.dstAccessMask & ~(VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT), VK_PIPELINE_STAGE_TRANSFER_BIT, stages);
	Barrier(current.upload, depthimage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, stages, 0, 1, depthaspect);
}

void FVkImpl::CreateImage(int w, int h, int levels, VkFormat format, VkImageUsageFlags usage, VkImage &image, VmaAllocation &allocation)
{
	VkImageCreateInfo info = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
	info.imageType = VK_IMAGE_TYPE_2D;
	info.format = format;
	info.extent.width = w;
	info.extent.height = h;
	info.extent.depth = 1;
	info.mipLevels = levels;
	info.arrayLayers = 1;
	info.samples = VK_SAMPLE_COUNT_1_BIT;
	info.tiling = VK_IMAGE_TILING_OPTIMAL;
	info.usage = usage;
	VmaAllocationCreateInfo allocinfo = {};
	allocinfo.usage = VMA_MEMORY_USAGE_AUTO;
	Check(vmaCreateImage(allocator, &info, &allocinfo, &image, &allocation, NULL), "vmaCreateImage");
}

VkImageView FVkImpl::CreateView(VkImage image, VkFormat format, VkImageAspectFlags aspect, int levels, bool alphaonly)
{
	VkImageViewCreateInfo info = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
	info.image = image;
	info.viewType = VK_IMAGE_VIEW_TYPE_2D;
	info.format = format;
	if (alphaonly) info.components.r = info.components.g = info.components.b = VK_COMPONENT_SWIZZLE_ZERO;
	info.subresourceRange.aspectMask = aspect;
	info.subresourceRange.levelCount = levels;
	info.subresourceRange.layerCount = 1;
	VkImageView view;
	Check(vkCreateImageView(dev, &info, NULL, &view), "vkCreateImageView");
	return view;
}

void FVkImpl::CreateMappedBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool readback, VkBuffer &buffer, VmaAllocation &allocation, char *&map)
{
	VkBufferCreateInfo info = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
	info.size = size;
	info.usage = usage;
	VmaAllocationCreateInfo allocinfo = {};
	allocinfo.usage = VMA_MEMORY_USAGE_AUTO;
	allocinfo.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | (readback ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT);
	allocinfo.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	VmaAllocationInfo result;
	Check(vmaCreateBuffer(allocator, &info, &allocinfo, &buffer, &allocation, &result), "vmaCreateBuffer");
	map = (char *)result.pMappedData;
}

FVkDescriptorSet FVkImpl::AllocateSet(VkDescriptorSetLayout setlayout)
{
	FVkDescriptorSet set;
	VkDescriptorSetAllocateInfo info = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
	info.descriptorSetCount = 1;
	info.pSetLayouts = &setlayout;
	for (size_t i = setpools.size(); i-- > 0; )
	{
		info.descriptorPool = set.pool = setpools[i];
		if (vkAllocateDescriptorSets(dev, &info, &set.set) == VK_SUCCESS) return set;
	}

	const VkDescriptorPoolSize sizes[] =
	{
		{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, SETS_PER_POOL },
		{ VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 256 },
		{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 128 },
	};
	VkDescriptorPoolCreateInfo poolinfo = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
	poolinfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
	poolinfo.maxSets = SETS_PER_POOL;
	poolinfo.poolSizeCount = countof(sizes);
	poolinfo.pPoolSizes = sizes;
	VkDescriptorPool newpool;
	Check(vkCreateDescriptorPool(dev, &poolinfo, NULL, &newpool), "vkCreateDescriptorPool");
	setpools.push_back(newpool);
	info.descriptorPool = set.pool = newpool;
	Check(vkAllocateDescriptorSets(dev, &info, &set.set), "vkAllocateDescriptorSets");
	return set;
}

//==========================================================================

std::string FVkImpl::ReadShader(const char *name)
{
	FString path = "shaders/vulkan/";
	path += name;
	const int lump = Wads.CheckNumForFullName(path);
	if (lump < 0) VulkanError((std::string("missing shader ") + name).c_str());
	FMemLump data = Wads.ReadLump(lump);
	return data.GetString().GetChars();
}

VkShaderModule FVkImpl::Compile(ShaderType type, const char *name, const std::vector<std::string> &source)
{
	ShaderBuilder builder;
	builder.Type(type);
	for (size_t i = 0; i < source.size(); i++) builder.AddSource(name, source[i]);
	std::unique_ptr<VulkanShader> compiled = builder.Create(name, device.get());
	const VkShaderModule module = compiled->module;
	compiled->module = VK_NULL_HANDLE;
	return module;
}

static bool IsIdent(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

//==========================================================================

// [Karto] Mods only have shaders for OpenGL. Vulkan needs numbers for the inputs, the
// uniforms in a buffer and some other names.

static std::string TranslateShader(const char *in)
{
	static const struct { const char *name; int location; } inputs[] =
	{
		{ "pixelpos", 0 }, { "fogparm", 1 }, { "glowdist", 2 }, { "blendparm", 3 }, { "lightlevel", 4 }, { "lightindex", 5 },
	};
	static const char *const uniforms[] =
	{
		"fogenabled", "fogcolor", "dlightcolor", "camerapos", "desaturation_factor", "topglowcolor", "bottomglowcolor",
		"texturemode", "timer", "colormapstart", "colormaprange", "tex", "texture2", "lightbuffer",
	};
	static const struct { const char *from, *to; } names[] =
	{
		{ "gl_TexCoord", "vk_TexCoord" }, { "gl_Color", "vk_Color" }, { "gl_FragColor", "vk_FragColor" }, { "main", "vk_main" },
	};

	std::string out;
	while (*in != 0)
	{
		if (in[0] == '/' && in[1] == '/')
		{
			while (*in != 0 && *in != '\n') in++;
			continue;
		}
		if (in[0] == '/' && in[1] == '*')
		{
			for (in += 2; *in != 0 && !(in[0] == '*' && in[1] == '/'); in++) if (*in == '\n') out += '\n';
			if (*in != 0) in += 2;
			continue;
		}
		if (!IsIdent(*in))
		{
			out += *in++;
			continue;
		}

		std::string word;
		while (IsIdent(*in)) word += *in++;
		if (word != "uniform" && word != "varying")
		{
			for (size_t i = 0; i < countof(names); i++) if (word == names[i].from) word = names[i].to;
			out += word;
			continue;
		}

		std::vector<std::string> words, sizes;
		for (; *in != 0 && *in != ';'; )
		{
			if (*in == '[')
			{
				while (*in != 0 && *in != ']' && *in != ';') sizes.back() += *in++;
				if (*in == ']') sizes.back() += *in++;
			}
			else if (IsIdent(*in))
			{
				words.push_back("");
				sizes.push_back("");
				while (IsIdent(*in)) words.back() += *in++;
			}
			else in++;
		}
		if (*in != 0) in++;
		for (size_t i = 1; i < words.size(); i++)
		{
			bool known = false;
			if (word == "uniform")
			{
				for (size_t j = 0; j < countof(uniforms); j++) known |= words[i] == uniforms[j];
			}
			else for (size_t j = 0; j < countof(inputs); j++)
			{
				if (words[i] != inputs[j].name) continue;
				known = true;
				out += "layout(location = " + std::to_string(inputs[j].location) + ") in " + words[0] + " " + words[i] + ";";
			}
			// [Karto] OpenGL sets a uniform to 0 if nobody else sets it.
			if (known) continue;
			if (sizes[i].empty()) out += "const " + words[0] + " " + words[i] + " = " + words[0] + "(0);";
			else out += words[0] + " " + words[i] + sizes[i] + ";";
		}
	}
	return out;
}

int FVulkanRenderer::CompileShader(const char *name, const char *defines, const char *source)
{
	try
	{
		FVkShader shader;
		shader.module = d->Compile(ShaderType::Fragment, name, { "#version 450\n", defines, d->ReadShader("uniforms.inc"), d->ReadShader("prolog.fp"), TranslateShader(source) });
		d->shaders.push_back(shader);
		return int(d->shaders.size()) - 1;
	}
	catch (const std::exception &err)
	{
		Printf("Shader %s can't be used with Vulkan: %s\n", name, err.what());
		return -1;
	}
}

void FVulkanRenderer::SetShader(int index)
{
	d->shader = index;
}

//==========================================================================

void FVkImpl::BeginCommands()
{
	if (current.serial != 0) return;
	UpdateDone();
	if (unused.empty())
	{
		VkCommandBuffer cmds[2];
		VkCommandBufferAllocateInfo info = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
		info.commandPool = pool;
		info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		info.commandBufferCount = 2;
		Check(vkAllocateCommandBuffers(dev, &info, cmds), "vkAllocateCommandBuffers");
		current.upload = cmds[0];
		current.commands = cmds[1];
		VkFenceCreateInfo fenceinfo = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
		Check(vkCreateFence(dev, &fenceinfo, NULL, &current.fence), "vkCreateFence");
	}
	else
	{
		current = unused.back();
		unused.pop_back();
	}
	current.serial = serial;
	VkCommandBufferBeginInfo info = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
	info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	Check(vkBeginCommandBuffer(current.upload, &info), "vkBeginCommandBuffer");
	Check(vkBeginCommandBuffer(current.commands, &info), "vkBeginCommandBuffer");
	uploadused = commandsused = false;
	ForgetState();
}

void FVkImpl::ForgetState()
{
	lastkey = ~0ull;
	lastpipeline = VK_NULL_HANDLE;
	lastvertices = lastindices = VK_NULL_HANDLE;
	memset(lastsets, 0, sizeof(lastsets));
	memset(&lastviewport, 0, sizeof(lastviewport));
	memset(&lastscissor, 0, sizeof(lastscissor));
	laststencilref = -1;
	lastoffset[0] = lastoffset[1] = -12345.f;
}

void FVkImpl::Submit(bool present, bool finish)
{
	if (present) BeginCommands();
	if (current.serial == 0) return;
	EndPass();
	Check(vkEndCommandBuffer(current.upload), "vkEndCommandBuffer");
	Check(vkEndCommandBuffer(current.commands), "vkEndCommandBuffer");
	const FVkJob job = { current, uploadused, present, finish };
	inflight.push_back(current);
	current.serial = 0;
	serial++;
	{
		std::lock_guard<std::mutex> lock(mutex);
		CheckError();
		jobs.push_back(job);
	}
	wake.notify_one();
}

//==========================================================================

void FVkImpl::RunJobs()
{
	std::unique_lock<std::mutex> lock(mutex);
	for (;;)
	{
		wake.wait(lock, [this] { return quit || !jobs.empty(); });
		if (jobs.empty()) return;
		const FVkJob job = jobs.front();
		const bool failed = !error.empty();
		lock.unlock();
		std::string text;
		try
		{
			if (!failed) RunJob(job);
		}
		catch (const std::exception &err)
		{
			text = err.what();
		}
		lock.lock();
		if (!text.empty()) error = text;
		jobs.pop_front();
		ready.notify_all();
	}
}

void FVkImpl::RunJob(const FVkJob &job)
{
#ifdef _WIN32
	// [Karto] Every submission costs time, and this one can hold the whole frame.
	if (dxgi != NULL && job.present && !job.finish)
	{
		PresentPicture(&job);
		std::lock_guard<std::mutex> lock(mutex);
		submitted = job.submit.serial;
		return;
	}
#endif
	const VkCommandBuffer cmds[] = { job.submit.upload, job.submit.commands };
	VkSubmitInfo info = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
	info.commandBufferCount = job.upload ? 2 : 1;
	info.pCommandBuffers = job.upload ? cmds : cmds + 1;
	CheckVulkanError(vkQueueSubmit(device->GraphicsQueue, 1, &info, job.submit.fence), "vkQueueSubmit");
	{
		std::lock_guard<std::mutex> lock(mutex);
		submitted = job.submit.serial;
	}
	ready.notify_all();
	if (!job.present) return;
	if (job.finish) CheckVulkanError(vkWaitForFences(dev, 1, &job.submit.fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
	PresentPicture();
}

void FVkImpl::WaitIdle()
{
	std::unique_lock<std::mutex> lock(mutex);
	ready.wait(lock, [this] { return jobs.empty(); });
	CheckError();
}

void FVkImpl::CheckError()
{
	if (!error.empty()) I_FatalError("Vulkan: %s", error.c_str());
}

uint64_t FVkImpl::LastSent()
{
	std::lock_guard<std::mutex> lock(mutex);
	return submitted;
}

void FVkImpl::UpdateDone()
{
	const uint64_t sent = LastSent();
	while (!inflight.empty() && inflight.front().serial <= sent)
	{
		const VkResult result = vkGetFenceStatus(dev, inflight.front().fence);
		if (result == VK_NOT_READY) break;
		Check(result, "vkGetFenceStatus");
		done = inflight.front().serial;
		Check(vkResetFences(dev, 1, &inflight.front().fence), "vkResetFences");
		unused.push_back(inflight.front());
		inflight.pop_front();
	}
	FreeRetired();
}

void FVkImpl::WaitFor(uint64_t number)
{
	for (size_t i = inflight.size(); i-- > 0; )
	{
		if (inflight[i].serial > number) continue;
		{
			std::unique_lock<std::mutex> lock(mutex);
			ready.wait(lock, [&] { return submitted >= inflight[i].serial || !error.empty(); });
			CheckError();
		}
		Check(vkWaitForFences(dev, 1, &inflight[i].fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
		break;
	}
	UpdateDone();
}

void FVkImpl::FreeRetired()
{
	while (!retired.empty() && retired.front().serial <= done)
	{
		FVkRetired &r = retired.front();
		for (unsigned int i = 0; i < r.sets.Size(); i++) vkFreeDescriptorSets(dev, r.sets[i].pool, 1, &r.sets[i].set);
		if (r.view != VK_NULL_HANDLE) vkDestroyImageView(dev, r.view, NULL);
		if (r.image != VK_NULL_HANDLE) vmaDestroyImage(allocator, r.image, r.allocation);
		if (r.buffer != VK_NULL_HANDLE) vmaDestroyBuffer(allocator, r.buffer, r.allocation);
		retired.pop_front();
	}
}

void FVulkanRenderer::Submit()
{
	if (d->commandsused) d->Submit();
}

VkDeviceSize FVkImpl::Allocate(FVkRing &ring, VkDeviceSize size, VkDeviceSize align)
{
	VkDeviceSize pos = (ring.pos + align - 1) / align * align;
	if (ring.current == NULL || pos + size > ring.current->size)
	{
		if (ring.current != NULL)
		{
			ring.current->used = serial;
			ring.old.push_back(ring.current);
			ring.current = NULL;
		}
		UpdateDone();
		for (size_t i = 0; i < ring.old.size(); i++)
		{
			if (ring.old[i]->used > done || ring.old[i]->size < size) continue;
			ring.current = ring.old[i];
			ring.old.erase(ring.old.begin() + i);
			break;
		}
		if (ring.current == NULL)
		{
			FVkChunk *chunk = ring.current = new FVkChunk;
			chunk->size = MAX(ring.chunksize, size);
			CreateMappedBuffer(chunk->size, ring.usage, false, chunk->buffer, chunk->allocation, chunk->map);
			if (&ring != &staging && &ring != &instances)
			{
				const bool light = &ring != &uniforms;
				chunk->set = AllocateSet(light ? lightlayout : uniformlayout);
				const VkDescriptorBufferInfo infos[] = { { chunk->buffer, 0, light ? VK_WHOLE_SIZE : sizeof(FVkMatrices) }, { chunk->buffer, 0, sizeof(FVkParams) } };
				VkWriteDescriptorSet write = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
				write.dstSet = chunk->set.set;
				write.descriptorType = light ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
				write.descriptorCount = light ? 1 : 2;
				write.pBufferInfo = infos;
				vkUpdateDescriptorSets(dev, 1, &write, 0, NULL);
			}
		}
		pos = 0;
	}
	ring.pos = pos + size;
	return pos;
}

void FVkImpl::Barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags srcaccess, VkAccessFlags dstaccess,
	VkPipelineStageFlags srcstage, VkPipelineStageFlags dststage, int level, int levels, VkImageAspectFlags aspect)
{
	VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
	barrier.srcAccessMask = srcaccess;
	barrier.dstAccessMask = dstaccess;
	barrier.oldLayout = from;
	barrier.newLayout = to;
	barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.image = image;
	barrier.subresourceRange.aspectMask = aspect;
	barrier.subresourceRange.baseMipLevel = level;
	barrier.subresourceRange.levelCount = levels;
	barrier.subresourceRange.layerCount = 1;
	vkCmdPipelineBarrier(cmd, srcstage, dststage, 0, 0, NULL, 0, NULL, 1, &barrier);
}

//==========================================================================

static const VkPipelineStageFlags TEXTURE_STAGE = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;

unsigned int FVulkanRenderer::GenTexture()
{
	if (d->textures.Size() == 0) d->textures.Push(NULL);	// [Karto] 0 is no texture
	FVkTexture *tex = new FVkTexture;
	tex->image = VK_NULL_HANDLE;
	tex->allocation = NULL;
	tex->view = VK_NULL_HANDLE;
	tex->width = tex->height = tex->levels = 0;
	tex->wraps = tex->wrapt = GL_REPEAT;
	tex->minfilter = GL_NEAREST_MIPMAP_LINEAR;
	tex->magfilter = GL_LINEAR;
	tex->anisotropy = 1;
	tex->used = 0;
	tex->lastset = -1;
	unsigned int id;
	if (d->freetextures.Pop(id)) d->textures[id] = tex;
	else id = d->textures.Push(tex);
	return id;
}

void FVkImpl::RetireTexture(FVkTexture *tex)
{
	if (tex->image == VK_NULL_HANDLE) return;
	retired.push_back(FVkRetired());
	FVkRetired &r = retired.back();
	r.serial = serial;
	r.image = tex->image;
	r.allocation = tex->allocation;
	r.view = tex->view;
	r.buffer = VK_NULL_HANDLE;
	r.sets = tex->sets;
	tex->sets.Clear();
	tex->lastset = -1;
	tex->image = VK_NULL_HANDLE;
}

void FVulkanRenderer::DeleteTexture(unsigned int id)
{
	FVkTexture *tex = d->textures[id];
	d->RetireTexture(tex);
	delete tex;
	d->textures[id] = NULL;
	d->freetextures.Push(id);
	for (int i = 0; i < TEXTURE_UNITS; i++) if (d->bound[i] == id) d->bound[i] = 0;
}

void FVulkanRenderer::BindTexture(int unit, unsigned int id)
{
	if (unit < TEXTURE_UNITS) d->bound[unit] = id;
}

void FVulkanRenderer::TexImage(int unit, int w, int h, bool mipmap, bool alphaonly, const void *data)
{
	FVkTexture *tex = d->textures[d->bound[unit]];
	d->BeginCommands();
	d->RetireTexture(tex);

	int levels = 1;
	if (mipmap) while ((MAX(w, h) >> levels) > 0) levels++;
	const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
	d->CreateImage(w, h, levels, format, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, tex->image, tex->allocation);
	tex->view = d->CreateView(tex->image, format, VK_IMAGE_ASPECT_COLOR_BIT, levels, alphaonly);
	tex->width = w;
	tex->height = h;
	tex->levels = levels;
	tex->used = 0;

	const VkCommandBuffer cmd = d->current.upload;
	d->uploadused = true;
	d->Barrier(cmd, tex->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
	if (data == NULL)
	{
		const VkClearColorValue black = {};
		const VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, (uint32_t)levels, 0, 1 };
		vkCmdClearColorImage(cmd, tex->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
		d->Barrier(cmd, tex->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, TEXTURE_STAGE);
		return;
	}

	const VkDeviceSize size = VkDeviceSize(w) * h * 4;
	VkBufferImageCopy region = {};
	region.bufferOffset = d->Allocate(d->staging, size, 16);
	memcpy(d->staging.current->map + region.bufferOffset, data, size);
	region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	region.imageSubresource.layerCount = 1;
	region.imageExtent.width = w;
	region.imageExtent.height = h;
	region.imageExtent.depth = 1;
	vkCmdCopyBufferToImage(cmd, d->staging.current->buffer, tex->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

	for (int i = 1; i < levels; i++)
	{
		d->Barrier(cmd, tex->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, i - 1, 1);
		VkImageBlit blit = {};
		blit.srcSubresource.aspectMask = blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		blit.srcSubresource.layerCount = blit.dstSubresource.layerCount = 1;
		blit.srcSubresource.mipLevel = i - 1;
		blit.dstSubresource.mipLevel = i;
		blit.srcOffsets[1].x = MAX(w >> (i - 1), 1);
		blit.srcOffsets[1].y = MAX(h >> (i - 1), 1);
		blit.dstOffsets[1].x = MAX(w >> i, 1);
		blit.dstOffsets[1].y = MAX(h >> i, 1);
		blit.srcOffsets[1].z = blit.dstOffsets[1].z = 1;
		vkCmdBlitImage(cmd, tex->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, tex->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
	}
	if (levels > 1) d->Barrier(cmd, tex->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, TEXTURE_STAGE, 0, levels - 1);
	d->Barrier(cmd, tex->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, TEXTURE_STAGE, levels - 1, 1);
}

void FVulkanRenderer::TexSubImage(int unit, int x, int y, int w, int h, const void *data)
{
	FVkTexture *tex = d->textures[d->bound[unit]];
	d->BeginCommands();
	// [Karto] Something that was already drawn with it needs the old contents.
	const bool inorder = tex->used == d->serial;
	if (inorder) d->EndPass();
	else d->uploadused = true;
	const VkCommandBuffer cmd = inorder ? d->current.commands : d->current.upload;

	const VkDeviceSize size = VkDeviceSize(w) * h * 4;
	VkBufferImageCopy region = {};
	region.bufferOffset = d->Allocate(d->staging, size, 16);
	memcpy(d->staging.current->map + region.bufferOffset, data, size);
	region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	region.imageSubresource.layerCount = 1;
	region.imageOffset.x = x;
	region.imageOffset.y = y;
	region.imageExtent.width = w;
	region.imageExtent.height = h;
	region.imageExtent.depth = 1;
	d->Barrier(cmd, tex->image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, TEXTURE_STAGE, VK_PIPELINE_STAGE_TRANSFER_BIT);
	vkCmdCopyBufferToImage(cmd, d->staging.current->buffer, tex->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	d->Barrier(cmd, tex->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, TEXTURE_STAGE);
}

void FVulkanRenderer::TexParameter(int unit, int parameter, int value)
{
	if (unit >= TEXTURE_UNITS) return;
	FVkTexture *tex = d->textures.Size() > 0 ? d->textures[d->bound[unit]] : NULL;
	if (tex == NULL) return;
	switch (parameter)
	{
	case GL_TEXTURE_WRAP_S:				tex->wraps = value; break;
	case GL_TEXTURE_WRAP_T:				tex->wrapt = value; break;
	case GL_TEXTURE_MIN_FILTER:			tex->minfilter = value; break;
	case GL_TEXTURE_MAG_FILTER:			tex->magfilter = value; break;
	case GL_TEXTURE_MAX_ANISOTROPY_EXT:	tex->anisotropy = MAX(value, 1); break;
	}
	tex->lastset = -1;
}

void FVulkanRenderer::CopyScreen(int unit, int x, int y, int w, int h)
{
	FVkTexture *tex = d->textures[d->bound[unit]];
	d->BeginCommands();
	d->EndPass();
	d->commandsused = true;
	w = MIN(MIN(w, d->width - x), tex->width);
	h = MIN(MIN(h, d->height - y), tex->height);
	const VkCommandBuffer cmd = d->current.commands;
	const VkPipelineStageFlags drawstage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	const VkAccessFlags drawaccess = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
	d->Barrier(cmd, d->colorimage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, drawaccess, VK_ACCESS_TRANSFER_READ_BIT, drawstage, VK_PIPELINE_STAGE_TRANSFER_BIT);
	d->Barrier(cmd, tex->image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, TEXTURE_STAGE, VK_PIPELINE_STAGE_TRANSFER_BIT);
	VkImageCopy region = {};
	region.srcSubresource.aspectMask = region.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	region.srcSubresource.layerCount = region.dstSubresource.layerCount = 1;
	region.srcOffset.x = x;
	region.srcOffset.y = y;
	region.extent.width = w;
	region.extent.height = h;
	region.extent.depth = 1;
	vkCmdCopyImage(cmd, d->colorimage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, tex->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	d->Barrier(cmd, tex->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, TEXTURE_STAGE);
	d->Barrier(cmd, d->colorimage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, drawaccess, VK_PIPELINE_STAGE_TRANSFER_BIT, drawstage);
	tex->used = d->serial;
}

void FVulkanRenderer::CopyTexture(int unit, unsigned int from, int w, int h)
{
	FVkTexture *tex = d->textures[d->bound[unit]], *source = d->textures[from];
	d->BeginCommands();
	d->EndPass();
	d->commandsused = true;
	const VkCommandBuffer cmd = d->current.commands;
	d->Barrier(cmd, source->image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT, TEXTURE_STAGE, VK_PIPELINE_STAGE_TRANSFER_BIT);
	d->Barrier(cmd, tex->image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, TEXTURE_STAGE, VK_PIPELINE_STAGE_TRANSFER_BIT);
	VkImageCopy region = {};
	region.srcSubresource.aspectMask = region.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	region.srcSubresource.layerCount = region.dstSubresource.layerCount = 1;
	region.extent.width = w;
	region.extent.height = h;
	region.extent.depth = 1;
	vkCmdCopyImage(cmd, source->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, tex->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	d->Barrier(cmd, tex->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, TEXTURE_STAGE);
	d->Barrier(cmd, source->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, TEXTURE_STAGE);
	tex->used = source->used = d->serial;
}

int FVulkanRenderer::MaxTextureSize() const
{
	return d->device->PhysicalDevice.Properties.Properties.limits.maxImageDimension2D;
}

VkSampler FVkImpl::GetSampler(unsigned int key)
{
	for (size_t i = 0; i < samplers.size(); i++) if (samplers[i].key == key) return samplers[i].sampler;

	const int anisotropy = key >> 8;
	VkSamplerCreateInfo info = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
	info.addressModeU = (key & 1) ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
	info.addressModeV = (key & 2) ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
	info.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
	info.magFilter = (key & 4) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
	info.minFilter = (key & 8) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
	info.mipmapMode = (key & 32) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
	// [Karto] With a maximum of 0 it would never use minFilter.
	info.maxLod = (key & 16) ? VK_LOD_CLAMP_NONE : 0.25f;
	info.anisotropyEnable = anisotropy > 1;
	info.maxAnisotropy = MIN<float>(float(anisotropy), device->PhysicalDevice.Properties.Properties.limits.maxSamplerAnisotropy);
	FVkSampler sampler;
	sampler.key = key;
	Check(vkCreateSampler(dev, &info, NULL, &sampler.sampler), "vkCreateSampler");
	samplers.push_back(sampler);
	return sampler.sampler;
}

void FVkImpl::BindTextureSet(int unit)
{
	FVkTexture *tex = bound[unit] != 0 ? textures[bound[unit]] : NULL;
	if (tex == NULL || tex->image == VK_NULL_HANDLE) tex = textures[defaulttexture];
	tex->used = serial;
	if (tex->lastset < 0)
	{
		const int min = tex->minfilter;
		unsigned int key = 0;
		if (tex->wraps == GL_CLAMP_TO_EDGE) key |= 1;
		if (tex->wrapt == GL_CLAMP_TO_EDGE) key |= 2;
		if (tex->magfilter == GL_LINEAR) key |= 4;
		if (min == GL_LINEAR || min == GL_LINEAR_MIPMAP_NEAREST || min == GL_LINEAR_MIPMAP_LINEAR) key |= 8;
		if (min != GL_LINEAR && min != GL_NEAREST) key |= 16;
		if (min == GL_NEAREST_MIPMAP_LINEAR || min == GL_LINEAR_MIPMAP_LINEAR) key |= 32;
		key |= tex->anisotropy << 8;
		for (unsigned int i = 0; i < tex->sets.Size(); i++) if (tex->sets[i].samplerkey == key) tex->lastset = i;
		if (tex->lastset < 0)
		{
			FVkTextureSet set;
			static_cast<FVkDescriptorSet &>(set) = AllocateSet(texturelayout);
			set.samplerkey = key;
			const VkDescriptorImageInfo info = { GetSampler(key), tex->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
			VkWriteDescriptorSet write = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
			write.dstSet = set.set;
			write.descriptorCount = 1;
			write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			write.pImageInfo = &info;
			vkUpdateDescriptorSets(dev, 1, &write, 0, NULL);
			tex->lastset = tex->sets.Push(set);
		}
	}
	const VkDescriptorSet set = tex->sets[tex->lastset].set;
	if (lastsets[2 + unit] == set) return;
	lastsets[2 + unit] = set;
	vkCmdBindDescriptorSets(current.commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 2 + unit, 1, &set, 0, NULL);
}

//==========================================================================

static const VkBufferUsageFlags BufferUsage[FVulkanRenderer::NUM_BUFFERKINDS] = { VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, VK_BUFFER_USAGE_INDEX_BUFFER_BIT };

static unsigned int AddBuffer(TArray<FVkBuffer> &buffers, const FVkBuffer &buf)
{
	for (unsigned int i = 1; i < buffers.Size(); i++)
	{
		if (buffers[i].buffer != VK_NULL_HANDLE) continue;
		buffers[i] = buf;
		return i;
	}
	if (buffers.Size() == 0)	// [Karto] 0 is no buffer
	{
		FVkBuffer none = {};
		buffers.Push(none);
	}
	return buffers.Push(buf);
}

unsigned int FVulkanRenderer::NewStreamBuffer(EBufferKind kind, unsigned int size, unsigned int oldbuffer, char *&map)
{
	if (oldbuffer != 0)
	{
		d->buffers[oldbuffer].free = true;
		d->buffers[oldbuffer].used = d->serial;
	}
	d->UpdateDone();
	for (unsigned int i = 1; i < d->buffers.Size(); i++)
	{
		FVkBuffer &buf = d->buffers[i];
		if (!buf.free || buf.kind != kind || buf.size != size || buf.used > d->done) continue;
		buf.free = false;
		map = buf.map;
		return i;
	}
	FVkBuffer buf = {};
	buf.size = size;
	buf.kind = kind;
	d->CreateMappedBuffer(size, BufferUsage[kind], false, buf.buffer, buf.allocation, buf.map);
	map = buf.map;
	return AddBuffer(d->buffers, buf);
}

unsigned int FVulkanRenderer::CreateBuffer(EBufferKind kind, unsigned int size)
{
	FVkBuffer buf = {};
	buf.size = size;
	buf.kind = kind;
	VkBufferCreateInfo info = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
	info.size = size;
	info.usage = BufferUsage[kind] | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	VmaAllocationCreateInfo allocinfo = {};
	allocinfo.usage = VMA_MEMORY_USAGE_AUTO;
	Check(vmaCreateBuffer(d->allocator, &info, &allocinfo, &buf.buffer, &buf.allocation, NULL), "vmaCreateBuffer");
	return AddBuffer(d->buffers, buf);
}

void FVulkanRenderer::UpdateBuffer(unsigned int id, unsigned int offset, unsigned int size, const void *data)
{
	if (size == 0) return;
	d->BeginCommands();
	d->EndPass();
	d->commandsused = true;
	VkBufferCopy region;
	region.srcOffset = d->Allocate(d->staging, size, 16);
	region.dstOffset = offset;
	region.size = size;
	memcpy(d->staging.current->map + region.srcOffset, data, size);
	VkBufferMemoryBarrier barrier = { VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
	barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.buffer = d->buffers[id].buffer;
	barrier.offset = offset;
	barrier.size = size;
	const VkAccessFlags access = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT;
	barrier.srcAccessMask = access;
	barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	vkCmdPipelineBarrier(d->current.commands, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 1, &barrier, 0, NULL);
	vkCmdCopyBuffer(d->current.commands, d->staging.current->buffer, barrier.buffer, 1, &region);
	barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	barrier.dstAccessMask = access;
	vkCmdPipelineBarrier(d->current.commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, 0, 0, NULL, 1, &barrier, 0, NULL);
}

void FVulkanRenderer::DeleteBuffer(unsigned int id)
{
	if (id == 0) return;
	FVkBuffer &buf = d->buffers[id];
	d->retired.push_back(FVkRetired());
	FVkRetired &r = d->retired.back();
	r.serial = d->serial;
	r.image = VK_NULL_HANDLE;
	r.view = VK_NULL_HANDLE;
	r.buffer = buf.buffer;
	r.allocation = buf.allocation;
	buf.buffer = VK_NULL_HANDLE;
	buf.free = false;
}

float *FVulkanRenderer::NewLights(unsigned int count)
{
	const VkDeviceSize pos = d->Allocate(d->lights, VkDeviceSize(count) * 16, 16);
	mParams.lightbase = int(pos / 16);
	return (float *)(d->lights.current->map + pos);
}

char *FVulkanRenderer::NewSpriteRecords(unsigned int size, int &base)
{
	const VkDeviceSize pos = d->Allocate(d->records, size, 16);
	base = int(pos / 16);
	return d->records.current->map + pos;
}

bool FVulkanRenderer::SpriteRecordsFit(unsigned int size) const
{
	return d->records.current != NULL && d->records.pos + size + 16 <= d->records.current->size;
}

FVkSprite *FVulkanRenderer::NewSprites(unsigned int count)
{
	d->instancepos = d->Allocate(d->instances, VkDeviceSize(count) * sizeof(FVkSprite), sizeof(FVkSprite));
	return (FVkSprite *)(d->instances.current->map + d->instancepos);
}

//==========================================================================

static int PackBlend(int factor)
{
	switch (factor)
	{
	case GL_ZERO:					return VK_BLEND_FACTOR_ZERO;
	case GL_ONE:					return VK_BLEND_FACTOR_ONE;
	case GL_SRC_COLOR:				return VK_BLEND_FACTOR_SRC_COLOR;
	case GL_ONE_MINUS_SRC_COLOR:	return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
	case GL_DST_COLOR:				return VK_BLEND_FACTOR_DST_COLOR;
	case GL_ONE_MINUS_DST_COLOR:	return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
	case GL_SRC_ALPHA:				return VK_BLEND_FACTOR_SRC_ALPHA;
	case GL_ONE_MINUS_SRC_ALPHA:	return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	case GL_DST_ALPHA:				return VK_BLEND_FACTOR_DST_ALPHA;
	case GL_ONE_MINUS_DST_ALPHA:	return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
	default:						return VK_BLEND_FACTOR_ONE;
	}
}

static int PackBlendOp(int equation)
{
	switch (equation)
	{
	case GL_FUNC_SUBTRACT:			return VK_BLEND_OP_SUBTRACT;
	case GL_FUNC_REVERSE_SUBTRACT:	return VK_BLEND_OP_REVERSE_SUBTRACT;
	case GL_MIN:					return VK_BLEND_OP_MIN;
	case GL_MAX:					return VK_BLEND_OP_MAX;
	default:						return VK_BLEND_OP_ADD;
	}
}

static int PackStencilOp(int op)
{
	switch (op)
	{
	case GL_INCR:		return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
	case GL_DECR:		return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
	case GL_REPLACE:	return VK_STENCIL_OP_REPLACE;
	case GL_ZERO:		return VK_STENCIL_OP_ZERO;
	default:			return VK_STENCIL_OP_KEEP;
	}
}

// [Karto] OpenGL's comparison functions have the same order as Vulkan's.
static_assert(GL_ALWAYS - GL_NEVER == VK_COMPARE_OP_ALWAYS && GL_LEQUAL - GL_NEVER == VK_COMPARE_OP_LESS_OR_EQUAL, "comparison functions");

enum
{
	KEY_SHADER = 0,
	KEY_TOPOLOGY = 16,
	KEY_BLENDSRC = 18,
	KEY_BLENDDST = 22,
	KEY_BLENDOP = 26,
	KEY_ALPHATEST = 29,
	KEY_DEPTHTEST = 31,
	KEY_DEPTHWRITE = 32,
	KEY_DEPTHFUNC = 33,
	KEY_STENCILTEST = 36,
	KEY_STENCILFUNC = 37,
	KEY_STENCILFAIL = 40,
	KEY_STENCILZFAIL = 43,
	KEY_STENCILPASS = 46,
	KEY_CULL = 49,
	KEY_OFFSET = 51,
	KEY_DEPTHCLAMP = 52,
	KEY_COLORMASK = 53,
	KEY_CLIPPLANES = 54,

	TOPOLOGY_SPRITES = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP,	// [Karto] nothing else uses this one
};

uint64_t FVkImpl::PipelineKey(int primtype) const
{
	const unsigned int bits = gl_State.mBits;
	uint64_t key = uint64_t(shader) << KEY_SHADER;
	key |= uint64_t(primtype == GL_LINES ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : primtype == GL_POINTS ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST :
		primtype == GL_TRIANGLE_STRIP ? TOPOLOGY_SPRITES : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST) << KEY_TOPOLOGY;
	key |= uint64_t(PackBlend(blendsrc)) << KEY_BLENDSRC;
	key |= uint64_t(PackBlend(blenddst)) << KEY_BLENDDST;
	key |= uint64_t(PackBlendOp(blendeq)) << KEY_BLENDOP;
	key |= uint64_t(alphafunc == GL_GEQUAL ? 1 : alphafunc == GL_GREATER ? 2 : 0) << KEY_ALPHATEST;
	if (bits & STB_DEPTHTEST)
	{
		key |= 1ull << KEY_DEPTHTEST;
		key |= uint64_t(gl_State.mDepthMask) << KEY_DEPTHWRITE;
		key |= uint64_t(gl_State.mDepthFunc - GL_NEVER) << KEY_DEPTHFUNC;
	}
	if (bits & STB_STENCILTEST)
	{
		key |= 1ull << KEY_STENCILTEST;
		key |= uint64_t(gl_State.mStencilFunc - GL_NEVER) << KEY_STENCILFUNC;
		key |= uint64_t(PackStencilOp(gl_State.mStencilFail)) << KEY_STENCILFAIL;
		key |= uint64_t(PackStencilOp(gl_State.mStencilDepthFail)) << KEY_STENCILZFAIL;
		key |= uint64_t(PackStencilOp(gl_State.mStencilPass)) << KEY_STENCILPASS;
	}
	if (bits & STB_CULLFACE) key |= uint64_t(gl_State.mFrontFace == GL_CW ? 2 : 1) << KEY_CULL;
	key |= uint64_t(!!(bits & STB_OFFSETFILL)) << KEY_OFFSET;
	key |= uint64_t(!!(bits & STB_DEPTHCLAMP)) << KEY_DEPTHCLAMP;
	key |= uint64_t(gl_State.mColorMask) << KEY_COLORMASK;
	key |= uint64_t(bits >= STB_CLIPPLANE0) << KEY_CLIPPLANES;
	return key;
}

VkPipeline FVkImpl::CreatePipeline(uint64_t key)
{
#define FIELD(pos, size) (int(key >> pos) & ((1 << size) - 1))
	const int alphatest = FIELD(KEY_ALPHATEST, 2);
	const VkSpecializationMapEntry entry = { 0, 0, sizeof(int) };
	const VkSpecializationInfo constants = { 1, &entry, sizeof(int), &alphatest };
	VkPipelineShaderStageCreateInfo stages[2] = { { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO }, { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO } };
	stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
	const bool sprites = FIELD(KEY_TOPOLOGY, 2) == TOPOLOGY_SPRITES;
	stages[0].module = sprites ? spriteshader : FIELD(KEY_CLIPPLANES, 1) ? vertexshaderclip : vertexshader;
	stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	stages[1].module = shaders[FIELD(KEY_SHADER, 16)].module;
	stages[1].pSpecializationInfo = &constants;
	stages[0].pName = stages[1].pName = "main";

	const VkVertexInputBindingDescription binding = { 0, 64, VK_VERTEX_INPUT_RATE_VERTEX }, spritebinding = { 0, sizeof(FVkSprite), VK_VERTEX_INPUT_RATE_INSTANCE };
	const VkVertexInputAttributeDescription spriteattributes[] = { { 0, 0, VK_FORMAT_R32G32_SFLOAT, 0 }, { 1, 0, VK_FORMAT_R32_SINT, 8 } };
	const VkVertexInputAttributeDescription attributes[] =
	{
		{ 0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0 },
		{ 1, 0, VK_FORMAT_R32G32_SFLOAT, 12 },
		{ 2, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 20 },
		{ 3, 0, VK_FORMAT_R32G32B32_SFLOAT, 36 },
		{ 4, 0, VK_FORMAT_R32_SFLOAT, 48 },
		{ 5, 0, VK_FORMAT_R32G32_SFLOAT, 52 },
		{ 6, 0, VK_FORMAT_R32_SFLOAT, 60 },
	};
	VkPipelineVertexInputStateCreateInfo input = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
	input.vertexBindingDescriptionCount = 1;
	input.pVertexBindingDescriptions = sprites ? &spritebinding : &binding;
	input.vertexAttributeDescriptionCount = sprites ? countof(spriteattributes) : countof(attributes);
	input.pVertexAttributeDescriptions = sprites ? spriteattributes : attributes;

	VkPipelineInputAssemblyStateCreateInfo assembly = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
	assembly.topology = sprites ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VkPrimitiveTopology(FIELD(KEY_TOPOLOGY, 2));

	VkPipelineViewportStateCreateInfo viewport = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
	viewport.viewportCount = viewport.scissorCount = 1;

	VkPipelineRasterizationStateCreateInfo raster = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
	raster.depthClampEnable = FIELD(KEY_DEPTHCLAMP, 1);
	raster.polygonMode = VK_POLYGON_MODE_FILL;
	raster.cullMode = FIELD(KEY_CULL, 2) ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
	// [Karto] The other way round than in OpenGL, because Vulkan thinks that the first line is the highest one.
	raster.frontFace = FIELD(KEY_CULL, 2) == 2 ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
	raster.depthBiasEnable = FIELD(KEY_OFFSET, 1);
	raster.lineWidth = 1.f;

	VkPipelineMultisampleStateCreateInfo multisample = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
	multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

	VkPipelineDepthStencilStateCreateInfo depth = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
	depth.depthTestEnable = FIELD(KEY_DEPTHTEST, 1);
	depth.depthWriteEnable = FIELD(KEY_DEPTHWRITE, 1);
	depth.depthCompareOp = VkCompareOp(FIELD(KEY_DEPTHFUNC, 3));
	depth.stencilTestEnable = FIELD(KEY_STENCILTEST, 1);
	depth.front.compareOp = VkCompareOp(FIELD(KEY_STENCILFUNC, 3));
	depth.front.failOp = VkStencilOp(FIELD(KEY_STENCILFAIL, 3));
	depth.front.depthFailOp = VkStencilOp(FIELD(KEY_STENCILZFAIL, 3));
	depth.front.passOp = VkStencilOp(FIELD(KEY_STENCILPASS, 3));
	depth.front.compareMask = depth.front.writeMask = 0xff;
	depth.back = depth.front;

	VkPipelineColorBlendAttachmentState attachment = {};
	attachment.srcColorBlendFactor = attachment.srcAlphaBlendFactor = VkBlendFactor(FIELD(KEY_BLENDSRC, 4));
	attachment.dstColorBlendFactor = attachment.dstAlphaBlendFactor = VkBlendFactor(FIELD(KEY_BLENDDST, 4));
	attachment.colorBlendOp = attachment.alphaBlendOp = VkBlendOp(FIELD(KEY_BLENDOP, 3));
	attachment.blendEnable = attachment.srcColorBlendFactor != VK_BLEND_FACTOR_ONE || attachment.dstColorBlendFactor != VK_BLEND_FACTOR_ZERO || attachment.colorBlendOp != VK_BLEND_OP_ADD;
	if (FIELD(KEY_COLORMASK, 1)) attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
	VkPipelineColorBlendStateCreateInfo blend = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
	blend.attachmentCount = 1;
	blend.pAttachments = &attachment;

	const VkDynamicState dynamics[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_STENCIL_REFERENCE };
	VkPipelineDynamicStateCreateInfo dynamic = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
	dynamic.dynamicStateCount = countof(dynamics);
	dynamic.pDynamicStates = dynamics;

	VkGraphicsPipelineCreateInfo info = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
	info.stageCount = 2;
	info.pStages = stages;
	info.pVertexInputState = &input;
	info.pInputAssemblyState = &assembly;
	info.pViewportState = &viewport;
	info.pRasterizationState = &raster;
	info.pMultisampleState = &multisample;
	info.pDepthStencilState = &depth;
	info.pColorBlendState = &blend;
	info.pDynamicState = &dynamic;
	info.layout = layout;
	info.renderPass = passload;
	VkPipeline pipeline;
	Check(vkCreateGraphicsPipelines(dev, pipelinecache, 1, &info, NULL, &pipeline), "vkCreateGraphicsPipelines");
	return pipeline;
#undef FIELD
}

//==========================================================================

void FVkImpl::BeginPass(bool clear)
{
	if (inpass) return;
	BeginCommands();
	inpass = commandsused = true;
	VkClearValue values[2] = {};
	values[1].depthStencil.depth = 1.f;
	VkRenderPassBeginInfo info = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
	info.renderPass = clear ? passclear : passload;
	info.framebuffer = framebuffer;
	info.renderArea.extent.width = width;
	info.renderArea.extent.height = height;
	info.clearValueCount = 2;
	info.pClearValues = values;
	vkCmdBeginRenderPass(current.commands, &info, VK_SUBPASS_CONTENTS_INLINE);
}

void FVkImpl::EndPass()
{
	if (!inpass) return;
	inpass = false;
	vkCmdEndRenderPass(current.commands);
}

static VkRect2D GetScissor(int width, int height)
{
	int x1 = 0, y1 = 0, x2 = width, y2 = height;
	if (gl_State.mBits & STB_SCISSORTEST)
	{
		const int *s = gl_State.mScissor;
		x1 = clamp(s[0], 0, width);
		y1 = clamp(s[1], 0, height);
		x2 = clamp(s[0] + s[2], x1, width);
		y2 = clamp(s[1] + s[3], y1, height);
	}
	const VkRect2D rect = { { x1, y1 }, { uint32_t(x2 - x1), uint32_t(y2 - y1) } };
	return rect;
}

void FVulkanRenderer::Clear(int buffers)
{
	if (!gl_State.mDepthMask) buffers &= ~GL_DEPTH_BUFFER_BIT;
	if (!gl_State.mColorMask) buffers &= ~GL_COLOR_BUFFER_BIT;
	VkClearRect rect = {};
	rect.rect = GetScissor(d->width, d->height);
	rect.layerCount = 1;
	if (rect.rect.extent.width == 0 || rect.rect.extent.height == 0) return;

	if (!d->inpass && buffers == (GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT) && rect.rect.extent.width == (uint32_t)d->width && rect.rect.extent.height == (uint32_t)d->height)
	{
		d->BeginPass(true);
		return;
	}

	d->BeginPass();
	VkClearAttachment clears[2] = {};
	int count = 0;
	if (buffers & GL_COLOR_BUFFER_BIT)
	{
		clears[count].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		memcpy(clears[count].clearValue.color.float32, gl_State.mClearColor, sizeof(gl_State.mClearColor));
		count++;
	}
	if (buffers & (GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT))
	{
		if (buffers & GL_DEPTH_BUFFER_BIT) clears[count].aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
		if (buffers & GL_STENCIL_BUFFER_BIT) clears[count].aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
		clears[count].clearValue.depthStencil.depth = 1.f;
		count++;
	}
	if (count > 0) vkCmdClearAttachments(d->current.commands, count, clears, 1, &rect);
}

void FVulkanRenderer::SetBlend(int src, int dst, int equation, int alphafunc)
{
	d->blendsrc = src;
	d->blenddst = dst;
	d->blendeq = equation;
	d->alphafunc = alphafunc;
}

void FVkImpl::PrepareDraw(int primtype, const FVkRing &storage)
{
	BeginPass();
	const VkCommandBuffer cmd = current.commands;

	const uint64_t key = PipelineKey(primtype);
	if (key != lastkey)
	{
		lastkey = key;
		VkPipeline &pipeline = pipelines[key];
		if (pipeline == VK_NULL_HANDLE) pipeline = CreatePipeline(key);
		if (pipeline != lastpipeline)
		{
			lastpipeline = pipeline;
			vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
		}
	}

	const int *v = gl_State.mViewport;
	const VkViewport viewport = { float(v[0]), float(v[1]), float(v[2]), float(v[3]), gl_State.mDepthRange[0], gl_State.mDepthRange[1] };
	if (memcmp(&viewport, &lastviewport, sizeof(viewport)) != 0)
	{
		lastviewport = viewport;
		vkCmdSetViewport(cmd, 0, 1, &viewport);
	}
	const VkRect2D scissor = GetScissor(width, height);
	if (memcmp(&scissor, &lastscissor, sizeof(scissor)) != 0)
	{
		lastscissor = scissor;
		vkCmdSetScissor(cmd, 0, 1, &scissor);
	}
	if (gl_State.mStencilRef != laststencilref)
	{
		laststencilref = gl_State.mStencilRef;
		vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, laststencilref);
	}
	if (gl_State.mOffsetFactor != lastoffset[0] || gl_State.mOffsetUnits != lastoffset[1])
	{
		lastoffset[0] = gl_State.mOffsetFactor;
		lastoffset[1] = gl_State.mOffsetUnits;
		vkCmdSetDepthBias(cmd, lastoffset[1], 0.f, lastoffset[0]);
	}

	// [Karto] Both parts must be in the same chunk.
	const FVkParams &params = vk->mParams;
	bool newmatrices = matrixchunk == NULL || lastmatrix != gl_State.mMatrixChange;
	bool newparams = paramchunk == NULL || memcmp(&params, &lastparams, sizeof(params)) != 0;
	for (int i = 0; i < 2 && (newmatrices || newparams || matrixchunk != paramchunk); i++)
	{
		if (newparams || paramchunk != uniforms.current)
		{
			lastparams = params;
			paramoffset = uint32_t(Allocate(uniforms, sizeof(FVkParams), uniformalign));
			paramchunk = uniforms.current;
			memcpy(paramchunk->map + paramoffset, &params, sizeof(params));
			newparams = false;
		}
		if (newmatrices || matrixchunk != uniforms.current)
		{
			FMatrix mvp = gl_State.Projection();
			mvp.Multiply(gl_State.ModelView().m);
			matrixoffset = uint32_t(Allocate(uniforms, sizeof(FVkMatrices), uniformalign));
			matrixchunk = uniforms.current;
			FVkMatrices *m = (FVkMatrices *)(matrixchunk->map + matrixoffset);
			memcpy(m->mvp, mvp.m, sizeof(m->mvp));
			memcpy(m->modelview, gl_State.ModelView().m, sizeof(m->modelview));
			memcpy(m->model, gl_State.TextureMatrix(7).m, sizeof(m->model));
			memcpy(m->texture, gl_State.TextureMatrix(0).m, sizeof(m->texture));
			for (int p = 0; p < NUM_CLIPPLANES && gl_State.mBits >= STB_CLIPPLANE0; p++)
			{
				if (gl_State.mBits & (STB_CLIPPLANE0 << p)) memcpy(m->clipplanes[p], gl_State.mClipPlanes[p], sizeof(m->clipplanes[p]));
				else memset(m->clipplanes[p], 0, sizeof(m->clipplanes[p]));
			}
			lastmatrix = gl_State.mMatrixChange;
			newmatrices = false;
		}
	}
	const uint32_t offsets[] = { matrixoffset, paramoffset };
	if (lastsets[0] != matrixchunk->set.set || lastoffsets[0] != offsets[0] || lastoffsets[1] != offsets[1])
	{
		lastsets[0] = matrixchunk->set.set;
		lastoffsets[0] = offsets[0];
		lastoffsets[1] = offsets[1];
		vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &lastsets[0], 2, offsets);
	}
	if (lastsets[1] != storage.current->set.set)
	{
		lastsets[1] = storage.current->set.set;
		vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 1, 1, &lastsets[1], 0, NULL);
	}
	for (int i = 0; i < FVulkanRenderer::TEXTURE_UNITS; i++) BindTextureSet(i);
}

void FVulkanRenderer::Draw(int primtype, unsigned int vertexbuffer, unsigned int indexbuffer, const int *counts, const void *const *offsets, unsigned int ranges)
{
	if (d->shader < 0) return;
	d->PrepareDraw(primtype, d->lights);
	const VkCommandBuffer cmd = d->current.commands;
	const VkBuffer vertices = d->buffers[vertexbuffer].buffer, indices = d->buffers[indexbuffer].buffer;
	if (vertices != d->lastvertices)
	{
		const VkDeviceSize offset = 0;
		d->lastvertices = vertices;
		vkCmdBindVertexBuffers(cmd, 0, 1, &vertices, &offset);
	}
	if (indices != d->lastindices)
	{
		d->lastindices = indices;
		vkCmdBindIndexBuffer(cmd, indices, 0, VK_INDEX_TYPE_UINT32);
	}
	for (unsigned int i = 0; i < ranges; i++) vkCmdDrawIndexed(cmd, counts[i], 1, uint32_t(size_t(offsets[i]) / sizeof(uint32_t)), 0, 0);
}

unsigned int FVulkanRenderer::DrawState()
{
	FVkDrawState state;
	memset(&state, 0, sizeof(state));
	state.key = d->PipelineKey(GL_TRIANGLES);
	state.params = mParams;
	state.matrix = gl_State.mMatrixChange;
	memcpy(state.bound, d->bound, sizeof(state.bound));
	if (memcmp(&state, &d->drawstate, sizeof(state)) != 0)
	{
		d->drawstate = state;
		d->drawstates++;
	}
	return d->drawstates;
}

void FVulkanRenderer::DrawSprites(unsigned int first, unsigned int count)
{
	if (d->shader < 0) return;
	// [Karto] Sprites get their light with the color, so their shader doesn't need the lights.
	d->PrepareDraw(GL_TRIANGLE_STRIP, d->records);
	const VkBuffer vertices = d->instances.current->buffer;
	if (vertices != d->lastvertices)
	{
		const VkDeviceSize offset = 0;
		d->lastvertices = vertices;
		vkCmdBindVertexBuffers(d->current.commands, 0, 1, &vertices, &offset);
	}
	vkCmdDraw(d->current.commands, 4, count, 0, uint32_t(d->instancepos / sizeof(FVkSprite)) + first);
}

//==========================================================================

unsigned int FVulkanRenderer::GenQuery()
{
	if (d->queryserial.Size() == 0) d->queryserial.Push(0);	// [Karto] 0 is no query
	const unsigned int id = d->queryserial.Push(0);
	if (id / QUERIES_PER_POOL >= d->querypools.size())
	{
		VkQueryPoolCreateInfo info = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
		info.queryType = VK_QUERY_TYPE_OCCLUSION;
		info.queryCount = QUERIES_PER_POOL;
		VkQueryPool querypool;
		Check(vkCreateQueryPool(d->dev, &info, NULL, &querypool), "vkCreateQueryPool");
		d->querypools.push_back(querypool);
	}
	return id;
}

void FVulkanRenderer::BeginQuery(unsigned int id)
{
	d->BeginPass();
	const VkQueryPool querypool = d->querypools[id / QUERIES_PER_POOL];
	vkCmdResetQueryPool(d->current.upload, querypool, id % QUERIES_PER_POOL, 1);
	d->uploadused = true;
	vkCmdBeginQuery(d->current.commands, querypool, id % QUERIES_PER_POOL, 0);
	d->queryserial[id] = d->serial;
}

void FVulkanRenderer::EndQuery(unsigned int id)
{
	vkCmdEndQuery(d->current.commands, d->querypools[id / QUERIES_PER_POOL], id % QUERIES_PER_POOL);
}

bool FVulkanRenderer::QueryReady(unsigned int id)
{
	if (d->queryserial[id] > d->done) d->UpdateDone();
	return d->queryserial[id] <= d->done;
}

unsigned int FVulkanRenderer::GetQuery(unsigned int id)
{
	if (d->queryserial[id] == d->serial) d->Submit();
	if (d->queryserial[id] > d->done) d->WaitFor(d->queryserial[id]);
	uint32_t result = 1;
	vkGetQueryPoolResults(d->dev, d->querypools[id / QUERIES_PER_POOL], id % QUERIES_PER_POOL, 1, sizeof(result), &result, sizeof(result), VK_QUERY_RESULT_WAIT_BIT);
	return result;
}

//==========================================================================

void FVulkanRenderer::ReadPixels(int x, int y, int w, int h, unsigned char *rgb)
{
	VkBuffer buffer;
	VmaAllocation allocation;
	char *map;
	d->CreateMappedBuffer(VkDeviceSize(w) * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, buffer, allocation, map);
	d->BeginCommands();
	d->EndPass();
	d->commandsused = true;
	const VkCommandBuffer cmd = d->current.commands;
	const VkPipelineStageFlags drawstage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	const VkAccessFlags drawaccess = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
	d->Barrier(cmd, d->colorimage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, drawaccess, VK_ACCESS_TRANSFER_READ_BIT, drawstage, VK_PIPELINE_STAGE_TRANSFER_BIT);
	VkBufferImageCopy region = {};
	region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	region.imageSubresource.layerCount = 1;
	region.imageOffset.x = x;
	region.imageOffset.y = y;
	region.imageExtent.width = w;
	region.imageExtent.height = h;
	region.imageExtent.depth = 1;
	vkCmdCopyImageToBuffer(cmd, d->colorimage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &region);
	d->Barrier(cmd, d->colorimage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, drawaccess, VK_PIPELINE_STAGE_TRANSFER_BIT, drawstage);
	VkMemoryBarrier barrier = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT };
	vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, NULL, 0, NULL);
	const uint64_t number = d->serial;
	d->Submit();
	d->WaitFor(number);
	const unsigned char *src = (const unsigned char *)map;
	for (int i = w * h; i > 0; i--, src += 4, rgb += 3)
	{
		rgb[0] = src[0];
		rgb[1] = src[1];
		rgb[2] = src[2];
	}
	vmaDestroyBuffer(d->allocator, buffer, allocation);
}

//==========================================================================

void FVkImpl::CreatePresent()
{
	presentset = AllocateSet(texturelayout);
	const VkDescriptorImageInfo info = { GetSampler(3), colorview, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
	VkWriteDescriptorSet write = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
	write.dstSet = presentset.set;
	write.descriptorCount = 1;
	write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	write.pImageInfo = &info;
	vkUpdateDescriptorSets(dev, 1, &write, 0, NULL);
	swapchain = VulkanSwapChainBuilder().Create(device.get());
}

void FVkImpl::UpdateSwapchain()
{
	WaitIdle();
	swapchaindirty = presentlost = false;
	vkDeviceWaitIdle(dev);
	for (size_t i = 0; i < presentbuffers.size(); i++) vkDestroyFramebuffer(dev, presentbuffers[i], NULL);
	presentbuffers.clear();
	presentsemaphores.clear();
	std::vector<VkImageView> views;
	VkFormat format = VK_FORMAT_UNDEFINED;
	VkImageLayout layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
	presentwidth = width;
	presentheight = height;
#ifdef _WIN32
	if (vid_vulkan_dxgi && !vsync && FVkDxgi::IsPossible(device.get()) && width > 0 && height > 0)
	{
		swapchain = VulkanSwapChainBuilder().Create(device.get());
		if (dxgi == NULL) dxgi.reset(new FVkDxgi(device.get()));
		const std::string problem = dxgi->Open(width, height);
		if (problem.empty())
		{
			for (const FVkDxgi::FPicture &picture : dxgi->Pictures()) views.push_back(picture.view);
			format = VkFormat(FVkDxgi::FORMAT);
			layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		}
		else
		{
			Printf("Vulkan pictures can't be shown through Direct3D (%s)\n", problem.c_str());
			dxgi.reset();
			vid_vulkan_dxgi = false;
		}
	}
	else dxgi.reset();
#endif
	if (views.empty()) try
	{
		swapchain->Create(width, height, 3, vsync, false, false);
	}
	catch (const std::exception &err)
	{
		I_FatalError("Vulkan: %s", err.what());
	}
	if (views.empty())
	{
		if (swapchain->Lost() || swapchain->ImageCount() == 0)
		{
			swapchaindirty = true;	// [Karto] the window is minimized
			return;
		}
		for (int i = 0; i < swapchain->ImageCount(); i++) views.push_back(swapchain->GetImageView(i)->view);
		format = swapchain->Format().format;
		presentwidth = swapchain->Width();
		presentheight = swapchain->Height();
	}

	if (format != presentformat || layout != presentfinallayout)
	{
		if (presentpipeline != VK_NULL_HANDLE) vkDestroyPipeline(dev, presentpipeline, NULL);
		if (presentpass != VK_NULL_HANDLE) vkDestroyRenderPass(dev, presentpass, NULL);
		presentformat = format;
		presentfinallayout = layout;

		VkAttachmentDescription attachment = {};
		attachment.format = presentformat;
		attachment.samples = VK_SAMPLE_COUNT_1_BIT;
		attachment.loadOp = attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		attachment.finalLayout = layout;
		const VkAttachmentReference color = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
		VkSubpassDescription subpass = {};
		subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
		subpass.colorAttachmentCount = 1;
		subpass.pColorAttachments = &color;
		VkSubpassDependency dependency = {};
		dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
		dependency.srcStageMask = dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		VkRenderPassCreateInfo info = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
		info.attachmentCount = 1;
		info.pAttachments = &attachment;
		info.subpassCount = 1;
		info.pSubpasses = &subpass;
		info.dependencyCount = 1;
		info.pDependencies = &dependency;
		Check(vkCreateRenderPass(dev, &info, NULL, &presentpass), "vkCreateRenderPass");

		VkPipelineShaderStageCreateInfo stages[2] = { { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO }, { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO } };
		try
		{
			stages[0].module = Compile(ShaderType::Vertex, "present.vp", { "#version 450\n", ReadShader("present.vp") });
			stages[1].module = Compile(ShaderType::Fragment, "present.fp", { "#version 450\n", ReadShader("present.fp") });
		}
		catch (const std::exception &err)
		{
			I_FatalError("Vulkan: %s", err.what());
		}
		stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
		stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
		stages[0].pName = stages[1].pName = "main";
		VkPipelineVertexInputStateCreateInfo input = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
		VkPipelineInputAssemblyStateCreateInfo assembly = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
		assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
		VkPipelineViewportStateCreateInfo viewport = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
		viewport.viewportCount = viewport.scissorCount = 1;
		VkPipelineRasterizationStateCreateInfo raster = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
		raster.lineWidth = 1.f;
		VkPipelineMultisampleStateCreateInfo multisample = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
		multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
		VkPipelineColorBlendAttachmentState blendattachment = {};
		blendattachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
		VkPipelineColorBlendStateCreateInfo blend = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
		blend.attachmentCount = 1;
		blend.pAttachments = &blendattachment;
		const VkDynamicState dynamics[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
		VkPipelineDynamicStateCreateInfo dynamic = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
		dynamic.dynamicStateCount = 2;
		dynamic.pDynamicStates = dynamics;
		VkGraphicsPipelineCreateInfo pipeinfo = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
		pipeinfo.stageCount = 2;
		pipeinfo.pStages = stages;
		pipeinfo.pVertexInputState = &input;
		pipeinfo.pInputAssemblyState = &assembly;
		pipeinfo.pViewportState = &viewport;
		pipeinfo.pRasterizationState = &raster;
		pipeinfo.pMultisampleState = &multisample;
		pipeinfo.pColorBlendState = &blend;
		pipeinfo.pDynamicState = &dynamic;
		pipeinfo.layout = presentlayout;
		pipeinfo.renderPass = presentpass;
		Check(vkCreateGraphicsPipelines(dev, pipelinecache, 1, &pipeinfo, NULL, &presentpipeline), "vkCreateGraphicsPipelines");
		vkDestroyShaderModule(dev, stages[0].module, NULL);
		vkDestroyShaderModule(dev, stages[1].module, NULL);
	}

	for (size_t i = 0; i < views.size(); i++)
	{
		VkFramebufferCreateInfo info = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
		info.renderPass = presentpass;
		info.attachmentCount = 1;
		info.pAttachments = &views[i];
		info.width = presentwidth;
		info.height = presentheight;
		info.layers = 1;
		VkFramebuffer fb;
		Check(vkCreateFramebuffer(dev, &info, NULL, &fb), "vkCreateFramebuffer");
		presentbuffers.push_back(fb);
		presentsemaphores.push_back(std::unique_ptr<VulkanSemaphore>(new VulkanSemaphore(device.get())));
	}
}

void FVulkanRenderer::RenewSwapchain()
{
	d->swapchaindirty = true;
}

void FVulkanRenderer::SetVSync(bool on)
{
	if (d->vsync == on) return;
	d->vsync = on;
	d->swapchaindirty = true;
}

void FVkImpl::PresentPicture(const FVkJob *job)
{
	FVkPresentSlot &slot = presentslots[framecount % (FRAMES_IN_FLIGHT + 1)];
#ifdef _WIN32
	if (dxgi != NULL) dxgi->WaitForDrawn(FRAMES_IN_FLIGHT + 1);
	else
#endif
	CheckVulkanError(vkWaitForFences(dev, 1, &slot.fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
#ifdef _WIN32
	const int image = dxgi != NULL ? dxgi->NextPicture() : swapchain->AcquireImage(slot.acquired.get());
#else
	const int image = swapchain->AcquireImage(slot.acquired.get());
#endif
	if (image < 0)
	{
		presentlost = swapchain->Lost();
		return;
	}
	framecount++;

	const VkCommandBuffer cmd = slot.commands;
	VkCommandBufferBeginInfo begin = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
	begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	CheckVulkanError(vkBeginCommandBuffer(cmd, &begin), "vkBeginCommandBuffer");
	const VkPipelineStageFlags drawstage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	const VkAccessFlags drawaccess = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
	Barrier(cmd, colorimage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, drawaccess, VK_ACCESS_SHADER_READ_BIT, drawstage, TEXTURE_STAGE);
	VkRenderPassBeginInfo info = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
	info.renderPass = presentpass;
	info.framebuffer = presentbuffers[image];
	info.renderArea.extent.width = presentwidth;
	info.renderArea.extent.height = presentheight;
	vkCmdBeginRenderPass(cmd, &info, VK_SUBPASS_CONTENTS_INLINE);
	const VkViewport viewport = { 0.f, 0.f, float(info.renderArea.extent.width), float(info.renderArea.extent.height), 0.f, 1.f };
	vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, presentpipeline);
	vkCmdSetViewport(cmd, 0, 1, &viewport);
	vkCmdSetScissor(cmd, 0, 1, &info.renderArea);
	vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, presentlayout, 0, 1, &presentset.set, 0, NULL);
	const int height = presentheight;
	vkCmdPushConstants(cmd, presentlayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(height), &height);
	vkCmdDraw(cmd, 3, 1, 0, 0);
	vkCmdEndRenderPass(cmd);
	Barrier(cmd, colorimage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, drawaccess, TEXTURE_STAGE, drawstage);
#ifdef _WIN32
	if (dxgi != NULL)
	{
		VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
		barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		barrier.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
		barrier.srcQueueFamilyIndex = device->GraphicsFamily;
		barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
		barrier.image = dxgi->Pictures()[image].image;
		barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		barrier.subresourceRange.levelCount = barrier.subresourceRange.layerCount = 1;
		vkCmdPipelineBarrier(cmd, drawstage, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
		CheckVulkanError(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");
		VkCommandBuffer cmds[3];
		unsigned int count = 0;
		if (job != NULL && job->upload) cmds[count++] = job->submit.upload;
		if (job != NULL) cmds[count++] = job->submit.commands;
		cmds[count++] = cmd;
		const VkResult result = dxgi->Send(cmds, count, job != NULL ? job->submit.fence : VK_NULL_HANDLE);
		if (result == VK_ERROR_OUT_OF_DATE_KHR) presentlost = true;
		else CheckVulkanError(result, "vkQueueSubmit");
		return;
	}
#endif
	CheckVulkanError(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");

	VkSubmitInfo submit = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
	submit.commandBufferCount = 1;
	submit.pCommandBuffers = &cmd;
	submit.waitSemaphoreCount = submit.signalSemaphoreCount = 1;
	submit.pWaitSemaphores = &slot.acquired->semaphore;
	submit.pWaitDstStageMask = &drawstage;
	submit.pSignalSemaphores = &presentsemaphores[image]->semaphore;
	CheckVulkanError(vkResetFences(dev, 1, &slot.fence), "vkResetFences");
	CheckVulkanError(vkQueueSubmit(device->GraphicsQueue, 1, &submit, slot.fence), "vkQueueSubmit");
	swapchain->QueuePresent(image, presentsemaphores[image].get());
	presentlost = swapchain->Lost();
}

void FVulkanRenderer::Present(bool finish)
{
	if (d->swapchaindirty || d->presentlost) d->UpdateSwapchain();
	const uint64_t number = d->serial;
	d->Submit(!d->presentbuffers.empty(), finish);
	// [Karto] With vsync, being further ahead would only add delay.
	if (finish || d->vsync) d->WaitIdle();
	d->frames.push_back(number);
	while (d->frames.size() >= FRAMES_IN_FLIGHT)
	{
		d->WaitFor(d->frames.front());
		d->frames.pop_front();
	}
}
