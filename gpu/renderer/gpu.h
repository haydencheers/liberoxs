// SPDX-License-Identifier: GPL-3.0-or-later
// From linoxs (gpu/gpu.h), whose owner allows its use here under this licence (24 Dec 2026).
/*
 * lxrender (docs/gpu.md), and what it and the host (host/kgpu.c) say to each other:
 * main.c is a renderer, one for each program's context, with vulkan.c and virglrenderer/
 */
#ifndef LIBEROXS_GPU_H
#define LIBEROXS_GPU_H

#include <stddef.h>
#include <stdint.h>

/* ---- kgpu.c to and from a renderer, over a socket ---- */

struct msg {
	uint32_t type, id;
	uint64_t a, b, c;
	uint64_t len;		/* bytes that follow */
};

enum {
	/* To the renderer */
	R_START = 1,	/* id: its place in FD_USAGE; payload: the program's name */
	R_SUBMIT,	/* payload: Venus commands */
	R_FENCE,	/* id: ring, a: number. R_RETIRE when the GPU is there */
	R_CREATE,	/* id: resource; a: blob id, b: size, c: flags. Back: R_CREATED */
	R_IMPORT,	/* id: resource of another renderer's; a: place, b: size,
			 * c: 1 if it was made without a VkDeviceMemory */
	R_UNREF,	/* id: resource */
	R_PLACE,	/* the answer to R_ALLOC; a: place, or NOWHERE */

	/* From the renderer */
	R_CREATED,	/* a: place, or NOWHERE; b: map_info */
	R_RETIRE,	/* a: number */
	R_ALLOC,	/* a: size; b: 1 for commands. Back: R_PLACE */
	R_FREE,		/* a: place, that it no longer uses */
	R_HELLO,	/* the first, when it can draw; payload: the capset */
};

#define NOWHERE UINT64_MAX	/* else a place is an offset in the window */

/* The renderer's descriptors, and what its command line has */
enum { FD_DEVICE = 3, FD_MEMORY = 4, FD_USAGE = 5 };
enum { MAX_CONTEXTS = 1024 };	/* FD_USAGE: a uint64_t for each, bytes of its own */


/* ---- in a renderer ---- */

/* Memory that the GPU and programs in the machine share: a piece of the window */
struct gpu_memory {
	uint8_t *at;
	size_t size;
	uint64_t place;
	int refs;
	struct gpu_memory *next;
};

/* Waits for kgpu.c; or NULL. COMMANDS: not for pictures and the like, which
 * are to leave some room */
struct gpu_memory *gpu_memory_new(uint64_t size, int commands);
struct gpu_memory *gpu_memory_ref(struct gpu_memory *m);
void gpu_memory_free(struct gpu_memory *m);
struct gpu_memory *gpu_memory_at(const void *at);
struct gpu_memory *gpu_memory_of(uint32_t resource);	/* a new reference */
uint64_t gpu_memory_limit(void);
uint64_t gpu_memory_used(void);

/* Memory that only the GPU uses: count SIZE more bytes, if all renderers
 * together may have them; and back */
int gpu_own_more(uint64_t size);
void gpu_own_less(uint64_t size);
uint64_t gpu_own_limit(void);
uint64_t gpu_own_used(void);

/* Set by what makes a "blob", for the thread that asked: its descriptor
 * stands for this */
extern _Thread_local struct gpu_memory *gpu_exported;
/* Set by vkr_device_memory.c before vkAllocateMemory with a descriptor to
 * import: the resource that it stands for */
extern _Thread_local uint32_t gpu_importing;

/* A descriptor to give and take where Linux has a dma-buf: it stands for
 * memory, and has none */
int gpu_token(void);

/* The Mac's Vulkan driver; NULL, or what is wrong */
const char *vulkan_load(const char *path);


/* ---- spirv.c ---- */

int spirv_casts(const uint32_t *words, size_t n);
uint32_t *spirv_integers(const uint32_t *words, size_t *n, const char kind[8]);

#endif
