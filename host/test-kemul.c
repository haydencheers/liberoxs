// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: check kemul (the host's one-access-at-a-time loads and stores)
// against the CPU. Each case runs once on ordinary memory and once on a
// region that faults, where kemul does the accesses into a second buffer;
// the memory and the registers each case returns must match. Then a copy of the case
// runs four times with kfast: by hand, with its stubs made, and through them.
//   cc -O1 -o build/test-kemul host/test-kemul.c host/kemul.c host/kfast.c host/kfast_asm.S && build/test-kemul
#include "kemul.h"
#include "kfast.h"
#include <libkern/OSCacheControl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ucontext.h>

#define SZ 0x4000
static uint8_t *trap;		/* PROT_NONE: every access faults */
static uint8_t backing[SZ] __attribute__((aligned(SZ)));

static uint8_t *xlate(uint64_t va, int write)
{
	(void)write;
	if (va < (uint64_t)trap || va >= (uint64_t)trap + SZ) return NULL;
	return backing + (va - (uint64_t)trap);
}
static int fast;
static uint8_t *xlate_fill(uint64_t va, int write)
{
	uint8_t *p = xlate(va, write);
	if (p) kfast_fill(va, p, write);
	return p;
}

static void on_segv(int sig, siginfo_t *si, void *ctx)
{
	(void)sig;
	ucontext_t *uc = ctx;
	kfast_undo(&uc->uc_mcontext->__ss, 1);	/* in a stub: as at its own place */
	uint64_t pc = uc->uc_mcontext->__ss.__pc;
	if (kfast_in(pc)) { fprintf(stderr, "a fault inside a stub, at its word %llu\n", (pc & 0x3FFF) % 192 / 4); exit(2); }
	if (pc >= (uint64_t)kfast_copy_forward && pc < (uint64_t)kfast_copy_end) {	/* one of the copies, from its start again: its page into the table */
		uint64_t va = (uint64_t)si->si_addr & ~4095ULL;
		uint8_t *p = xlate(va, 1);
		if (!p) { fprintf(stderr, "a copy outside the buffer\n"); exit(2); }
		kfast_fill(va, p, 0); kfast_fill(va, p, 1);
		return;
	}
	uint32_t insn = kfast_original(pc, *(uint32_t *)pc);
	kemul_insn = insn != *(uint32_t *)pc ? insn : 0;
	int ok = kemul_access(ctx, fast ? xlate_fill : xlate);
	if (ok && fast) kfast_note(pc, insn);
	if (!ok) {
		fprintf(stderr, "kemul refused 0x%08x\n", *(uint32_t *)uc->uc_mcontext->__ss.__pc);
		exit(2);
	}
}

/* kcpu.c and kmem.c, as far as they are needed here: one processor */
kcpu kcpus[KCPUS];
int kcpu_count = 1;
void kcpu_settle(unsigned mask) { (void)mask; }
int km_rw(uint64_t va, void *buf, uint64_t n, int write) { if (write) memcpy((void *)va, buf, n); else memcpy(buf, (void *)va, n); return 1; }

typedef struct { uint64_t r[8]; uint8_t v[32]; } out_t;
typedef void case_fn(uint8_t *p, out_t *o);

#define CASE(name, body, ...) \
	static void name(uint8_t *p, out_t *o) { \
		uint64_t a = 0, b = 0, c = 0, d = 0; uint8_t *q = p; \
		__asm__ volatile(body : "+r"(a), "+r"(b), "+r"(c), "+r"(d), "+r"(q) : "r"(o) : "memory" __VA_ARGS__); \
		o->r[0] = a; o->r[1] = b; o->r[2] = c; o->r[3] = d; o->r[4] = (uint64_t)(q - p); }

