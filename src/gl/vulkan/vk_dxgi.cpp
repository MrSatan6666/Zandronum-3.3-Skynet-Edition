/*
** vk_dxgi.cpp
** Shows the pictures of the Vulkan renderer through Direct3D 12
**
**/

#ifdef _WIN32

#include <zvulkan/vulkanbuilders.h>
#include <zvulkan/vulkansurface.h>
#include <d3d12.h>
#include <dxgi1_5.h>
#include <wrl/client.h>
#include "vk_dxgi.h"

using Microsoft::WRL::ComPtr;

// [Karto] A picture can be drawn over once the one after it is on the screen. With the newest one, both APIs would only wait for each other.
static const uint64_t REUSE_DISTANCE = 3;

struct FVkDxgi::FObjects
{
	ComPtr<IDXGIFactory5> factory;
	ComPtr<ID3D12Device> device;
	ComPtr<ID3D12CommandQueue> queue;
	ComPtr<IDXGISwapChain3> swapchain;
	ComPtr<ID3D12Fence> fences[2];	// drawn, shown
};

static std::string Problem(const char *what, long code)
{
	char text[96];
	snprintf(text, sizeof(text), "%s: %08lx", what, code);
	return text;
}

#define TRY(call) { const HRESULT code = (call); if (FAILED(code)) return Problem(#call, code); }
#define TRYVK(call) { const VkResult code = (call); if (code != VK_SUCCESS) return Problem(#call, code); }

//==========================================================================

FVkDxgi::FVkDxgi(VulkanDevice *vulkandevice)
{
	device = vulkandevice;
	semaphores[0] = semaphores[1] = VK_NULL_HANDLE;
	frame = 0;
	offset = 0;
}

FVkDxgi::~FVkDxgi()
{
	Close();
	for (int i = 0; i < 2; i++) vkDestroySemaphore(device->device, semaphores[i], NULL);
}

bool FVkDxgi::IsPossible(VulkanDevice *device)
{
	const VkPhysicalDeviceProperties &props = device->PhysicalDevice.Properties.Properties;
	return props.vendorID == 0x1002 && props.apiVersion >= VK_API_VERSION_1_1 && device->Instance->ApiVersion >= VK_API_VERSION_1_1 &&
		device->SupportsExtension(VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME) &&
		device->SupportsExtension(VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME) &&
		device->SupportsExtension(VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
}

//==========================================================================

std::string FVkDxgi::CreateObjects()
{
	// [Karto] Loaded like this because the game must also start where they don't exist.
	const HMODULE dxgi = LoadLibraryW(L"dxgi.dll"), d3d12 = LoadLibraryW(L"d3d12.dll");
	if (dxgi == NULL || d3d12 == NULL) return "no Direct3D 12";
	typedef HRESULT (WINAPI *FCreateFactory)(UINT, REFIID, void **);
	const FCreateFactory createfactory = (FCreateFactory)GetProcAddress(dxgi, "CreateDXGIFactory2");
	const PFN_D3D12_CREATE_DEVICE createdevice = (PFN_D3D12_CREATE_DEVICE)GetProcAddress(d3d12, "D3D12CreateDevice");
	if (createfactory == NULL || createdevice == NULL) return "no Direct3D 12";

	VkPhysicalDeviceIDProperties ids = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES };
	VkPhysicalDeviceProperties2 props = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &ids };
	vkGetPhysicalDeviceProperties2(device->PhysicalDevice.Device, &props);
	if (!ids.deviceLUIDValid) return "unknown graphics card";
	LUID luid;
	memcpy(&luid, ids.deviceLUID, sizeof(luid));

	objects.reset(new FObjects);
	TRY(createfactory(0, IID_PPV_ARGS(&objects->factory)));
	BOOL tearing = FALSE;
	TRY(objects->factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing)));
	if (!tearing) return "no pictures without vsync";
	ComPtr<IDXGIAdapter1> adapter;
	TRY(objects->factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter)));
	TRY(createdevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&objects->device)));
	const D3D12_COMMAND_QUEUE_DESC desc = {};
	TRY(objects->device->CreateCommandQueue(&desc, IID_PPV_ARGS(&objects->queue)));
	std::string problem = CreateFence(0);
	if (problem.empty()) problem = CreateFence(1);
	return problem;
}

std::string FVkDxgi::CreateFence(int number)
{
	TRY(objects->device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&objects->fences[number])));
	VkSemaphoreTypeCreateInfo type = { VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
	type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
	const VkSemaphoreCreateInfo info = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type };
	TRYVK(vkCreateSemaphore(device->device, &info, NULL, &semaphores[number]));

	VkImportSemaphoreWin32HandleInfoKHR import = { VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR };
	import.semaphore = semaphores[number];
	import.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
	TRY(objects->device->CreateSharedHandle(objects->fences[number].Get(), NULL, GENERIC_ALL, NULL, &import.handle));
	const VkResult result = vkImportSemaphoreWin32HandleKHR(device->device, &import);
	CloseHandle(import.handle);
	TRYVK(result);
	return "";
}

//==========================================================================

std::string FVkDxgi::Open(int width, int height)
{
	if (objects == NULL)
	{
		const std::string problem = CreateObjects();
		if (!problem.empty()) return problem;
	}
	Close();

	DXGI_SWAP_CHAIN_DESC1 desc = {};
	desc.Width = width;
	desc.Height = height;
	desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	desc.BufferCount = PICTURES;
	desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	desc.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
	const HWND window = device->Surface->Window;
	ComPtr<IDXGISwapChain1> swapchain;
	TRY(objects->factory->CreateSwapChainForHwnd(objects->queue.Get(), window, &desc, NULL, NULL, &swapchain));
	TRY(swapchain.As(&objects->swapchain));
	objects->factory->MakeWindowAssociation(window, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER);

	for (int i = 0; i < PICTURES; i++)
	{
		const std::string problem = AddPicture(i, width, height);
		if (!problem.empty()) return problem;
	}
	offset = unsigned((objects->swapchain->GetCurrentBackBufferIndex() + PICTURES - (frame + 1) % PICTURES) % PICTURES);
	return "";
}

