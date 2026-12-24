# Part of virglrenderer, for linoxs-gpu

From virglrenderer 1.1.0 (https://gitlab.freedesktop.org/virgl/virglrenderer),
MIT licence: `COPYING`, and the notices in the files. Only what its Vulkan part
("Venus") needs is here. The headers in `include/vk_video` are Khronos's, under
Apache-2.0, as each says.

Changed by us: `src/venus/vkr_context.c` only, at the places marked `linoxs`:
memory that a program sees is the machine's own (decision 0014). What the rest
expects of the parts left out is in `gpu/` (`config.h`, `vulkan.c`, `main.c`).