/* %0..%3 scratch (a..d), %4 the pointer (may be written back), %5 the out block */
CASE(t_str_x, "mov %0, #0x1234\n movk %0, #0xabcd, lsl #48\n str %0, [%4, #8]\n ldr %1, [%4, #8]")
CASE(t_str_w, "mov %w0, #0x5678\n str %w0, [%4, #12]\n ldr %w1, [%4, #12]")
CASE(t_strh_b, "mov %w0, #0xfedc\n strh %w0, [%4, #2]\n strb %w0, [%4, #7]\n ldrh %w1, [%4, #2]\n ldrb %w2, [%4, #7]")
CASE(t_signed, "mov %w0, #0x80\n strb %w0, [%4]\n mov %w0, #0x8001\n strh %w0, [%4, #2]\n mov %w0, #0x80000000\n str %w0, [%4, #4]\n"
	       " ldrsb %1, [%4]\n ldrsh %w2, [%4, #2]\n ldrsw %3, [%4, #4]")
CASE(t_pre_post, "mov %0, #7\n str %0, [%4, #16]!\n str %0, [%4], #8\n ldr %1, [%4, #-8]!\n ldr %2, [%4], #-8")
CASE(t_unscaled, "mov %0, #99\n stur %0, [%4, #3]\n ldur %1, [%4, #3]\n sturh %w0, [%4, #-0]\n ldurb %w2, [%4, #0]")
CASE(t_regoff, "mov %0, #3\n mov %1, #0x55\n str %1, [%4, %0, lsl #3]\n ldr %2, [%4, #24]\n mov %w0, #4\n ldr %w3, [%4, %w0, uxtw #0]\n"
	       " mov %0, #-8\n add %4, %4, #32\n ldr %1, [%4, %0]\n sub %4, %4, #32")
CASE(t_sxtw, "mov %w0, #-2\n add %4, %4, #64\n mov %1, #0x77\n str %1, [%4, %w0, sxtw #3]\n ldr %2, [%4, %w0, sxtw #3]\n sub %4, %4, #64")
CASE(t_pair, "mov %0, #1\n mov %1, #2\n stp %0, %1, [%4, #32]\n ldp %2, %3, [%4, #32]\n stp %w1, %w0, [%4, #48]!\n ldp %w0, %w1, [%4], #-48")
CASE(t_ldpsw, "mov %w0, #-5\n mov %w1, #6\n stp %w0, %w1, [%4]\n ldpsw %2, %3, [%4]")
CASE(t_simd, "mov %0, #0x1111\n fmov d0, %0\n mov v0.d[1], %0\n str q0, [%4, #64]\n ldr q1, [%4, #64]\n str d1, [%4, #96]\n str s1, [%4, #104]\n"
	     " ldr s2, [%4, #96]\n fmov %w1, s2\n stp q0, q1, [%4, #128]\n ldp q2, q3, [%4, #128]\n add x9, %5, #64\n st1 {v3.16b}, [x9]", , "v0", "v1", "v2", "v3", "x9")
CASE(t_simd_pre, "mov %0, #0x2222\n dup v0.2d, %0\n str q0, [%4, #16]!\n ldr q1, [%4], #-16\n mov %1, v1.d[1]", , "v0", "v1")
CASE(t_excl, "mov %0, #41\n str %0, [%4]\n 1: ldxr %1, [%4]\n add %1, %1, #1\n stxr %w2, %1, [%4]\n cbnz %w2, 1b\n ldaxr %3, [%4]\n stlxr %w2, %3, [%4]\n"
	     " ldar %0, [%4]\n add %4, %4, #8\n stlr %0, [%4]\n sub %4, %4, #8")
CASE(t_lse, "mov %0, #10\n str %0, [%4]\n mov %1, #5\n ldadd %1, %2, [%4]\n ldaddal %1, %3, [%4]\n mov %1, #0xff\n ldset %1, %0, [%4]\n"
	    " mov %1, #1\n ldclr %1, %0, [%4]\n ldeor %1, %0, [%4]\n swpal %1, %0, [%4]\n ldr %3, [%4]")
