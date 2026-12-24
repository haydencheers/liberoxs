// SPDX-License-Identifier: GPL-3.0-or-later
// From linoxs (gpu/vulkan.c), whose owner allows its use here under this licence (24 Dec 2026).
/*
 * Between the renderer (virglrenderer/) and the Mac's Vulkan driver: the
 * functions that the renderer calls, which here come straight from the
 * driver, but for these differences (docs/gpu.md):
 *
 * - Memory that a program in the machine can see is a piece of the window (kgpu.c),
 *   given to the driver as memory of ours (VK_EXT_external_memory_host).
 *   Other memory is the driver's. So there are two types where it has one.
 * - The driver has no dma-bufs and no modifiers, with which Linux programs
 *   hand pictures to each other. We say that it has: a dma-buf is a
 *   piece of the window, and the only modifier is "linear".
 * - Rows of linear pictures are multiples of 256 bytes, as Mesa has them for
 *   windows (row_length).
 * - A shader that puts integers' bits into a float output gets an output of
 *   integers (spirv.c).
 *
 * The renderer's structs are its own decoded copies, so we change them in
 * place.
 */
#include <dlfcn.h>
#include <fcntl.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "venus-protocol/vulkan.h"
#include "gpu.h"

#define DMA_BUF VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
#define HOST VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT
enum { TYPE_OWN, TYPE_SHARED };		/* our memory types */

_Thread_local struct gpu_memory *gpu_exported;
_Thread_local uint32_t gpu_importing;

static PFN_vkGetInstanceProcAddr driver;

/* Functions of the driver, all found while the first instance and the first
 * device live. They are the same for later ones: it is one Mesa driver. */
#define PHYS_ALL(F) \
	F(vkGetPhysicalDeviceFeatures) \
	F(vkGetPhysicalDeviceFeatures2) \
	F(vkGetPhysicalDeviceProperties) \
	F(vkGetPhysicalDeviceProperties2) \
	F(vkGetPhysicalDeviceFormatProperties) \
	F(vkGetPhysicalDeviceQueueFamilyProperties) \
	F(vkGetPhysicalDeviceQueueFamilyProperties2) \
	F(vkGetPhysicalDeviceExternalFenceProperties) \
	F(vkGetPhysicalDeviceExternalSemaphoreProperties) \
	F(vkGetPhysicalDeviceSparseImageFormatProperties) \
	F(vkGetPhysicalDeviceSparseImageFormatProperties2) \
	F(vkCreateDevice) F(vkDestroyDevice) F(vkDestroyInstance) F(vkEnumerateDeviceExtensionProperties)  \
	F(vkEnumeratePhysicalDeviceGroups) F(vkEnumeratePhysicalDevices) F(vkGetDeviceProcAddr)  \
	F(vkGetPhysicalDeviceFormatProperties2) F(vkGetPhysicalDeviceImageFormatProperties)  \
	F(vkGetPhysicalDeviceImageFormatProperties2) F(vkGetPhysicalDeviceMemoryProperties)  \
	F(vkGetPhysicalDeviceMemoryProperties2)
#define DEVICE_ALL(F) \
	F(vkAllocateMemory) F(vkCreateBuffer) F(vkCreateImage) F(vkDestroyImage) F(vkFreeMemory)  \
	F(vkCreateShaderModule) F(vkDestroyShaderModule) F(vkCreateGraphicsPipelines)  \
	F(vkGetBufferMemoryRequirements) F(vkGetBufferMemoryRequirements2)  \
	F(vkGetDeviceBufferMemoryRequirements) F(vkGetDeviceImageMemoryRequirements)  \
	F(vkGetImageMemoryRequirements) F(vkGetImageMemoryRequirements2) F(vkGetImageSubresourceLayout)
#define ONE(name) PFN_##name name;
static struct { PHYS_ALL(ONE) } phys;
static struct { DEVICE_ALL(ONE) } device;
#define PHYS(name) phys.name
#define DEVICE(name) device.name
static pthread_mutex_t find_lock = PTHREAD_MUTEX_INITIALIZER;

static void find_phys(VkInstance i)
{
#define FIND(name) phys.name = (PFN_##name)driver(i, #name);
	pthread_mutex_lock(&find_lock);
	if (!phys.vkDestroyInstance) {
		PHYS_ALL(FIND)
	}
	pthread_mutex_unlock(&find_lock);
#undef FIND
}

static void find_device(VkDevice d)
{
#define FIND(name) device.name = (PFN_##name)phys.vkGetDeviceProcAddr(d, #name);
	pthread_mutex_lock(&find_lock);
	if (!device.vkFreeMemory) {
		DEVICE_ALL(FIND)
	}
	pthread_mutex_unlock(&find_lock);
#undef FIND
}

