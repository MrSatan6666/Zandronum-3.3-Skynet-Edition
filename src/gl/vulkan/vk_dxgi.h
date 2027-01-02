/*
** vk_dxgi.h
** Shows the pictures of the Vulkan renderer through Direct3D 12
**
**/

#ifndef __VK_DXGI_H
#define __VK_DXGI_H

#ifdef _WIN32

#include <memory>
#include <string>
#include <vector>

class VulkanDevice;

// [Karto] AMD's driver takes up to 0.25 ms to show a picture of Vulkan's own swapchain, and the next one has to wait for it.
// Direct3D 12 needs less than half of that, and Vulkan can draw right into the pictures of its swapchain.
class FVkDxgi
{
public:
	enum { PICTURES = 5, FORMAT = VK_FORMAT_B8G8R8A8_UNORM };

	struct FPicture
	{
		VkImage image;
		VkDeviceMemory memory;
		VkImageView view;
	};

	FVkDxgi(VulkanDevice *vulkandevice);
	~FVkDxgi();

	static bool IsPossible(VulkanDevice *device);

	// The card must be idle for this. It returns what went wrong.
	std::string Open(int width, int height);

	const std::vector<FPicture> &Pictures() const { return pictures; }
	int NextPicture() const { return int((frame + 1 + offset) % PICTURES); }

	// Waits until the picture this many before the next one is drawn.
	void WaitForDrawn(unsigned int before);

	// Sends the commands that draw the next picture and shows it.
	VkResult Send(const VkCommandBuffer *commands, unsigned int count, VkFence fence);

private:
	struct FObjects;

	void Close();
	std::string CreateObjects();
	std::string CreateFence(int number);
	std::string AddPicture(int number, int width, int height);

	VulkanDevice *device;
	std::unique_ptr<FObjects> objects;
	std::vector<FPicture> pictures;
	VkSemaphore semaphores[2];	// drawn, shown
	uint64_t frame;
	unsigned int offset;
};

#endif

#endif //__VK_DXGI_H