CASE(t_cas, "mov %0, #3\n str %0, [%4]\n mov %1, #3\n mov %2, #9\n casal %1, %2, [%4]\n mov %3, %1\n mov %1, #4\n cas %1, %2, [%4]\n ldr %0, [%4]")
CASE(t_cas_w, "mov %w0, #3\n str %w0, [%4, #4]\n mov %w1, #3\n mov %w2, #9\n add %4, %4, #4\n casa %w1, %w2, [%4]\n sub %4, %4, #4\n ldr %w3, [%4, #4]")
CASE(t_simd_multi, "mov %w0, #0x0102\n movk %w0, #0x0304, lsl #16\n dup v0.4s, %w0\n mov %w1, #0x55\n dup v1.16b, %w1\n"
		   " st1 {v0.16b, v1.16b}, [%4]\n ld1 {v2.16b}, [%4], #16\n ld1 {v3.2d}, [%4]\n sub %4, %4, #16\n"
		   " ld2 {v4.8b, v5.8b}, [%4]\n st4 {v0.4h, v1.4h, v2.4h, v3.4h}, [%4], #32\n umov %0, v3.d[0]\n"
		   " umov %1, v4.d[0]\n umov %2, v5.d[0]\n ldr %3, [%4, #-8]\n mov x9, #16\n ld1 {v6.4s, v7.4s}, [%4], x9\n"
		   " add x10, %5, #64\n st1 {v4.16b, v5.16b}, [x10]", , "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "x9", "x10")
static void t_casp(uint8_t *p, out_t *o)
{
	register uint64_t x0 __asm__("x0") = 0, x1 __asm__("x1") = 0, x2 __asm__("x2") = 7, x3 __asm__("x3") = 8;
	register uint8_t *x4 __asm__("x4") = p;
	((uint64_t *)p)[0] = 0; ((uint64_t *)p)[1] = 0;
	__asm__ volatile("caspal x0, x1, x2, x3, [x4]" : "+r"(x0), "+r"(x1) : "r"(x2), "r"(x3), "r"(x4) : "memory");
	o->r[0] = x0; o->r[1] = x1;
	x0 = 1; x1 = 2;
	__asm__ volatile("caspal x0, x1, x2, x3, [x4]" : "+r"(x0), "+r"(x1) : "r"(x2), "r"(x3), "r"(x4) : "memory");
	o->r[2] = x0; o->r[3] = x1;
}
CASE(t_zva, "mov %0, #-1\n stp %0, %0, [%4, #128]\n stp %0, %0, [%4, #144]\n add %1, %4, #128\n dc zva, %1\n ldr %2, [%4, #128]\n ldr %3, [%4, #136]\n sub %1, %1, %4")
CASE(t_xzr, "str xzr, [%4]\n strb wzr, [%4], #1\n add %4, %4, #7\n stp xzr, xzr, [%4]\n sub %4, %4, #7\n sub %4, %4, #1\n ldr %0, [%4]")

CASE(t_rep, "movi v0.16b, #1\n movi v1.16b, #2\n movi v2.16b, #3\n movi v3.16b, #4\n mov x9, #24\n" " ld1r {v0.2s}, [%4]\n" " ld1r {v1.16b}, [%4], #1\n" " ld2r {v0.4h, v1.4h}, [%4], #4\n" " ld3r {v0.2d, v1.2d, v2.2d}, [%4], x9\n" " ld4r {v0.8b, v1.8b, v2.8b, v3.8b}, [%4]\n"
	" sub %0, %4, #0\n and %4, %4, #~0x3fff\n add %4, %4, #1024\n st1 {v0.16b, v1.16b, v2.16b, v3.16b}, [%4]\n mov %0, #0", , "v0", "v1", "v2", "v3", "x9")
CASE(t_lane_ld, "movi v0.16b, #1\n movi v1.16b, #2\n movi v2.16b, #3\n movi v3.16b, #4\n mov x9, #24\n" " ld1 {v0.b}[13], [%4], #1\n" " ld1 {v0.h}[5], [%4]\n" " ld1 {v0.s}[1], [%4], x9\n" " ld1 {v0.d}[1], [%4], #8\n" " ld2 {v0.b, v1.b}[3], [%4], #2\n" " ld3 {v0.h, v1.h, v2.h}[6], [%4]\n" " ld4 {v0.s, v1.s, v2.s, v3.s}[2], [%4], #16\n" " ld2 {v2.d, v3.d}[0], [%4], x9\n"
	" sub %0, %4, #0\n and %4, %4, #~0x3fff\n add %4, %4, #1024\n st1 {v0.16b, v1.16b, v2.16b, v3.16b}, [%4]\n mov %0, #0", , "v0", "v1", "v2", "v3", "x9")
CASE(t_lane_st, "movi v0.16b, #1\n movi v1.16b, #2\n movi v2.16b, #3\n movi v3.16b, #4\n mov x9, #24\n" " st1 {v0.b}[13], [%4], #1\n" " st1 {v0.h}[5], [%4]\n" " st1 {v0.s}[1], [%4], x9\n" " st1 {v0.d}[1], [%4], #8\n" " st2 {v0.b, v1.b}[3], [%4], #2\n" " st3 {v0.h, v1.h, v2.h}[6], [%4]\n" " st4 {v0.s, v1.s, v2.s, v3.s}[2], [%4], #16\n" " st2 {v2.d, v3.d}[0], [%4], x9\n"
	" sub %0, %4, #0\n and %4, %4, #~0x3fff\n add %4, %4, #1024\n st1 {v0.16b, v1.16b, v2.16b, v3.16b}, [%4]\n mov %0, #0", , "v0", "v1", "v2", "v3", "x9")

static struct { const char *name; case_fn *fn; } cases[] = {
	{ "str/ldr x", t_str_x }, { "str/ldr w", t_str_w }, { "strh/strb", t_strh_b }, { "signed loads", t_signed },
	{ "pre/post index", t_pre_post }, { "unscaled", t_unscaled }, { "register offset", t_regoff },
	{ "sxtw offset", t_sxtw }, { "pairs", t_pair }, { "ldpsw", t_ldpsw }, { "simd", t_simd },
	{ "simd pre/post", t_simd_pre }, { "exclusives", t_excl }, { "lse atomics", t_lse }, { "cas", t_cas },
	{ "cas w", t_cas_w }, { "casp", t_casp }, { "dc zva", t_zva }, { "ld1-4/st1-4", t_simd_multi }, { "zero register", t_xzr },
	{ "ld1r-ld4r", t_rep }, { "ld1-4 one lane", t_lane_ld }, { "st1-4 one lane", t_lane_st },
};

/* kfast_asm.S against memmove and memset: any place, length and overlap, pages in the table or not (then
 * the access faults and is done by hand). copy_as_kernel's part of it (kstart.c) is not tried here */
typedef void routine(void);
static void call(routine *f, uint64_t to, uint64_t from, uint64_t n, uint64_t fill)
{
	register uint64_t x1 __asm__("x1") = from, x2 __asm__("x2") = n, x3 __asm__("x3") = to, x4 __asm__("x4") = fill;
	__asm__ volatile("blr %4" : "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4) : "r"(f)
			 : "x0", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x30", "cc", "memory");
	if (x2) { printf("a copy stopped early\n"); exit(2); }
}
static int copies(uint8_t *real)
{
	int wrong = 0;
	srandom(7);
	for (int i = 0; i < SZ; i++) real[i] = backing[i] = (uint8_t)(i * 13);
	for (int k = 0; k < 20000 && wrong < 5; k++) {
		uint64_t n = (uint64_t)random() % (k & 1 ? 200 : 6000), to = (uint64_t)random() % (SZ - n), from = k & 2 ? (uint64_t)random() % (SZ - n) : to + (uint64_t)random() % 140 - 70;
		if (from > SZ - n) from = to;
		int what = k % 5;
		if (what == 4) {
			uint64_t b = (uint64_t)(random() & 255);
			memset(real + to, (int)b, n);
			call((routine *)kfast_fill_bytes, (uint64_t)trap + to, 0, n, b * 0x0101010101010101ULL);
		} else {
			memmove(real + to, real + from, n);
			if (to - from < n) call((routine *)kfast_copy_backward, (uint64_t)trap + to + n, (uint64_t)trap + from + n, n, 0);
			else call((routine *)kfast_copy_forward, (uint64_t)trap + to, (uint64_t)trap + from, n, 0);
		}
		if (memcmp(real, backing, SZ)) { printf("  copy %d: to %llu from %llu, %llu bytes: different\n", k, (unsigned long long)to, (unsigned long long)from, (unsigned long long)n); wrong++; memcpy(backing, real, SZ); }
		if (k % 3 == 0) kfast_forget((uint64_t)trap + (uint64_t)(random() % 4) * 4096);
	}
	printf("%-16s %s\n", "copy and fill", wrong ? "DIFFERENT" : "ok (20000, against memmove and memset)");
	return wrong != 0;
}

int main(void)
{
	{	/* the stubs find the processor by this (kcpu.c) */
		pthread_key_t k = 0;
		while (k < KCPU_KEY) if (pthread_key_create(&k, NULL)) return 1;
		pthread_setspecific(KCPU_KEY, &kcpus[0]);
	}
	static uint8_t real[SZ] __attribute__((aligned(SZ)));
	trap = mmap(NULL, SZ, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
	struct sigaction sa = { .sa_sigaction = on_segv, .sa_flags = SA_SIGINFO };
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	int bad = 0, n = sizeof cases / sizeof cases[0];
	for (int i = 0; i < n; i++) {
		out_t want, got;
		for (int j = 0; j < SZ; j++) real[j] = backing[j] = (uint8_t)(j * 7 + 1);
		memset(&want, 0, sizeof want);
		memset(&got, 0, sizeof got);
		cases[i].fn(real + 256, &want);
		long before = kemul_stats.done;
		cases[i].fn(trap + 256, &got);
		int ok = !memcmp(real, backing, SZ) && !memcmp(&want, &got, sizeof want);
		printf("%-16s %s (%ld accesses emulated)\n", cases[i].name, ok ? "ok" : "DIFFERENT", kemul_stats.done - before);
		if (!ok) {
			bad++;
			for (int r = 0; r < 5; r++)
				if (want.r[r] != got.r[r]) printf("  r%d: cpu 0x%llx, kemul 0x%llx\n", r, (unsigned long long)want.r[r], (unsigned long long)got.r[r]);
			for (int j = 0; j < SZ; j++)
				if (real[j] != backing[j]) { printf("  memory differs first at +0x%x: cpu %02x, kemul %02x\n", j, real[j], backing[j]); break; }
		}
	}
	/* again through stubs: at each place in a page, also across its end */
	fast = 1; kfast_after = 1;
	uint8_t *code = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	int fastbad = 0;
	for (int i = 0; i < n; i++) memcpy(code + i * 4096, (void *)((uint64_t)cases[i].fn), 2048);
	mprotect(code, 1 << 20, PROT_READ | PROT_EXEC);
	sys_icache_invalidate(code, 1 << 20);
	for (int i = 0; i < n; i++) {
		long left = 0;
		static const int offs[] = { 256, 256, 256, 4096 - 64, 4096 - 64, 256, 8192 - 8, 8192 - 8, 5000, 5000 };
		int ok = 1;
		for (unsigned t = 0; t < sizeof offs / sizeof *offs; t++) {
			out_t want, got;
			if ((offs[t] & 15) && (cases[i].fn == t_casp || cases[i].fn == t_excl || cases[i].fn == t_lse || cases[i].fn == t_cas || cases[i].fn == t_cas_w)) continue;
			for (int j = 0; j < SZ; j++) real[j] = backing[j] = (uint8_t)(j * 7 + 1);
			memset(&want, 0, sizeof want); memset(&got, 0, sizeof got);
			cases[i].fn(real + offs[t], &want);
			long before = kemul_stats.done;
			((case_fn *)(code + i * 4096))(trap + offs[t], &got);
			left = kemul_stats.done - before;
			if (memcmp(real, backing, SZ) || memcmp(&want, &got, sizeof want)) { ok = 0; printf("  %s at %d, round %u: different\n", cases[i].name, offs[t], t); }
		}
		kfast_flush();
		printf("%-16s %s through stubs (%ld still by hand)\n", cases[i].name, ok ? "ok" : "DIFFERENT", left);
		fastbad += !ok;
	}
	bad += copies(real);
	printf("%ld stubs, %ld instructions without one\n", kfast_stats.sites, kfast_stats.refused);
	bad += fastbad;
	printf("%d of %d cases match\n", 2 * n + 1 - bad, 2 * n + 1);
	return bad != 0;
}