static void make_token(void);

/*
 * How long the rows of a linear picture are is the driver's choice, and Metal's
 * minimum is 16 bytes. Mesa's code for windows in Linux programs (wsi) lays its
 * own out in multiples of 256, and the driver cannot be told to use another
 * length than its own. So it is told that Metal wants 256: then both agree.
 * Without, OpenGL programs behind an X server came out sheared.
 */
enum { ROW = 256 };
static unsigned long (*metal_row)(id, SEL, unsigned long);

static unsigned long row_length(id device, SEL s, unsigned long format)
{
	unsigned long n = metal_row(device, s, format);

	return n > ROW ? n : ROW;
}

static void set_row_length(void)
{
	id (*metal)(void) = (id (*)(void))dlsym(RTLD_DEFAULT, "MTLCreateSystemDefaultDevice");
	id device = metal ? metal() : NULL;
	Method m = device ? class_getInstanceMethod(object_getClass(device),
						    sel_registerName("minimumLinearTextureAlignmentForPixelFormat:")) : NULL;

	if (m)
		metal_row = (unsigned long (*)(id, SEL, unsigned long))method_setImplementation(m, (IMP)row_length);
}

const char *vulkan_load(const char *path)
{
	void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);

	if (!h)
		return dlerror();
	driver = (PFN_vkGetInstanceProcAddr)dlsym(h, "vk_icdGetInstanceProcAddr");
	make_token();	/* not possible later, in the sandbox */
	set_row_length();
	return driver ? NULL : "not a Vulkan driver";
}

static void *find(const void *chain, VkStructureType t)
{
	for (VkBaseOutStructure *s = (VkBaseOutStructure *)chain; s; s = s->pNext)
		if (s->sType == t)
			return s;
	return NULL;
}

/* Take struct T out of the chain that starts in the struct at HEAD */
static void *cut(const void *head, VkStructureType t)
{
	for (VkBaseOutStructure *s = (VkBaseOutStructure *)head; s->pNext; s = s->pNext)
		if (s->pNext->sType == t) {
			VkBaseOutStructure *found = s->pNext;
			s->pNext = found->pNext;
			return found;
		}
	return NULL;
}

/* ---- instance ---- */

VkResult vkCreateInstance(const VkInstanceCreateInfo *c, const VkAllocationCallbacks *a, VkInstance *i)
{
	VkResult r = ((PFN_vkCreateInstance)driver(NULL, "vkCreateInstance"))(c, a, i);

	if (!r)
		find_phys(*i);
	return r;
}

VkResult vkEnumerateInstanceVersion(uint32_t *v)
{
	return ((PFN_vkEnumerateInstanceVersion)driver(NULL, "vkEnumerateInstanceVersion"))(v);
}

void vkDestroyInstance(VkInstance i, const VkAllocationCallbacks *a)
{
	PHYS(vkDestroyInstance)(i, a);
}

void vkGetPhysicalDeviceProperties(VkPhysicalDevice p, VkPhysicalDeviceProperties *o)
{
	PHYS(vkGetPhysicalDeviceProperties)(p, o);
}

void vkGetPhysicalDeviceProperties2(VkPhysicalDevice p, VkPhysicalDeviceProperties2 *o)
{
	PHYS(vkGetPhysicalDeviceProperties2)(p, o);
}

VkResult vkEnumeratePhysicalDevices(VkInstance i, uint32_t *n, VkPhysicalDevice *p)
{
	return PHYS(vkEnumeratePhysicalDevices)(i, n, p);
}

VkResult vkEnumeratePhysicalDeviceGroups(VkInstance i, uint32_t *n, VkPhysicalDeviceGroupProperties *p)
{
	return PHYS(vkEnumeratePhysicalDeviceGroups)(i, n, p);
}

#define PASS(name, params, args) void name params { PHYS(name) args; }
PASS(vkGetPhysicalDeviceFeatures, (VkPhysicalDevice p, VkPhysicalDeviceFeatures *o), (p, o))
PASS(vkGetPhysicalDeviceFeatures2, (VkPhysicalDevice p, VkPhysicalDeviceFeatures2 *o), (p, o))
PASS(vkGetPhysicalDeviceFormatProperties, (VkPhysicalDevice p, VkFormat f, VkFormatProperties *o), (p, f, o))
PASS(vkGetPhysicalDeviceQueueFamilyProperties, (VkPhysicalDevice p, uint32_t *n, VkQueueFamilyProperties *o), (p, n, o))
PASS(vkGetPhysicalDeviceQueueFamilyProperties2, (VkPhysicalDevice p, uint32_t *n, VkQueueFamilyProperties2 *o), (p, n, o))
PASS(vkGetPhysicalDeviceExternalFenceProperties,
     (VkPhysicalDevice p, const VkPhysicalDeviceExternalFenceInfo *i, VkExternalFenceProperties *o), (p, i, o))