std::string FVkDxgi::AddPicture(int number, int width, int height)
{
	pictures.push_back(FPicture());
	FPicture &picture = pictures.back();
	memset(&picture, 0, sizeof(picture));

	VkExternalMemoryImageCreateInfo external = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO };
	external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
	VkImageCreateInfo info = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &external };
	info.imageType = VK_IMAGE_TYPE_2D;
	info.format = VkFormat(FORMAT);
	info.extent.width = width;
	info.extent.height = height;
	info.extent.depth = info.mipLevels = info.arrayLayers = 1;
	info.samples = VK_SAMPLE_COUNT_1_BIT;
	info.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	TRYVK(vkCreateImage(device->device, &info, NULL, &picture.image));

	ComPtr<ID3D12Resource> buffer;
	TRY(objects->swapchain->GetBuffer(number, IID_PPV_ARGS(&buffer)));
	VkMemoryDedicatedAllocateInfo dedicated = { VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO };
	dedicated.image = picture.image;
	VkImportMemoryWin32HandleInfoKHR import = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, &dedicated };
	import.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
	TRY(objects->device->CreateSharedHandle(buffer.Get(), NULL, GENERIC_ALL, NULL, &import.handle));
	VkMemoryWin32HandlePropertiesKHR props = { VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR };
	VkResult result = vkGetMemoryWin32HandlePropertiesKHR(device->device, import.handleType, import.handle, &props);
	if (result == VK_SUCCESS)
	{
		VkMemoryRequirements needs;
		vkGetImageMemoryRequirements(device->device, picture.image, &needs);
		const uint32_t types = needs.memoryTypeBits & props.memoryTypeBits;
		VkMemoryAllocateInfo allocate = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &import };
		allocate.allocationSize = needs.size;
		while (types != 0 && !(types & (1u << allocate.memoryTypeIndex))) allocate.memoryTypeIndex++;
		result = types != 0 ? vkAllocateMemory(device->device, &allocate, NULL, &picture.memory) : VK_ERROR_INVALID_EXTERNAL_HANDLE;
	}
	CloseHandle(import.handle);
	TRYVK(result);
	TRYVK(vkBindImageMemory(device->device, picture.image, picture.memory, 0));

	VkImageViewCreateInfo viewinfo = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
	viewinfo.image = picture.image;
	viewinfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
	viewinfo.format = info.format;
	viewinfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	viewinfo.subresourceRange.levelCount = viewinfo.subresourceRange.layerCount = 1;
	TRYVK(vkCreateImageView(device->device, &viewinfo, NULL, &picture.view));
	return "";
}

// [Karto] A window can only have one swapchain of this kind, and it only goes away when nothing uses its pictures anymore.
void FVkDxgi::Close()
{
	if (objects == NULL) return;
	ComPtr<ID3D12Fence> &shown = objects->fences[1];
	if (shown != NULL && shown->GetCompletedValue() < frame) shown->SetEventOnCompletion(frame, NULL);
	for (size_t i = 0; i < pictures.size(); i++)
	{
		vkDestroyImageView(device->device, pictures[i].view, NULL);
		vkDestroyImage(device->device, pictures[i].image, NULL);
		vkFreeMemory(device->device, pictures[i].memory, NULL);
	}
	pictures.clear();
	objects->swapchain.Reset();
}

//==========================================================================

void FVkDxgi::WaitForDrawn(unsigned int before)
{
	ComPtr<ID3D12Fence> &drawn = objects->fences[0];
	if (frame + 1 > before && drawn->GetCompletedValue() < frame + 1 - before) drawn->SetEventOnCompletion(frame + 1 - before, NULL);
}

VkResult FVkDxgi::Send(const VkCommandBuffer *commands, unsigned int count, VkFence fence)
{
	frame++;
	const uint64_t wait = frame > REUSE_DISTANCE ? frame - REUSE_DISTANCE : 0;
	const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	VkTimelineSemaphoreSubmitInfo values = { VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO };
	values.waitSemaphoreValueCount = values.signalSemaphoreValueCount = 1;
	values.pWaitSemaphoreValues = &wait;
	values.pSignalSemaphoreValues = &frame;
	VkSubmitInfo submit = { VK_STRUCTURE_TYPE_SUBMIT_INFO, &values };
	submit.commandBufferCount = count;
	submit.pCommandBuffers = commands;
	submit.waitSemaphoreCount = submit.signalSemaphoreCount = 1;
	submit.pWaitSemaphores = &semaphores[1];
	submit.pWaitDstStageMask = &stage;
	submit.pSignalSemaphores = &semaphores[0];
	const VkResult result = vkQueueSubmit(device->GraphicsQueue, 1, &submit, fence);
	if (result != VK_SUCCESS) return result;

	objects->queue->Wait(objects->fences[0].Get(), frame);
	const HRESULT shown = objects->swapchain->Present(0, DXGI_PRESENT_ALLOW_TEARING);
	objects->queue->Signal(objects->fences[1].Get(), frame);
	return SUCCEEDED(shown) ? VK_SUCCESS : VK_ERROR_OUT_OF_DATE_KHR;
}

#endif
