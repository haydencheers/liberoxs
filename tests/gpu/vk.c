/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vk.exe [rounds]: what Vulkan there is, then work on it whose result is checked, and how long a round trip takes */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include "crash.h"
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>
#define CHECK(x) do { VkResult r_ = (x); if (r_) { printf("FAILED %s: %d\n", #x, r_); return 1; } } while (0)
static PFN_vkGetInstanceProcAddr gipa;
static VkInstance in;
static VkDevice d;
#define I(n) PFN_vk##n n = (PFN_vk##n)gipa(in, "vk" #n)
#define D(n) PFN_vk##n n = (PFN_vk##n)GetDeviceProcAddr(d, "vk" #n)
static double now(void) { LARGE_INTEGER c, f; QueryPerformanceCounter(&c); QueryPerformanceFrequency(&f); return (double)c.QuadPart * 1e3 / (double)f.QuadPart; }
int main(int argc, char **argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 200;
	double t = now();
	setvbuf(stdout, NULL, _IONBF, 0);
	SAY_CRASHES(); WATCH();
	HMODULE m = LoadLibraryA("vulkan-1.dll");
	if (!m || !(gipa = (void *)GetProcAddress(m, "vkGetInstanceProcAddr"))) { printf("FAILED no loader %lu\n", GetLastError()); return 1; }
	PFN_vkCreateInstance CreateInstance = (void *)gipa(NULL, "vkCreateInstance");
	VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2 };
	CHECK(CreateInstance(&(VkInstanceCreateInfo){ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app }, NULL, &in));
	I(EnumeratePhysicalDevices); I(GetPhysicalDeviceProperties); I(GetPhysicalDeviceMemoryProperties); I(CreateDevice); I(GetDeviceProcAddr); I(DestroyInstance);
	VkPhysicalDevice p[8]; uint32_t n = 8;
	CHECK(EnumeratePhysicalDevices(in, &n, p));
	if (!n) { printf("FAILED no devices\n"); return 1; }
	for (uint32_t i = 0; i < n; i++) {
		VkPhysicalDeviceProperties q; GetPhysicalDeviceProperties(p[i], &q);
		printf("device %u: %s, Vulkan %u.%u.%u\n", i, q.deviceName, VK_API_VERSION_MAJOR(q.apiVersion), VK_API_VERSION_MINOR(q.apiVersion), VK_API_VERSION_PATCH(q.apiVersion));
	}
	float one = 1;
	VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &one };
	CHECK(CreateDevice(p[0], &(VkDeviceCreateInfo){ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi }, NULL, &d));
	printf("ready after %.0f ms\n", now() - t);
	D(GetDeviceQueue); D(CreateBuffer); D(GetBufferMemoryRequirements); D(AllocateMemory); D(BindBufferMemory); D(MapMemory); D(CreateCommandPool); D(AllocateCommandBuffers);
	D(BeginCommandBuffer); D(EndCommandBuffer); D(CmdFillBuffer); D(CmdCopyBuffer); D(QueueSubmit); D(CreateFence); D(WaitForFences); D(ResetFences); D(DestroyDevice); D(FreeMemory); D(DestroyBuffer);
	VkQueue q; GetDeviceQueue(d, 0, 0, &q);
	VkPhysicalDeviceMemoryProperties mp; GetPhysicalDeviceMemoryProperties(p[0], &mp);
	enum { SIZE = 16 << 20 };
	VkBuffer b[2]; VkDeviceMemory mem[2]; uint32_t *at[2];
	for (int i = 0; i < 2; i++) {
		CHECK(CreateBuffer(d, &(VkBufferCreateInfo){ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = SIZE, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT }, NULL, &b[i]));
		VkMemoryRequirements r; GetBufferMemoryRequirements(d, b[i], &r);
		uint32_t k = 0;
		while (k < mp.memoryTypeCount && !((r.memoryTypeBits >> k & 1) && (mp.memoryTypes[k].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))) k++;
		CHECK(AllocateMemory(d, &(VkMemoryAllocateInfo){ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = r.size, .memoryTypeIndex = k }, NULL, &mem[i]));
		CHECK(BindBufferMemory(d, b[i], mem[i], 0));
		CHECK(MapMemory(d, mem[i], 0, VK_WHOLE_SIZE, 0, (void **)&at[i]));
	}
	VkCommandPool pool; VkCommandBuffer cb; VkFence f;
	CHECK(CreateCommandPool(d, &(VkCommandPoolCreateInfo){ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT }, NULL, &pool));
	CHECK(AllocateCommandBuffers(d, &(VkCommandBufferAllocateInfo){ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1 }, &cb));
	CHECK(CreateFence(d, &(VkFenceCreateInfo){ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }, NULL, &f));
	long wrong = 0; double worst = 0; t = now();
	for (int i = 0; i < rounds; i++) {
		double s = now();
		at[0][0] = (uint32_t)i * 7 + 1; at[0][SIZE / 4 - 1] = ~(uint32_t)i;
		CHECK(BeginCommandBuffer(cb, &(VkCommandBufferBeginInfo){ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO }));
		CmdFillBuffer(cb, b[0], 4096, 4096, (uint32_t)i);
		VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT };
		((PFN_vkCmdPipelineBarrier)GetDeviceProcAddr(d, "vkCmdPipelineBarrier"))(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
		CmdCopyBuffer(cb, b[0], b[1], 1, &(VkBufferCopy){ 0, 0, SIZE });
		CHECK(EndCommandBuffer(cb));
		CHECK(QueueSubmit(q, 1, &(VkSubmitInfo){ VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb }, f));
		CHECK(WaitForFences(d, 1, &f, VK_TRUE, 5000000000ull));
		CHECK(ResetFences(d, 1, &f));
		wrong += at[1][0] != (uint32_t)i * 7 + 1; wrong += at[1][SIZE / 4 - 1] != ~(uint32_t)i;
		for (int k = 1024; k < 2048; k++) wrong += at[1][k] != (uint32_t)i;
		if (now() - s > worst) worst = now() - s;
	}
	printf("%d rounds, 16 MB copied in each: %.2f ms each, worst %.1f; %ld wrong\n", rounds, (now() - t) / rounds, worst, wrong);
	for (int i = 0; i < 2; i++) { DestroyBuffer(d, b[i], NULL); FreeMemory(d, mem[i], NULL); }
	DestroyDevice(d, NULL); DestroyInstance(in, NULL);
	printf("%s\n", wrong ? "FAILED" : "ok");
	return wrong != 0;
}