PASS(vkGetPhysicalDeviceExternalSemaphoreProperties,
     (VkPhysicalDevice p, const VkPhysicalDeviceExternalSemaphoreInfo *i, VkExternalSemaphoreProperties *o), (p, i, o))
PASS(vkGetPhysicalDeviceSparseImageFormatProperties,
     (VkPhysicalDevice p, VkFormat f, VkImageType t, VkSampleCountFlagBits s, VkImageUsageFlags u, VkImageTiling g,
      uint32_t *n, VkSparseImageFormatProperties *o), (p, f, t, s, u, g, n, o))
PASS(vkGetPhysicalDeviceSparseImageFormatProperties2,
     (VkPhysicalDevice p, const VkPhysicalDeviceSparseImageFormatInfo2 *i, uint32_t *n, VkSparseImageFormatProperties2 *o),
     (p, i, n, o))

VkResult vkGetPhysicalDeviceImageFormatProperties(VkPhysicalDevice p, VkFormat f, VkImageType t, VkImageTiling g,
						  VkImageUsageFlags u, VkImageCreateFlags c, VkImageFormatProperties *o)
{
	return PHYS(vkGetPhysicalDeviceImageFormatProperties)(p, f, t, g, u, c, o);
}

/* ---- what we add ---- */

static const VkExtensionProperties ours[] = {
	{ VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_FD_SPEC_VERSION },
	{ VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_SPEC_VERSION },
	{ VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_SPEC_VERSION },
	{ VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME, VK_EXT_QUEUE_FAMILY_FOREIGN_SPEC_VERSION },
};
#define N_OURS (sizeof(ours) / sizeof(*ours))

static int is_ours(const char *name)
{
	for (size_t i = 0; i < N_OURS; i++)
		if (!strcmp(name, ours[i].extensionName))
			return 1;
	return 0;
}

VkResult vkEnumerateDeviceExtensionProperties(VkPhysicalDevice p, const char *layer, uint32_t *n, VkExtensionProperties *o)
{
	static _Thread_local VkExtensionProperties all[1024];
	uint32_t have = 1024 - N_OURS, k = 0;
	VkResult r = PHYS(vkEnumerateDeviceExtensionProperties)(p, layer, &have, all);

	if (r)
		return r;
	for (uint32_t i = 0; i < have; i++)
		if (!is_ours(all[i].extensionName))
			all[k++] = all[i];
	for (size_t i = 0; i < N_OURS; i++)
		all[k++] = ours[i];
	if (!o) {
		*n = k;
		return VK_SUCCESS;
	}
	r = *n < k ? VK_INCOMPLETE : VK_SUCCESS;
	if (*n > k)
		*n = k;
	memcpy(o, all, *n * sizeof(*o));
	return r;
}

VkResult vkCreateDevice(VkPhysicalDevice p, const VkDeviceCreateInfo *c, const VkAllocationCallbacks *a, VkDevice *d)
{
	VkDeviceCreateInfo mine = *c;
	const char **names = calloc(c->enabledExtensionCount + 1, sizeof(*names));
	uint32_t n = 0;

	if (!names)
		return VK_ERROR_OUT_OF_HOST_MEMORY;
	for (uint32_t i = 0; i < c->enabledExtensionCount; i++) {
		const char *e = c->ppEnabledExtensionNames[i];
		/* Venus does windows itself, but passes the second on */
		if (!is_ours(e) && strcmp(e, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME) &&
		    strcmp(e, "VK_KHR_incremental_present"))
			names[n++] = e;
	}
	names[n++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
	mine.enabledExtensionCount = n;
	mine.ppEnabledExtensionNames = names;
	VkResult r = PHYS(vkCreateDevice)(p, &mine, a, d);
	free(names);
	if (!r)
		find_device(*d);
	return r;
}

void vkDestroyDevice(VkDevice d, const VkAllocationCallbacks *a)
{
	PHYS(vkDestroyDevice)(d, a);
}

/* ---- memory ---- */

void vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice p, VkPhysicalDeviceMemoryProperties *o)
{
	VkPhysicalDeviceMemoryProperties real;

	PHYS(vkGetPhysicalDeviceMemoryProperties)(p, &real);
	memset(o, 0, sizeof(*o));
	o->memoryTypeCount = o->memoryHeapCount = 2;
	o->memoryHeaps[TYPE_OWN] = real.memoryHeaps[0];
	if (o->memoryHeaps[TYPE_OWN].size > gpu_own_limit())
		o->memoryHeaps[TYPE_OWN].size = gpu_own_limit();
	o->memoryHeaps[TYPE_SHARED] = (VkMemoryHeap){ gpu_memory_limit(), VK_MEMORY_HEAP_DEVICE_LOCAL_BIT };
	/* The one with fewer properties has to be first */
	o->memoryTypes[TYPE_OWN] = (VkMemoryType){ VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, TYPE_OWN };
	o->memoryTypes[TYPE_SHARED] = (VkMemoryType){ real.memoryTypes[0].propertyFlags, TYPE_SHARED };
}

