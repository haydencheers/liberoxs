/*
 * PROJECT:     liberoxs (LiberNT's kernel in a macOS process)
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     \\.\LxGpu, the way to the Mac's GPU (docs/gpu.md): what the Vulkan
 *              driver (gpu/venus), the kernel's device (ntos/io/liberoxs/lxgpu.c)
 *              and the host (host/kgpu.c) say to each other
 */
#pragma once

/* One handle is one context: a renderer process of its own on the Mac. All
 * numbers have the same size for 32-bit programs. */
#define LXGPU_IOCTL(n) ((0x22 << 16) | ((0x900 + (n)) << 2))
#define LXGPU_INIT LXGPU_IOCTL(0)       /* out: struct lxgpu_init. Waits for the renderer */
#define LXGPU_SUBMIT LXGPU_IOCTL(1)     /* in: struct lxgpu_submit, then the commands */
#define LXGPU_CREATE LXGPU_IOCTL(2)     /* in: struct lxgpu_create, out: struct lxgpu_created */
#define LXGPU_UNREF LXGPU_IOCTL(3)      /* in: the resource's number (32 bits); its memory is unmapped */
#define LXGPU_WAIT LXGPU_IOCTL(4)       /* in: struct lxgpu_wait */
#define LXGPU_WAKE LXGPU_IOCTL(5)       /* the program itself changed what its other threads wait for */

#define LXGPU_RINGS 64
#define LXGPU_CAPSET 256

/* a page that the host writes and the program can only read */
struct lxgpu_status
{
    volatile unsigned int count;        /* goes up after each change below */
    volatile unsigned int dead;         /* the renderer has ended */
    volatile unsigned int waiting;      /* the kernel's: threads in LXGPU_WAIT */
    volatile unsigned int reserved;
    volatile unsigned long long retired[LXGPU_RINGS];   /* the last finished fence on each ring */
};

struct lxgpu_init
{
    unsigned int capset_size, reserved;
    unsigned long long status;          /* the address of struct lxgpu_status */
    unsigned char capset[LXGPU_CAPSET]; /* struct virgl_renderer_capset_venus */
};

struct lxgpu_submit
{
    unsigned int ring, reserved;
    unsigned long long fence;           /* 0: none; else larger than the last on this ring */
};

struct lxgpu_create
{
    unsigned long long blob, size;      /* blob: the VkDeviceMemory's number, 0: plain shared memory */
    unsigned int flags, map;            /* flags: VIRTGPU_BLOB_FLAG_USE_*; map: 1 for an address */
};

struct lxgpu_created
{
    unsigned int resource, reserved;
    unsigned long long address;
};

struct lxgpu_wait
{
    unsigned int seen, reserved;        /* returns at once if count is not this */
    long long timeout;                  /* 100 ns; negative: for ever */
};

/* The kernel to the host: `brk #0x5ed0`, x0 = one of these, x1.. = its arguments; the result is in x0 */
enum
{
    LXGPU_HOST_OPEN,            /* pid: a new context's number, or 0 */
    LXGPU_HOST_CLOSE,           /* context */
    LXGPU_HOST_STATUS,          /* context: the physical address of its struct lxgpu_status */
    LXGPU_HOST_CAPSET,          /* context, buffer, size: bytes, 0: not there yet, -1: there is no renderer */
    LXGPU_HOST_SUBMIT,          /* context, commands, bytes, ring, fence: 0, or -1 */
    LXGPU_HOST_CREATE,          /* context, resource, blob, size, flags: 0, or -1 */
    LXGPU_HOST_CREATED,         /* context, resource: its physical address, 0: not yet, -1: it failed */
    LXGPU_HOST_UNREF,           /* context, resource */
    LXGPU_HOST_BUMP,            /* context: count goes up */
    LXGPU_HOST_CHANGED          /* the next context that somebody waits for and that has changed, or 0 */
};
#define LXGPU_LINE 51           /* the interrupt: ask LXGPU_HOST_CHANGED */
#define LXGPU_CONTEXTS 256
