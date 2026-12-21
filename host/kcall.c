// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs R1 step 1: load LiberNT's ntoskrnl.exe into this macOS process and
// call some of its self-contained exports directly, to check the loader and
// that Windows-arm64 code and macOS code can call each other.
#include "pe.h"
#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <sys/ucontext.h>

/* macOS clears x18 when it handles a trap for this thread; the kernel's next
 * x18-relative access then faults near address 0. Put x18 back and retry. */
static uint8_t fake_pcr[0x10000] __attribute__((aligned(4096)));
static volatile long x18_fixups;
static void on_segv(int sig, siginfo_t *si, void *ctx)
{
	ucontext_t *uc = ctx;
	if ((uint64_t)si->si_addr < sizeof fake_pcr && uc->uc_mcontext->__ss.__x[18] == 0) {
		uc->uc_mcontext->__ss.__x[18] = (uint64_t)fake_pcr;
		x18_fixups++;
		return;
	}
	signal(sig, SIG_DFL);
}

typedef struct { uint16_t Length, MaximumLength; uint32_t pad; void *Buffer; } STR;

static int bad;
static uint8_t fake_pcr[0x10000] __attribute__((aligned(4096)));
/* call a kernel function with x18 = our stand-in per-CPU block (KPCR);
 * macOS may clear x18 at any context switch, which is why this is a stopgap */
uint64_t kcall6(void *fn, void *pcr, ...);
#define KA(x) ((uint64_t)(x))
#define KCALL0(fn, a, b, c) kcall6((void *)(fn), fake_pcr, KA(a), KA(b), KA(c), 0, 0, 0)
#define KCALL(fn, ...) KCALL_(fn, __VA_ARGS__, 0, 0, 0)
#define KCALL_(fn, a, b, c, ...) kcall6_fixed((void *)(fn), fake_pcr, KA(a), KA(b), KA(c), 0, 0, 0)
typedef uint64_t (*kcall6_t)(void *, void *, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
#define kcall6_fixed ((kcall6_t)kcall6)
static void check(const char *what, int ok) { printf("  %-52s %s\n", what, ok ? "right" : "WRONG"); bad += !ok; }

int main(int argc, char **argv)
{
	const char *k = argc > 1 ? argv[1] : "libernt/output-Clang-arm64-debug/ntos/ntoskrnl.exe";
	pe_image img;
	setvbuf(stdout, NULL, _IONBF, 0);
	struct sigaction sa = { .sa_sigaction = on_segv, .sa_flags = SA_SIGINFO };
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	if (pe_load(&img, k, 0))
		return 1;
	/* imports (bootvid, kdcom) stay unbound for now: point them at a trap */
	for (int i = 0; i < img.nimports; i++)
		*img.imports[i].slot = 0xDEAD000000000000ULL | i;
	if (pe_protect(&img)) { perror("protect"); return 1; }
	printf("ntoskrnl.exe at %p, %ld relocations\n", img.base, img.relocs_applied);

	void (*RtlInitAnsiString)(STR *, const char *) = (void *)pe_export(&img, "RtlInitAnsiString");
	size_t (*RtlCompareMemory)(const void *, const void *, size_t) = (void *)pe_export(&img, "RtlCompareMemory");
	int (*Upcase)(int) = (void *)pe_export(&img, "RtlUpcaseUnicodeChar");
	long (*CharToInteger)(const char *, unsigned, unsigned *) = (void *)pe_export(&img, "RtlCharToInteger");
	size_t (*k_strlen)(const char *) = (void *)pe_export(&img, "strlen");
	int (*k_snprintf)(char *, size_t, const char *, ...) = (void *)pe_export(&img, "_snprintf");
	if (!RtlInitAnsiString || !RtlCompareMemory || !Upcase || !CharToInteger || !k_strlen) { puts("missing exports"); return 1; }

	STR s;
	KCALL(RtlInitAnsiString, &s, "hello liberoxs");
	check("RtlInitAnsiString length", s.Length == 14 && s.MaximumLength == 15);
	check("RtlCompareMemory", KCALL(RtlCompareMemory, "abcdef", "abcxef", 6) == 3);
	check("RtlUpcaseUnicodeChar", (uint16_t)KCALL(Upcase, 'q') == 'Q');
	unsigned v = 0;
	check("RtlCharToInteger(\"0x2A\")", (int)KCALL(CharToInteger, "0x2A", 0, &v) == 0 && v == 42);
	check("strlen", KCALL(k_strlen, "twelve chars") == 12);
	if (k_snprintf) {
		/* Windows arm64 passes variadic arguments in registers; macOS puts
		 * them on the stack, so a direct variadic call is expected to differ */
		char buf[64] = "";
		int (*fixed)(char *, size_t, const char *, long, long) = (void *)k_snprintf;
		kcall6_fixed((void *)fixed, fake_pcr, KA(buf), sizeof buf, KA("%ld+%ld"), 40, 2, 0);
		check("_snprintf called with Windows variadic convention", !strcmp(buf, "40+2"));
	}
	printf("x18 put back %ld times\n%s\n", x18_fixups, bad ? "SOME WRONG" : "all right");
	return bad != 0;
}