void vkGetPhysicalDeviceMemoryProperties2(VkPhysicalDevice p, VkPhysicalDeviceMemoryProperties2 *o)
{
	VkPhysicalDeviceMemoryBudgetPropertiesEXT *b;

	PHYS(vkGetPhysicalDeviceMemoryProperties2)(p, o);
	vkGetPhysicalDeviceMemoryProperties(p, &o->memoryProperties);
	b = find(o->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT);
	if (b) {
		b->heapBudget[TYPE_OWN] = o->memoryProperties.memoryHeaps[TYPE_OWN].size;
		b->heapUsage[TYPE_OWN] = gpu_own_used();
		b->heapBudget[TYPE_SHARED] = o->memoryProperties.memoryHeaps[TYPE_SHARED].size;
		b->heapUsage[TYPE_SHARED] = gpu_memory_used();
	}
}

static uint32_t types(uint32_t bits)
{
	return bits & 1 ? 1u << TYPE_OWN | 1u << TYPE_SHARED : 0;
}

static struct known {			/* memory of the driver's on ours */
	VkDeviceMemory vk;
	struct gpu_memory *m;		/* or NULL: the driver's own */
	uint64_t size;
	struct known *next;
} *known;
static pthread_mutex_t known_lock = PTHREAD_MUTEX_INITIALIZER;

static VkResult allocate_own(VkDevice d, const VkMemoryAllocateInfo *i, const VkAllocationCallbacks *a, VkDeviceMemory *o)
{
	struct known *k = calloc(1, sizeof(*k));
	uint64_t size = i->allocationSize;
	VkResult r;

	if (!k || !gpu_own_more(size)) {
		free(k);
		return VK_ERROR_OUT_OF_DEVICE_MEMORY;
	}
	r = DEVICE(vkAllocateMemory)(d, i, a, o);
	pthread_mutex_lock(&known_lock);
	if (r) {
		gpu_own_less(size);
		free(k);
	} else {
		*k = (struct known){ *o, NULL, size, known };
		known = k;
	}
	pthread_mutex_unlock(&known_lock);
	return r;
}

static VkResult allocate(VkDevice d, const VkMemoryAllocateInfo *c, const VkAllocationCallbacks *a, VkDeviceMemory *o)
{
	VkMemoryAllocateInfo *i = (VkMemoryAllocateInfo *)c;
	VkExportMemoryAllocateInfo *e = cut(i, VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO);
	VkImportMemoryFdInfoKHR *fd = cut(i, VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR);
	int shared = i->memoryTypeIndex == TYPE_SHARED || (e && e->handleTypes & DMA_BUF);
	VkResult r;

	struct gpu_memory *m = NULL;

	i->memoryTypeIndex = 0;
	if (fd) {	/* another's picture: the memory of a resource */
		close(fd->fd);
		m = gpu_memory_of(gpu_importing);
		if (!m || i->allocationSize > m->size) {
			gpu_memory_free(m);
			return VK_ERROR_INVALID_EXTERNAL_HANDLE;
		}
	} else if (shared) {
		m = gpu_memory_new(i->allocationSize, 0);
	} else {
		return allocate_own(d, i, a, o);
	}

	struct known *k = calloc(1, sizeof(*k));
	if (!m || !k) {
		/* Too late to say so: Venus has told the program that it has
		 * the memory. The driver's own keeps the GPU's commands right
		 * until the program finds that it cannot map it. */
		free(k);
		gpu_memory_free(m);
		return allocate_own(d, i, a, o);
	}
	cut(i, VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO);
	VkImportMemoryHostPointerInfoEXT host = {
		VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, i->pNext, HOST, m->at,
	};
	i->pNext = &host;
	i->allocationSize = m->size;
	r = DEVICE(vkAllocateMemory)(d, i, a, o);
	i->pNext = host.pNext;
	if (r) {
		free(k);
		gpu_memory_free(m);
		return r;
	}
	pthread_mutex_lock(&known_lock);
	*k = (struct known){ *o, m, 0, known };
	known = k;
	pthread_mutex_unlock(&known_lock);
	return VK_SUCCESS;
}

