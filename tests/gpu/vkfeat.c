/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vkfeat.exe: which of the things that Direct3D-on-Vulkan (DXVK) needs the GPU in Windows has */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>
int main(void)
{
	HMODULE m = LoadLibraryA("vulkan-1.dll");
	PFN_vkGetInstanceProcAddr gipa = m ? (void *)GetProcAddress(m, "vkGetInstanceProcAddr") : NULL;
	if (!gipa) { puts("no Vulkan"); return 1; }
	PFN_vkCreateInstance create = (void *)gipa(NULL, "vkCreateInstance");
	VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3 };
	VkInstance in;
	if (create(&(VkInstanceCreateInfo){ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app }, NULL, &in)) { puts("no instance"); return 1; }
	PFN_vkEnumeratePhysicalDevices list = (void *)gipa(in, "vkEnumeratePhysicalDevices");
	PFN_vkGetPhysicalDeviceProperties prop = (void *)gipa(in, "vkGetPhysicalDeviceProperties");
	PFN_vkGetPhysicalDeviceFeatures2 feat = (void *)gipa(in, "vkGetPhysicalDeviceFeatures2");
	PFN_vkEnumerateDeviceExtensionProperties exts = (void *)gipa(in, "vkEnumerateDeviceExtensionProperties");
	VkPhysicalDevice p; uint32_t n = 1;
	list(in, &n, &p);
	VkPhysicalDeviceProperties q; prop(p, &q);
	printf("%s, Vulkan %u.%u.%u, %u bytes of push constants\n", q.deviceName, VK_API_VERSION_MAJOR(q.apiVersion), VK_API_VERSION_MINOR(q.apiVersion), VK_API_VERSION_PATCH(q.apiVersion), q.limits.maxPushConstantsSize);
	VkPhysicalDeviceRobustness2FeaturesEXT r2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT };
	VkPhysicalDeviceTransformFeedbackFeaturesEXT tf = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT, &r2 };
	VkPhysicalDeviceVulkan13Features v13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &tf };
	VkPhysicalDeviceVulkan12Features v12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &v13 };
	VkPhysicalDeviceFeatures2 f = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &v12 };
	feat(p, &f);
#define SAY(s, x) printf("%-48s %s\n", #x, s.x ? "yes" : "NO")
	SAY(f.features, geometryShader); SAY(f.features, tessellationShader); SAY(f.features, shaderCullDistance); SAY(f.features, shaderClipDistance);
	SAY(f.features, depthClamp); SAY(f.features, depthBiasClamp); SAY(f.features, dualSrcBlend); SAY(f.features, fillModeNonSolid); SAY(f.features, multiViewport);
	SAY(f.features, textureCompressionBC); SAY(f.features, shaderInt64); SAY(f.features, occlusionQueryPrecise); SAY(f.features, imageCubeArray);
	SAY(v12, bufferDeviceAddress); SAY(v12, descriptorIndexing); SAY(v12, scalarBlockLayout); SAY(v12, vulkanMemoryModel); SAY(v13, dynamicRendering); SAY(v13, synchronization2);
	SAY(tf, transformFeedback); SAY(r2, nullDescriptor); SAY(r2, robustBufferAccess2);
	uint32_t ne = 0; exts(p, NULL, &ne, NULL);
	VkExtensionProperties *e = malloc(ne * sizeof *e); exts(p, NULL, &ne, e);
	const char *want[] = { "VK_EXT_depth_clip_enable", "VK_KHR_maintenance5", "VK_KHR_maintenance6", "VK_KHR_load_store_op_none", "VK_EXT_robustness2", "VK_EXT_transform_feedback", "VK_EXT_custom_border_color" };
	for (int i = 0; i < 7; i++) {
		int has = 0; for (uint32_t k = 0; k < ne; k++) has |= !strcmp(e[k].extensionName, want[i]);
		printf("%-48s %s\n", want[i], has ? "yes" : "NO");
	}
	return 0;
}
