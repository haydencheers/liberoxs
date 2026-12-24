/* SPDX-License-Identifier: MIT */
/* For virglrenderer/, in place of what its meson.build finds out */
#pragma once
#define _GNU_SOURCE 1
#define _DARWIN_C_SOURCE 1
#define VERSION "1.1.0"
#define VIRGL_RENDERER_UNSTABLE_APIS 1
#define HAVE_DLFCN_H 1
#define HAVE_PTHREAD 1
#define HAVE_SYS_SELECT_H 1
#define HAVE_SYS_UIO_H 1
#define HAVE_TIMESPEC_GET 1
#define HAVE___BUILTIN_BSWAP32 1
#define HAVE___BUILTIN_BSWAP64 1
#define HAVE___BUILTIN_CLZ 1
#define HAVE___BUILTIN_CLZLL 1
#define HAVE___BUILTIN_EXPECT 1
#define HAVE___BUILTIN_FFS 1
#define HAVE___BUILTIN_FFSLL 1
#define HAVE___BUILTIN_POPCOUNT 1
#define HAVE___BUILTIN_POPCOUNTLL 1
#define HAVE___BUILTIN_TYPES_COMPATIBLE_P 1
#define HAVE___BUILTIN_UNREACHABLE 1
#define HAVE_FUNC_ATTRIBUTE_CONST 1
#define HAVE_FUNC_ATTRIBUTE_FORMAT 1
#define HAVE_FUNC_ATTRIBUTE_MALLOC 1
#define HAVE_FUNC_ATTRIBUTE_NORETURN 1
#define HAVE_FUNC_ATTRIBUTE_PACKED 1
#define HAVE_FUNC_ATTRIBUTE_PURE 1
#define HAVE_FUNC_ATTRIBUTE_UNUSED 1
#define HAVE_FUNC_ATTRIBUTE_WEAK 1
#define UTIL_ARCH_LITTLE_ENDIAN 1
#define UTIL_ARCH_BIG_ENDIAN 0
#define PIPE_ARCH_AARCH64 1
#define ENABLE_VENUS 1
#define ENABLE_RENDER_SERVER_WORKER_THREAD 1
/* macOS has no clock_nanosleep; the only use is a relative one */
#include <time.h>
#define clock_nanosleep(clock, flags, want, left) nanosleep(want, left)