static struct gpu_memory *memory_of(VkDeviceMemory vk, int forget)
{
	struct gpu_memory *m = NULL;

	pthread_mutex_lock(&known_lock);
	for (struct known **p = &known, *k; (k = *p); p = &k->next)
		if (k->vk == vk) {
			m = k->m;
			if (forget) {
				*p = k->next;
				gpu_own_less(k->size);
				free(k);
			}
			break;
		}
	pthread_mutex_unlock(&known_lock);
	return m;
}

static void release(VkDevice d, VkDeviceMemory vk, const VkAllocationCallbacks *a)
{
	struct gpu_memory *m = memory_of(vk, 1);

	DEVICE(vkFreeMemory)(d, vk, a);
	gpu_memory_free(m);
}

/* The renderer looks at the size of what it gets. The descriptor that goes to
 * the machine is gpu_exported. */
static int token = -1;
static void make_token(void)
{
	char name[] = "/tmp/lxrender.XXXXXX";

	token = mkstemp(name);
	unlink(name);
	if (ftruncate(token, 1ll << 40))	/* takes no room */
		perror("lxrender: ftruncate");
}

int gpu_token(void)
{
	return fcntl(token, F_DUPFD_CLOEXEC, 3);
}

static VkResult get_fd(VkDevice d, const VkMemoryGetFdInfoKHR *i, int *fd)
{
	(void)d;
	gpu_exported = memory_of(i->memory, 0);
	if (!gpu_exported)
		return VK_ERROR_OUT_OF_HOST_MEMORY;
	*fd = gpu_token();
	return *fd < 0 ? VK_ERROR_TOO_MANY_OBJECTS : VK_SUCCESS;
}

static VkResult fd_properties(VkDevice d, VkExternalMemoryHandleTypeFlagBits t, int fd, VkMemoryFdPropertiesKHR *o)
{
	(void)d, (void)t, (void)fd;
	o->memoryTypeBits = types(1);
	return VK_SUCCESS;
}

static void buffer_needs(VkDevice d, VkBuffer b, VkMemoryRequirements *o)
{
	DEVICE(vkGetBufferMemoryRequirements)(d, b, o);
	o->memoryTypeBits = types(o->memoryTypeBits);
}

static void image_needs(VkDevice d, VkImage b, VkMemoryRequirements *o)
{
	DEVICE(vkGetImageMemoryRequirements)(d, b, o);
	o->memoryTypeBits = types(o->memoryTypeBits);
}

static void buffer_needs2(VkDevice d, const VkBufferMemoryRequirementsInfo2 *i, VkMemoryRequirements2 *o)
{
	DEVICE(vkGetBufferMemoryRequirements2)(d, i, o);
	o->memoryRequirements.memoryTypeBits = types(o->memoryRequirements.memoryTypeBits);
}

static void image_needs2(VkDevice d, const VkImageMemoryRequirementsInfo2 *i, VkMemoryRequirements2 *o)
{
	DEVICE(vkGetImageMemoryRequirements2)(d, i, o);
	o->memoryRequirements.memoryTypeBits = types(o->memoryRequirements.memoryTypeBits);
}

/* ---- pictures and buffers that go to others ---- */

static void to_host(VkExternalMemoryHandleTypeFlags *t)
{
	*t = *t & DMA_BUF ? HOST : 0;
}

static void change_image(VkImageCreateInfo *i)
{
	VkExternalMemoryImageCreateInfo *e = find(i->pNext, VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO);

	if (e)
		to_host(&e->handleTypes);
	cut(i, VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT);
	cut(i, VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT);
	if (i->tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT)
		i->tiling = VK_IMAGE_TILING_LINEAR;
	/* For input attachments the driver makes an array texture, and Metal
	 * ends us for one that is linear. Zink asks for it, but needs it only
	 * for programs that read in a shader what is in the window already. */
	if (i->tiling == VK_IMAGE_TILING_LINEAR)
		i->usage &= ~(VkImageUsageFlags)VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
	/* Vulkan has no picture without a size, and Metal ends us for one. Mesa
	 * asks for it anyway for a window of no height, as wined3d's hidden one:
	 * it gets one row, which nobody sees. */
	if (!i->extent.width)
		i->extent.width = 1;
	if (!i->extent.height)
		i->extent.height = 1;
}

static VkResult create_image(VkDevice d, const VkImageCreateInfo *i, const VkAllocationCallbacks *a, VkImage *o)
{
	const VkImageDrmFormatModifierExplicitCreateInfoEXT *x =
		find(i->pNext, VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT);
	VkSubresourceLayout want = { 0 }, has;
	VkResult r;

	if (x && x->drmFormatModifierPlaneCount && x->pPlaneLayouts)
		want = x->pPlaneLayouts[0];
	change_image((VkImageCreateInfo *)i);
	r = DEVICE(vkCreateImage)(d, i, a, o);
	if (r || !want.rowPitch)
		return r;
	/* Another program's picture: no picture is better than a wrong one */
	DEVICE(vkGetImageSubresourceLayout)(d, *o, &(VkImageSubresource){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0 }, &has);
	if (has.rowPitch == want.rowPitch && has.offset == want.offset)
		return VK_SUCCESS;
	fprintf(stderr, "lxrender: a picture of %ux%u has rows of %llu bytes from %llu, and here it would be %llu from %llu\n",
		i->extent.width, i->extent.height, want.rowPitch, want.offset, has.rowPitch, has.offset);
	DEVICE(vkDestroyImage)(d, *o, a);
	*o = VK_NULL_HANDLE;
	return VK_ERROR_INVALID_DRM_FORMAT_MODIFIER_PLANE_LAYOUT_EXT;
}

static void change_buffer(VkBufferCreateInfo *i)
{
	VkExternalMemoryBufferCreateInfo *e = find(i->pNext, VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO);

	if (e)
		to_host(&e->handleTypes);
}

static VkResult create_buffer(VkDevice d, const VkBufferCreateInfo *i, const VkAllocationCallbacks *a, VkBuffer *o)
{
	change_buffer((VkBufferCreateInfo *)i);
	return DEVICE(vkCreateBuffer)(d, i, a, o);
}

static void image_needs3(VkDevice d, const VkDeviceImageMemoryRequirements *i, VkMemoryRequirements2 *o)
{
	change_image((VkImageCreateInfo *)i->pCreateInfo);
	DEVICE(vkGetDeviceImageMemoryRequirements)(d, i, o);
	o->memoryRequirements.memoryTypeBits = types(o->memoryRequirements.memoryTypeBits);
}

static void buffer_needs3(VkDevice d, const VkDeviceBufferMemoryRequirements *i, VkMemoryRequirements2 *o)
{
	change_buffer((VkBufferCreateInfo *)i->pCreateInfo);
	DEVICE(vkGetDeviceBufferMemoryRequirements)(d, i, o);
	o->memoryRequirements.memoryTypeBits = types(o->memoryRequirements.memoryTypeBits);
}

static VkResult modifier_of(VkDevice d, VkImage i, VkImageDrmFormatModifierPropertiesEXT *o)
{
	(void)d, (void)i;
	o->drmFormatModifier = 0;	/* linear */
	return VK_SUCCESS;
}

static void layout(VkDevice d, VkImage i, const VkImageSubresource *s, VkSubresourceLayout *o)
{
	VkImageSubresource mine = *s;

	if (mine.aspectMask == VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT)
		mine.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	DEVICE(vkGetImageSubresourceLayout)(d, i, &mine, o);
}

/* The driver does not offer to draw to linear pictures, but does it, and
 * Apple's GPUs can, for the formats that a window may have */
static int draws_linear(VkFormat f)
{
	return f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_B8G8R8A8_SRGB ||
	       f == VK_FORMAT_R8G8B8A8_UNORM || f == VK_FORMAT_R8G8B8A8_SRGB ||
	       f == VK_FORMAT_A2R10G10B10_UNORM_PACK32 || f == VK_FORMAT_A2B10G10R10_UNORM_PACK32;
}

void vkGetPhysicalDeviceFormatProperties2(VkPhysicalDevice p, VkFormat f, VkFormatProperties2 *o)
{
	VkDrmFormatModifierPropertiesListEXT *l = find(o->pNext, VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT);
	VkDrmFormatModifierPropertiesList2EXT *l2 = find(o->pNext, VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_2_EXT);
	const VkFormatFeatureFlags draw = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;

	PHYS(vkGetPhysicalDeviceFormatProperties2)(p, f, o);
	VkFormatFeatureFlags features = o->formatProperties.linearTilingFeatures;
	if (features && draws_linear(f))
		features |= draw;
	if (l) {
		uint32_t room = l->pDrmFormatModifierProperties ? l->drmFormatModifierCount : 1;
		l->drmFormatModifierCount = features && room ? 1 : 0;
		if (l->pDrmFormatModifierProperties && l->drmFormatModifierCount)
			l->pDrmFormatModifierProperties[0] = (VkDrmFormatModifierPropertiesEXT){ 0, 1, features };
	}
	if (l2) {
		uint32_t room = l2->pDrmFormatModifierProperties ? l2->drmFormatModifierCount : 1;
		l2->drmFormatModifierCount = features && room ? 1 : 0;
		if (l2->pDrmFormatModifierProperties && l2->drmFormatModifierCount)
			l2->pDrmFormatModifierProperties[0] = (VkDrmFormatModifierProperties2EXT){ 0, 1, features };
	}
}

static const VkExternalMemoryProperties shareable = {
	VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT | VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT, DMA_BUF, DMA_BUF,
};

VkResult vkGetPhysicalDeviceImageFormatProperties2(VkPhysicalDevice p, const VkPhysicalDeviceImageFormatInfo2 *c,
						   VkImageFormatProperties2 *o)
{
	VkPhysicalDeviceImageFormatInfo2 *i = (VkPhysicalDeviceImageFormatInfo2 *)c;
	VkPhysicalDeviceExternalImageFormatInfo *e = find(i->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO);
	VkPhysicalDeviceImageDrmFormatModifierInfoEXT *m =
		cut(i, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT);
	VkExternalImageFormatProperties *eo = find(o->pNext, VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES);
	VkResult r;

	if (m && m->drmFormatModifier)
		return VK_ERROR_FORMAT_NOT_SUPPORTED;
	if (i->tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT) {
		i->tiling = VK_IMAGE_TILING_LINEAR;
		if (draws_linear(i->format))
			i->usage &= ~(VkImageUsageFlags)(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT);
	}
	if (!e || !e->handleType)
		return PHYS(vkGetPhysicalDeviceImageFormatProperties2)(p, i, o);
	/* Only a linear picture can be understood by others */
	if (e->handleType != DMA_BUF || i->tiling != VK_IMAGE_TILING_LINEAR)
		return VK_ERROR_FORMAT_NOT_SUPPORTED;
	cut(i, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO);
	r = PHYS(vkGetPhysicalDeviceImageFormatProperties2)(p, i, o);
	if (!r && eo)
		eo->externalMemoryProperties = shareable;
	return r;
}

void vkGetPhysicalDeviceExternalBufferProperties(VkPhysicalDevice p, const VkPhysicalDeviceExternalBufferInfo *i,
						 VkExternalBufferProperties *o)
{
	(void)p;
	o->externalMemoryProperties = i->handleType == DMA_BUF ? shareable : (VkExternalMemoryProperties){ 0 };
}

/* ---- shaders ---- */

/* The code of those that may have to be changed for a pipeline (spirv.c) */
struct shader {
	VkShaderModule m;
	size_t n;
	struct shader *next;
	uint32_t w[];
};
static struct shader *shaders;
static pthread_mutex_t shader_lock = PTHREAD_MUTEX_INITIALIZER;

static VkResult create_shader(VkDevice d, const VkShaderModuleCreateInfo *c, const VkAllocationCallbacks *a, VkShaderModule *m)
{
	VkResult r = DEVICE(vkCreateShaderModule)(d, c, a, m);
	struct shader *s;

	if (r || !spirv_casts(c->pCode, c->codeSize / 4) || !(s = malloc(sizeof(*s) + c->codeSize)))
		return r;
	s->m = *m;
	s->n = c->codeSize / 4;
	memcpy(s->w, c->pCode, s->n * 4);
	pthread_mutex_lock(&shader_lock);
	s->next = shaders;
	shaders = s;
	pthread_mutex_unlock(&shader_lock);
	return r;
}

static void destroy_shader(VkDevice d, VkShaderModule m, const VkAllocationCallbacks *a)
{
	pthread_mutex_lock(&shader_lock);
	for (struct shader **p = &shaders, *s; m && (s = *p); p = &s->next)
		if (s->m == m) {
			*p = s->next;
			free(s);
			break;
		}
	pthread_mutex_unlock(&shader_lock);
	DEVICE(vkDestroyShaderModule)(d, m, a);
}

static char integers(VkFormat f)
{
	switch (f) {
#define F(bits) case VK_FORMAT_##bits##_SINT: return 'i'; case VK_FORMAT_##bits##_UINT: return 'u';
	F(R8) F(R8G8) F(R8G8B8A8) F(B8G8R8A8)
	F(R16) F(R16G16) F(R16G16B16A16) F(R32) F(R32G32) F(R32G32B32A32)
#undef F
	case VK_FORMAT_A8B8G8R8_SINT_PACK32: case VK_FORMAT_A2B10G10R10_SINT_PACK32: return 'i';
	case VK_FORMAT_A8B8G8R8_UINT_PACK32: case VK_FORMAT_A2B10G10R10_UINT_PACK32: case VK_FORMAT_A2R10G10B10_UINT_PACK32: return 'u';
	default: return 0;
	}
}

static VkResult create_pipelines(VkDevice d, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo *c,
				 const VkAllocationCallbacks *a, VkPipeline *out)
{
	VkShaderModule *mine = calloc(n ? n : 1, sizeof(*mine));

	for (uint32_t i = 0; mine && i < n; i++) {
		const VkPipelineRenderingCreateInfo *f = find(c[i].pNext, VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
		char kind[8] = { 0 };
		int any = 0;

		for (uint32_t k = 0; f && !c[i].renderPass && f->pColorAttachmentFormats && k < f->colorAttachmentCount && k < 8; k++)
			any |= kind[k] = integers(f->pColorAttachmentFormats[k]);
		for (uint32_t k = 0; any && c[i].pStages && k < c[i].stageCount; k++) {
			VkPipelineShaderStageCreateInfo *s = (VkPipelineShaderStageCreateInfo *)&c[i].pStages[k];
			uint32_t *w = NULL;
			size_t words = 0;

			if (s->stage != VK_SHADER_STAGE_FRAGMENT_BIT || !s->module || mine[i])
				continue;
			pthread_mutex_lock(&shader_lock);
			for (struct shader *h = shaders; h; h = h->next)
				if (h->m == s->module) {
					words = h->n;
					w = spirv_integers(h->w, &words, kind);
					break;
				}
			pthread_mutex_unlock(&shader_lock);
			if (w && !DEVICE(vkCreateShaderModule)(d, &(VkShaderModuleCreateInfo){
					VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, words * 4, w }, NULL, &mine[i]))
				s->module = mine[i];
			free(w);
		}
	}
	VkResult r = DEVICE(vkCreateGraphicsPipelines)(d, cache, n, c, a, out);
	for (uint32_t i = 0; mine && i < n; i++)
		if (mine[i])
			DEVICE(vkDestroyShaderModule)(d, mine[i], NULL);
	free(mine);
	return r;
}

/* ---- which of the two ---- */

#define MINE(name, f) if (!strcmp(n, #name)) return (PFN_vkVoidFunction)f
PFN_vkVoidFunction vkGetDeviceProcAddr(VkDevice d, const char *n)
{
	MINE(vkAllocateMemory, allocate);
	MINE(vkFreeMemory, release);
	MINE(vkGetMemoryFdKHR, get_fd);
	MINE(vkGetMemoryFdPropertiesKHR, fd_properties);
	MINE(vkCreateImage, create_image);
	MINE(vkCreateBuffer, create_buffer);
	MINE(vkCreateShaderModule, create_shader);
	MINE(vkDestroyShaderModule, destroy_shader);
	MINE(vkCreateGraphicsPipelines, create_pipelines);
	MINE(vkGetImageDrmFormatModifierPropertiesEXT, modifier_of);
	MINE(vkGetImageSubresourceLayout, layout);
	MINE(vkGetBufferMemoryRequirements, buffer_needs);
	MINE(vkGetImageMemoryRequirements, image_needs);
	MINE(vkGetBufferMemoryRequirements2, buffer_needs2);
	MINE(vkGetBufferMemoryRequirements2KHR, buffer_needs2);
	MINE(vkGetImageMemoryRequirements2, image_needs2);
	MINE(vkGetImageMemoryRequirements2KHR, image_needs2);
	MINE(vkGetDeviceBufferMemoryRequirements, buffer_needs3);
	MINE(vkGetDeviceBufferMemoryRequirementsKHR, buffer_needs3);
	MINE(vkGetDeviceImageMemoryRequirements, image_needs3);
	MINE(vkGetDeviceImageMemoryRequirementsKHR, image_needs3);
	return PHYS(vkGetDeviceProcAddr)(d, n);
}

PFN_vkVoidFunction vkGetInstanceProcAddr(VkInstance i, const char *n)
{
	MINE(vkCreateDevice, vkCreateDevice);
	MINE(vkGetDeviceProcAddr, vkGetDeviceProcAddr);
	MINE(vkEnumerateDeviceExtensionProperties, vkEnumerateDeviceExtensionProperties);
	MINE(vkGetPhysicalDeviceMemoryProperties, vkGetPhysicalDeviceMemoryProperties);
	MINE(vkGetPhysicalDeviceMemoryProperties2, vkGetPhysicalDeviceMemoryProperties2);
	MINE(vkGetPhysicalDeviceFormatProperties2, vkGetPhysicalDeviceFormatProperties2);
	MINE(vkGetPhysicalDeviceImageFormatProperties2, vkGetPhysicalDeviceImageFormatProperties2);
	MINE(vkGetPhysicalDeviceExternalBufferProperties, vkGetPhysicalDeviceExternalBufferProperties);
	return driver(i, n);
}
