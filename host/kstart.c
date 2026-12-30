// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs R1: LiberNT's kernel (the LIBEROXS build) inside a macOS process.
//   kstart <ntoskrnl.exe> <ntoskrnl.syms (llvm-nm of the symbols build)> [step]
#include "ksys.h"
#include "pe.h"
#include "kmem.h"
#include "ktime.h"
#include "kpatch.h"
#include "kfast.h"
#include "kcpu.h"
#include "kemul.h"
#include "kcon.h"
#include "kshare.h"
#include "kterm.h"
#include "knet.h"
#include "ksound.h"
#include "ksmbios.h"
#include "kgpu.h"
#include "kdisk.h"
#include "kntfs.h"
#include "ksandbox.h"
#include "kscreen.h"
#include <sys/time.h>
#include <time.h>
#include "ktrap.h"
#include "kirq.h"
#include "kuser.h"
#include "kload.h"
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <sys/stat.h>
#include <signal.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/clonefile.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/ucontext.h>
#include <unistd.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach-o/dyld.h>

#define SHARED_DATA	0x778000000000ULL	/* KI_USER_SHARED_DATA */
#define IMPORT_TRAP	0x7E0000000000ULL	/* unmapped: calls to unbound imports land here */
/* Windows' memory (LIBEROXS_RAM, in MiB), and more when there is a disk to hold. macOS provides
 * it as it is used. With 512 MiB the desktop runs short: Windows then keeps taking pages back,
 * and finds no four in a row to make a 16 KiB group from */
static uint64_t RAM_BYTES = 2048ULL << 20;
#define RAM_FIRST_PAGE	0x40000ULL	/* physical 1 GiB, as on QEMU's virt machine */

/* keep in step with LIBEROXS_BOOT in overlay/libernt/ntos/ke/arm64/liberoxs.c */
typedef struct {
	uint32_t Version, Reserved;
	uint64_t RamBase, RamFirstPage, RamPageCount;
	uint64_t KernelBase, KernelSize, KernelEntry;
	const char *LoadOptions;
	void *NlsAnsi, *NlsOem, *NlsCase;
	void *RegistryBase;
	uint64_t RegistryLength;
	uint32_t RunCount, Reserved2;
	km_run Runs[KM_RUNS];
	const char *ArcBootDevice;	/* "ramdisk(0)" with a disk in RAM */
	uint32_t ModuleCount, Reserved3;
	struct {	/* after the kernel: the HAL and the boot drivers, in load order */
		uint64_t Base, Size, Entry;
		char BaseName[32], FilePath[96], Service[32], Group[48];
	} Modules[KL_MAX];
	uint64_t LocalTime;	/* the Mac's local time at start, in 100 ns units since 1601 */
	uint64_t CounterAtTime;	/* CNTVCT_EL0 at that moment */
	uint64_t CounterFrequency;	/* its ticks per second (CNTFRQ_EL0 traps in the kernel) */
	uint64_t ScreenPage;	/* the framebuffer's first physical page; 0 for none (LIBEROXS_GUI) */
	uint32_t ScreenWidth, ScreenHeight;	/* 32-bit pixels, rows of ScreenWidth */
	ktime_zone Zone;	/* the Mac's time zone */
	uint32_t DiskSignature, DiskCheckSum;	/* the real disk (kdisk.c), as a loader tells the kernel which one it started from; 0, 0: none */
	uint64_t SmbiosPage;	/* the firmware's table about the computer (ksmbios.c) */
} liberoxs_boot;

/* an import no module has: a trap that names it when called (only the kernel's, by index) */
static pe_image *trap_image;
static uint64_t import_trap(pe_import *im)
{
	if (!trap_image || im < trap_image->imports || im >= trap_image->imports + trap_image->nimports) return 0;
	return IMPORT_TRAP + 4ULL * (im - trap_image->imports);
}

/* the Windows volume of a disk image: the first NTFS partition (MBR type 7), else the whole file */
static void find_volume(int fd, uint64_t *off, uint64_t *len)
{
	uint8_t mbr[512];
	struct stat st;
	fstat(fd, &st);
	*off = 0;
	*len = st.st_size;
	if (pread(fd, mbr, 512, 0) != 512 || mbr[510] != 0x55 || mbr[511] != 0xAA) return;
	for (int i = 0; i < 4; i++) {
		uint8_t *e = mbr + 446 + 16 * i;
		if (e[4] != 7) continue;
		*off = (uint64_t)(e[8] | e[9] << 8 | e[10] << 16 | (uint32_t)e[11] << 24) * 512;
		*len = (uint64_t)(e[12] | e[13] << 8 | e[14] << 16 | (uint32_t)e[15] << 24) * 512;
		return;
	}
}

/* copy what the file holds, skipping its holes (they read as zero, and RAM starts zeroed) */
static int read_sparse(int fd, uint64_t off, uint64_t len, uint8_t *to)
{
	uint64_t at = off, end = off + len;
	while (at < end) {
		off_t data = lseek(fd, at, SEEK_DATA);
		if (data < 0 || (uint64_t)data >= end) break;
		off_t hole = lseek(fd, data, SEEK_HOLE);
		uint64_t stop = hole < 0 || (uint64_t)hole > end ? end : (uint64_t)hole;
		for (uint64_t p = data; p < stop; ) {
			ssize_t n = pread(fd, to + (p - off), stop - p > (64 << 20) ? (64 << 20) : stop - p, p);
			if (n <= 0) return -1;
			p += n;
		}
		at = stop;
	}
	return 0;
}

/* the file as Windows' disk for this run only: a copy without a name, gone at the end (an APFS clone) */
static int throwaway(const char *path)
{
	char copy[1100];
	snprintf(copy, sizeof copy, "%s.run-%d", path, getpid());
	if (clonefile(path, copy, 0)) return -1;
	int fd = open(copy, O_RDWR);
	unlink(copy);
	return fd;
}

/* %SystemDrive% in the command to run: the letter of Windows' own disk, C:, or X: when it is a RAM disk */
static void name_drive(const char *drive)
{
	const char *run = getenv("LIBEROXS_RUN"), *p;
	if (!run || !strcasestr(run, "%SystemDrive%")) return;
	char *line = malloc(strlen(run) + 1), *to = line;	/* never longer */
	for (p = run; *p; )
		if (strncasecmp(p, "%SystemDrive%", 13)) *to++ = *p++;
		else { to = stpcpy(to, drive); p += 13; }
	*to = 0;
	setenv("LIBEROXS_RUN", line, 1);
	free(line);
}

/* read a file to dst; returns its size rounded up to 4 KiB */
static uint64_t load_file(const char *path, uint8_t *dst, uint64_t room)
{
	FILE *f = fopen(path, "rb");
	if (!f) { perror(path); exit(1); }
	uint64_t n = fread(dst, 1, room, f);
	fclose(f);
	return (n + 4095) & ~4095ULL;
}

static pe_image k;
static void report(void);
static uint32_t screen_w = 1024, screen_h = 768;	/* pixels (kscreen_size) */
static struct { uint64_t va; char *name; } *syms;
static int nsyms;

static void load_syms(const char *path)
{
	FILE *f = fopen(path, "r");
	if (!f) { perror(path); exit(1); }
	char line[512], t[8], name[400];
	unsigned long long a;
	int cap = 0;
	while (fgets(line, sizeof line, f))
		if (sscanf(line, "%llx %7s %399s", &a, t, name) == 3) {
			if (nsyms == cap) syms = realloc(syms, (cap = cap ? cap * 2 : 4096) * sizeof(*syms));
			syms[nsyms].va = a - k.preferred + (uint64_t)k.base;
			syms[nsyms++].name = strdup(name);
		}
	fclose(f);
}

uint64_t sym(const char *name)
{
	for (int i = 0; i < nsyms; i++)
		if (!strcmp(syms[i].name, name)) return syms[i].va;
	fprintf(stderr, "kstart: no symbol %s\n", name);
	exit(1);
}

const char *sym_at(uint64_t va, uint64_t *off)
{
	const char *best = "?";
	uint64_t bva = 0;
	for (int i = 0; i < nsyms; i++)
		if (syms[i].va <= va && syms[i].va > bva) { bva = syms[i].va; best = syms[i].name; }
	*off = va - bva;
	if (va < KM_KSEG0_BASE) {	/* the host, or a macOS library */
		Dl_info di;
		if (dladdr((void *)va, &di) && di.dli_fname) {
			static char name[200];
			const char *file = strrchr(di.dli_fname, '/');
			if (di.dli_sname) { snprintf(name, sizeof name, "%s!%s", file ? file + 1 : di.dli_fname, di.dli_sname); *off = va - (uint64_t)di.dli_saddr; }
			else { snprintf(name, sizeof name, "%s", file ? file + 1 : di.dli_fname); *off = va - (uint64_t)di.dli_fbase; }
			return name;
		}
	}
	return best;
}

static const char *module_at(uint64_t va, uint64_t *off);
static void backtrace_from(uint64_t fp_)
{
	uint64_t fp[2] = { fp_, 0 };
	for (int d = 0; d < 24 && fp[0] && (fp[0] & 7) == 0 && fp[0] > 0x100000000ULL; d++) {
		mach_vm_size_t got = 0;	/* (a frame may be damaged, or of another program: never touch it directly) */
		uint64_t at = fp[0];
		if ((mach_vm_read_overwrite(mach_task_self(), at, 16, (mach_vm_address_t)fp, &got) != KERN_SUCCESS || got != 16) && !km_rw(at, fp, 16, 0)) break;
		uint64_t o, mo; const char *n = sym_at(fp[1], &o), *m = module_at(fp[1], &mo);
		if (strcmp(m, "?") && strcmp(m, "ntoskrnl.exe")) fprintf(stderr, "  #%d %s+0x%llx\n", d, m, (unsigned long long)mo);
		else fprintf(stderr, "  #%d %s+0x%llx\n", d, n, (unsigned long long)o);
	}
}

/* LIBEROXS_CHECK: after each emulated system instruction, are the mirrors still right? */
static uint64_t last_bad;
static void check_mirrors(const char *after)
{
	const char *what; uint64_t where, o;
	if (km_check(&what, &where)) { last_bad = 0; return; }
	if ((where & ~0x3FFFULL) == last_bad) return;
	last_bad = where & ~0x3FFFULL;
	const char *fn = sym_at(ksys_pc(), &o);
	fprintf(stderr, "check: after %s at %s+0x%llx: %s (0x%llx)\n", after, fn, (unsigned long long)o, what, (unsigned long long)where);
	if (strstr(what, "look-up")) km_dump_walk(where);
}
static void tlbi_checked(uint32_t insn, uint64_t xt) { km_tlbi(insn, xt); check_mirrors("TLBI"); }
static void msr_checked(uint32_t enc, uint64_t old, uint64_t v) { km_msr(enc, old, v); check_mirrors("MSR"); }

/* the module LiberNT loaded that holds va (PsLoadedModuleList's LDR_DATA_TABLE_ENTRY:
 * DllBase 0x30, SizeOfImage 0x40, BaseDllName 0x58); "?" if none */
static const char *module_at(uint64_t va, uint64_t *off)
{
	static char name[64];
	uint64_t head = sym("PsLoadedModuleList"), e = 0;
	if (!head || !km_rw(head, &e, 8, 0)) return "?";
	for (int n = 0; e && e != head && n < 1000; n++) {
		uint64_t base = 0, buf = 0, next = 0;
		uint32_t size = 0;
		uint16_t len = 0;
		km_rw(e + 0x30, &base, 8, 0);
		km_rw(e + 0x40, &size, 4, 0);
		if (va >= base && va < base + size) {
			uint16_t w[63];
			km_rw(e + 0x58, &len, 2, 0);
			km_rw(e + 0x60, &buf, 8, 0);
			if (len > sizeof w) len = sizeof w;
			memset(w, 0, sizeof w);
			if (buf) km_rw(buf, w, len, 0);
			int i;
			for (i = 0; i < len / 2 && i < 63; i++) name[i] = (char)w[i];
			name[i] = 0;
			*off = va - base;
			return name;
		}
		if (!km_rw(e, &next, 8, 0)) break;
		e = next;
	}
	return "?";
}

/* LIBEROXS_SYSCALLS: where the kernel's drivers are, for a profiler's addresses */
static void modules(void)
{
	uint64_t head = sym("PsLoadedModuleList"), e = 0;
	if (!head || !km_rw(head, &e, 8, 0)) return;
	for (int n = 0; e && e != head && n < 1000; n++) {
		uint64_t base = 0, off;
		if (!km_rw(e + 0x30, &base, 8, 0)) break;
		fprintf(stderr, "module: 0x%llx %s\n", (unsigned long long)base, module_at(base, &off));
		if (!km_rw(e, &e, 8, 0)) break;
	}
}

/* what the other processors are doing */
static void others(void)
{
	static int once;
	if (once++) return;	/* a fault in the report itself */
	sigset_t all; sigfillset(&all);	/* the timer's signals kept thread_suspend from ever ending */
	pthread_sigmask(SIG_BLOCK, &all, NULL);
	ktrap_history(sym_at);
	uint64_t o, lo;
	const char *f, *l;
	static struct { _STRUCT_ARM_THREAD_STATE64 ss; int ok; } st[KCPUS];
	/* all stopped for a moment, and only then the words: one of them may hold stdio's lock */
	for (int i = 0; kcpu_count > 1 && i < kcpu_count; i++) {
		mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
		kcpu *c = &kcpus[i];
		if (!c->on || pthread_equal(c->thread, pthread_self()) || thread_suspend(c->port) != KERN_SUCCESS) continue;
		st[i].ok = thread_get_state(c->port, ARM_THREAD_STATE64, (thread_state_t)&st[i].ss, &n) == KERN_SUCCESS;
		if (st[i].ok && c->uc) st[i].ss = ((ucontext_t *)c->uc)->uc_mcontext->__ss;
		thread_resume(c->port);
	}
	for (int i = 0; kcpu_count > 1 && i < kcpu_count; i++) {
		kcpu *c = &kcpus[i];
		if (!c->on) continue;
		uint64_t pcr = pthread_equal(c->thread, pthread_self()) ? kcpu_pcr() : 0, thread = 0;
		if (!pcr) { uint64_t *slots = (uint64_t *)((uint8_t *)c->slots + KPCR_SLOT); pcr = *slots; }
		km_rw(pcr + 0x988, &thread, 8, 0);	/* PcCurrentThread */
		fprintf(stderr, "processor %d: thread %llx, daif %llx, waiting %llx, mask %llx, own lines pending %x enabled %x%s%s%s%s\n", i, (unsigned long long)thread, (unsigned long long)c->daif, (unsigned long long)c->waiting,
			(unsigned long long)c->mask, ((uint32_t *)sym("LiberoxsOwnPending"))[i], ((uint32_t *)sym("LiberoxsOwnEnabled"))[i], c->uc ? ", in a handler" : "", c->in_host ? ", in the host's loop" : "",
			c->in_guest ? ", in a program" : "", c->sleeping ? ", asleep" : "");
		if (!st[i].ok) continue;
		f = sym_at(st[i].ss.__pc, &o); l = sym_at(st[i].ss.__lr, &lo);
		fprintf(stderr, "  pc %s+0x%llx, lr %s+0x%llx, sp %llx\n", f, (unsigned long long)o, l, (unsigned long long)lo, (unsigned long long)st[i].ss.__sp);
		thread_basic_info_data_t b1, b2;	/* frozen, asleep or running? */
		mach_msg_type_number_t bn = THREAD_BASIC_INFO_COUNT;
		if (thread_info(c->port, THREAD_BASIC_INFO, (thread_info_t)&b1, &bn) == KERN_SUCCESS) {
			usleep(20000);
			bn = THREAD_BASIC_INFO_COUNT;
			thread_info(c->port, THREAD_BASIC_INFO, (thread_info_t)&b2, &bn);
			fprintf(stderr, "  suspended %d times, run state %d; in 20 ms: %d us of its own, %d us in macOS\n", b2.suspend_count, b2.run_state,
				(b2.user_time.seconds - b1.user_time.seconds) * 1000000 + b2.user_time.microseconds - b1.user_time.microseconds,
				(b2.system_time.seconds - b1.system_time.seconds) * 1000000 + b2.system_time.microseconds - b1.system_time.microseconds);
		}
		/* going round one instruction's signal for ever? The first few places its handlers were called from */
		uint64_t seen[4] = { 0 };
		for (int k = 0, n = 0; k < 4000 && n < 4; k++) {
			_STRUCT_ARM_THREAD_STATE64 now = { 0 };
			uint32_t insn = 0;
			int in = 0, new = 1;
			uint32_t esr = 0; uint64_t far = 0;
			if (thread_suspend(c->port) != KERN_SUCCESS) break;
			ucontext_t *uc = c->uc;
			if (uc) { now = uc->uc_mcontext->__ss; esr = uc->uc_mcontext->__es.__esr; far = uc->uc_mcontext->__es.__far; in = 1; }
			thread_resume(c->port);
			usleep(20);
			if (!in) continue;
			for (int j = 0; j < n; j++) new &= seen[j] != now.__pc;
			if (!new) continue;
			seen[n++] = now.__pc;
			if (now.__pc >= KM_KSEG0_BASE) km_rw(now.__pc, &insn, 4, 0);
			f = sym_at(now.__pc, &o); l = sym_at(now.__lr, &lo);
			fprintf(stderr, "  a handler for %s+0x%llx (%llx: %08x), ESR %08x at %llx, lr %s+0x%llx\n", f, (unsigned long long)o, (unsigned long long)now.__pc, insn, esr, (unsigned long long)far, l, (unsigned long long)lo);
			if (n == 1 && now.__pc >= KM_KSEG0_BASE) backtrace_from(now.__fp);
		}
		if (st[i].ss.__pc >= KM_KSEG0_BASE) backtrace_from(st[i].ss.__fp);
	}
}

static void on_bugcheck(void *ctx)
{
	ucontext_t *uc = ctx;
	uint64_t *x = uc->uc_mcontext->__ss.__x, o;
	const char *n = sym_at(uc->uc_mcontext->__ss.__lr, &o);
	if (x[0]) fprintf(stderr, "BUGCHECK 0x%08llx (0x%llx, 0x%llx, 0x%llx, 0x%llx) from %s+0x%llx\n",
		(unsigned long long)x[0], (unsigned long long)x[1], (unsigned long long)x[2],
		(unsigned long long)x[3], (unsigned long long)x[4], n, (unsigned long long)o);
	for (int i = 1; x[0] && i <= 4; i++) {
		uint64_t mo; const char *m = module_at(x[i], &mo);
		if (strcmp(m, "?")) fprintf(stderr, "  parameter %d: %s+0x%llx\n", i, m, (unsigned long long)mo);
	}
	backtrace_from(uc->uc_mcontext->__ss.__fp);
	others();
	report();
}

/* where the accesses the host does one by one come from: 16 KiB group, a pc, a count */
static struct { uint64_t g, pc, lr, lr2; long n; uint64_t e[4], proc; } slow[64];
/* samples of who does the one-by-one accesses, per 1 GiB: every 8192nd access */
static struct { uint64_t r; long n; uint64_t pc[6], lr[6], lr2[6], va[6]; } rs[512];
static long slow_cm, slow_failed;	/* one-by-one: cache maintenance skipped; accesses the kernel then took */
/* every 1024th one-by-one access: which function did it */
static struct { uint64_t pc; long n; int kind; } fs[4096];
static long fs_total;
static void sample_fn(uint64_t pc)
{
	static long count;
	if (count++ & 1023) return;
	fs_total++;
	uint64_t h = (pc >> 2) & 4095;
	for (int i = 0; i < 4096; i++) {
		uint64_t j = (h + i) & 4095;
		if (fs[j].n && (fs[j].pc != pc || fs[j].kind != km_last_kind)) continue;
		fs[j].pc = pc; fs[j].kind = km_last_kind; fs[j].n++;
		return;
	}
}
/* Windows restarts: this process ends as always, and tools/liberoxs, which named this file, starts
 * another. Never exec here: replacing a process that has a VM most likely stopped the whole Mac
 * (docs/upstream-bugs.md, entry 2). */
void kstart_again(void)
{
	const char *f = getenv("LIBEROXS_AGAIN");
	int fd = f && *f ? open(f, O_WRONLY | O_CREAT, 0600) : -1;
	if (fd >= 0) close(fd);
}

/* forget the samples so far (kscreen.c, when a typing test starts: its cost alone) */
void kstart_reset_samples(void)
{
	memset(slow, 0, sizeof slow);
	memset(rs, 0, sizeof rs);
	memset(fs, 0, sizeof fs);
	fs_total = 0;
}
static void show_insn(uint32_t insn, uint64_t pc, long n)
{
	uint64_t o, mo; const char *f = sym_at(pc, &o), *m = module_at(pc, &mo);
	if (strcmp(m, "?") && strcmp(m, "ntoskrnl.exe")) fprintf(stderr, "  trapped: ~%ld x 0x%08x at %s+0x%llx\n", n, insn, m, (unsigned long long)mo);
	else fprintf(stderr, "  trapped: ~%ld x 0x%08x at %s+0x%llx\n", n, insn, f, (unsigned long long)o);
}

static void report_fns(void)
{
	ksys_report_insns(show_insn);
	/* by function: names, summed */
	static struct { const char *name; long n; } by[512];
	int nb = 0;
	for (int i = 0; i < 4096; i++) {
		if (!fs[i].n) continue;
		uint64_t o, mo; const char *f = sym_at(fs[i].pc, &o), *m = module_at(fs[i].pc, &mo);
		char key[160];
		const char *kind = fs[i].kind == 1 ? "scattered" : fs[i].kind == 3 ? "cache op" : fs[i].kind == 4 ? "beside read-only" : "missing";
		if (strcmp(m, "?") && strcmp(m, "ntoskrnl.exe")) snprintf(key, sizeof key, "%s(%s)", m, kind); else snprintf(key, sizeof key, "%s(%s)", f, kind);
		int k;
		for (k = 0; k < nb && strcmp(by[k].name, key); k++) ;
		if (k == nb) { if (nb == 512) continue; by[nb].name = strdup(key); by[nb].n = 0; nb++; }
		by[k].n += fs[i].n;
	}
	fprintf(stderr, "one by one: %ld cache maintenance, %ld that the kernel then took\n", slow_cm, slow_failed);
	fprintf(stderr, "one by one, by function (of %ld samples):", fs_total);
	for (int t = 0; t < 14; t++) {
		int b = -1;
		for (int k = 0; k < nb; k++) if (by[k].n > 0 && (b < 0 || by[k].n > by[b].n)) b = k;
		if (b < 0) break;
		fprintf(stderr, " %s %ld%%", by[b].name, by[b].n * 100 / (fs_total ? fs_total : 1));
		by[b].n = -by[b].n;
	}
	fprintf(stderr, "\n");
}

static void sample_slow(uint64_t va, uint64_t pc, uint64_t lr, uint64_t fp)
{
	sample_fn(pc);
	/* the examples: one kind only, scattered groups with LIBEROXS_SHOWSCATTERED, else missing pages */
	static int want;
	if (!want) want = getenv("LIBEROXS_SHOWSCATTERED") ? 1 : 2;
	if (km_last_kind != want) return;
	uint64_t r = va >> 30;
	for (int i = 0; i < 512; i++) {
		if (rs[i].n && rs[i].r != r) continue;
		rs[i].r = r;
		if ((rs[i].n++ & 1023) == 0) {
			int k = (int)((rs[i].n >> 10) % 6);
			rs[i].pc[k] = pc; rs[i].lr[k] = lr; rs[i].va[k] = va; rs[i].lr2[k] = fp ? ((uint64_t *)fp)[1] : 0;
		}
		return;
	}
}
static void report_samples(void)
{
	for (int t = 0; t < 10; t++) {
		int b = -1;
		for (int i = 0; i < 512; i++) if (rs[i].n > 0 && (b < 0 || rs[i].n > rs[b].n)) b = i;
		if (b < 0) return;
		fprintf(stderr, "  one by one: %ld in the GiB at 0x%llx, for example:\n", rs[b].n, (unsigned long long)(rs[b].r << 30));
		for (int k = 0; k < 6; k++) {
			if (!rs[b].pc[k]) continue;
			char n[3][160];
			uint64_t v[3] = { rs[b].pc[k], rs[b].lr[k], rs[b].lr2[k] };
			for (int j = 0; j < 3; j++) {
				uint64_t o, mo; const char *f = sym_at(v[j], &o), *m = module_at(v[j], &mo);
				if (strcmp(m, "?") && strcmp(m, "ntoskrnl.exe")) snprintf(n[j], sizeof n[j], "%s+0x%llx", m, (unsigned long long)mo);
				else snprintf(n[j], sizeof n[j], "%s+0x%llx", f, (unsigned long long)o);
			}
			fprintf(stderr, "    at 0x%llx: %s < %s < %s\n", (unsigned long long)rs[b].va[k], n[0], n[1], n[2]);
		}
		rs[b].n = -rs[b].n;
	}
}

static void note_slow(uint64_t va, uint64_t pc, uint64_t lr, uint64_t fp)
{
	sample_slow(va, pc, lr, fp);
	uint64_t g = va & ~0x3FFFULL;
	int i;
	for (i = 0; i < 64 && slow[i].n && slow[i].g != g; i++) ;
	if (i == 64) return;
	if (!slow[i].n) {
		slow[i].g = g; slow[i].pc = pc; slow[i].lr = lr; slow[i].lr2 = fp ? ((uint64_t *)fp)[1] : 0;
	}
	if (slow[i].n == 1000) {	/* the entries as they are while the group is busy */
		for (int k = 0; k < 4; k++) slow[i].e[k] = km_entry(g + k * 4096ULL);
		uint64_t pcr = kcpu_pcr(), thread = 0;
		if (pcr) km_rw(pcr + 0x988, &thread, 8, 0);	/* PcCurrentThread */
		if (thread) km_rw(thread + 0x240, &slow[i].proc, 8, 0);
	}
	slow[i].n++;
}

/* A trap in the kernel's memcpy, memmove or memset (overlay ntos/ke/arm64/lxcopy.S): the
 * registers say what is left, and the host does it all at once, up to a page that is not
 * there. 0 if not there, or nothing could be done: then the one access as any other. */
static uint64_t copy_entry(const char *name, const uint32_t *host)	/* the kernel's routine goes to the host's */
{
	uint32_t *p = (uint32_t *)sym(name);
	uint64_t to = (uint64_t)host;
	if (!p) return 0;
	for (uint32_t hw = 0; hw < 4; hw++) p[hw] = (hw ? 0xF2800000 : 0xD2800000) | hw << 21 | (uint32_t)(to >> (16 * hw) & 0xFFFF) << 5 | 16;	/* mov x16, host */
	p[4] = 0xD61F0200;	/* br x16 */
	return (uint64_t)p;
}
static uint64_t copy_fwd, copy_bwd, copy_fill;
static int is_copy_of_ours(uint64_t pc) { return pc == (uint64_t)kfast_copy_forward || pc == (uint64_t)kfast_copy_backward || pc == (uint64_t)kfast_fill_bytes; }

static int copy_for_kernel(ucontext_t *uc, uint64_t least)	/* least: not worth it if fewer bytes are left */
{
	static uint64_t fwd, bwd, fill, end;
	if (!end) {
		fwd = sym("LxCopyForward"); bwd = sym("LxCopyBackward"); fill = sym("LxFill"); end = sym("LxFillEnd");
		if (!fwd || !bwd || !fill || !end) { fwd = bwd = fill = ~0ULL; end = 1; }
	}
	uint64_t pc = uc->uc_mcontext->__ss.__pc;
	__uint64_t *x = uc->uc_mcontext->__ss.__x;
	/* one of ours, at its start (kfast_undo): the same moment in the kernel's */
	int ours = is_copy_of_ours(pc);
	if ((ours || (pc >= fwd && pc < end)) && x[2] < least) return 0;
	if (ours) {
		pc = pc == (uint64_t)kfast_fill_bytes ? copy_fill : pc == (uint64_t)kfast_copy_backward ? copy_bwd : copy_fwd;
		uc->uc_mcontext->__ss.__pc = pc;
	}
	if (pc < fwd || pc >= end) return 0;
	uint64_t to = x[3], from = x[1], n = x[2], done;
	if (pc >= fill) {
		done = km_fill(to, x[4], n);
		x[3] = to + done;
	} else {
		/* closer than one round of the loop, some of it may be overwritten already */
		uint64_t apart = to > from ? to - from : from - to;
		if (apart < 64 && !ours) return 0;
		int back = pc >= bwd;
		done = km_copy(to, from, n, back);
		x[3] = back ? to - done : to + done;
		x[1] = back ? from - done : from + done;
	}
	if (!done) return 0;
	x[2] = n - done;
	uc->uc_mcontext->__ss.__pc = pc >= fill ? fill : pc >= bwd ? bwd : fwd;
	return 1;
}

/* with kcpu_lock: 1 the kernel goes on; 0 the fault is the kernel's to look at */
static int fault(siginfo_t *si, ucontext_t *uc, uint32_t *esr_, uint64_t *fault_va);
static void segv(int sig, siginfo_t *si, void *ctx);
static void on_segv(int sig, siginfo_t *si, void *ctx)
{
	KCPU_HANDLER(ctx, 1);
	segv(sig, si, ctx);
	KCPU_HANDLER_END();
}

static void segv(int sig, siginfo_t *si, void *ctx)
{
	ucontext_t *uc = ctx;
	uint64_t pc = uc->uc_mcontext->__ss.__pc, off;
	uint32_t esr = uc->uc_mcontext->__es.__esr, ec = esr >> 26;
	/* cache maintenance (DC CIVAC and the like, ESR.CM) reports WnR=1, but its
	 * permission check is a read's; where the host does each access itself it
	 * has nothing to do, as RAM here is coherent */
	int cm = (ec & ~1u) == 0x24 && (esr & (1u << 8));
	uint64_t fault_va = (uint64_t)si->si_addr;
	/* data (0x24/0x25) and instruction (0x20/0x21) aborts: perhaps a kernel mapping to mirror */
	if ((ec & ~1u) == 0x24 || (ec & ~1u) == 0x20) {
		kcpu_lock();
		int done = fault(si, uc, &esr, &fault_va);
		kcpu_unlock();
		if (done) return;
		pc = uc->uc_mcontext->__ss.__pc;
	}
	/* anything else the kernel's own code did: the kernel's fault handler decides */
	if (pc >= KM_KSEG0_BASE && pc < IMPORT_TRAP && ((ec & ~1u) == 0x24 || (ec & ~1u) == 0x20)) {
		uint64_t far = fault_va;
		int write = (ec & ~1u) == 0x24 && (esr & (1u << 6));
		uint32_t kesr = ((ec | 1u) << 26) | (1u << 25) | (write ? 1u << 6 : 0) | (cm ? 1u << 8 : 0) |
				(km_present(far) ? 0x0F : 0x07);
		if (ktrap_verbose && km_why[0]) {
			fprintf(stderr, "kmem: %s; entries:", km_why);
			for (int i = -2; i < 6; i++) fprintf(stderr, " %llx", (unsigned long long)km_entry((far & ~4095ULL) + i * 4096LL));
			fprintf(stderr, "\n");
			km_dump_walk(far);
			uint64_t o; const char *fn = sym_at(uc->uc_mcontext->__ss.__lr, &o);
			fprintf(stderr, "  at the fault: lr %s+0x%llx, sp 0x%llx, fp 0x%llx\n", fn, (unsigned long long)o,
				(unsigned long long)uc->uc_mcontext->__ss.__sp, (unsigned long long)uc->uc_mcontext->__ss.__fp);
			backtrace_from(uc->uc_mcontext->__ss.__fp);
			for (int r = 0; r < 29; r += 4)
				fprintf(stderr, "  x%d %llx %llx %llx %llx\n", r, (unsigned long long)uc->uc_mcontext->__ss.__x[r],
					(unsigned long long)uc->uc_mcontext->__ss.__x[r + 1], (unsigned long long)uc->uc_mcontext->__ss.__x[r + 2],
					(unsigned long long)uc->uc_mcontext->__ss.__x[r + 3]);
		}
		if (ktrap_deliver(uc, kesr, far)) return;
	}
	if (pc >= IMPORT_TRAP && pc < IMPORT_TRAP + 4ULL * k.nimports) {
		pe_import *im = &k.imports[(pc - IMPORT_TRAP) / 4];
		fprintf(stderr, "import: %s!%s called; returning 0\n", im->dll, im->name ? im->name : "#");
		uc->uc_mcontext->__ss.__x[0] = 0;
		uc->uc_mcontext->__ss.__pc = uc->uc_mcontext->__ss.__lr;
		return;
	}
	const char *f = sym_at(pc, &off);
	uint64_t lroff; const char *lf = sym_at(uc->uc_mcontext->__ss.__lr, &lroff);
	fprintf(stderr, "kstart: signal %d, address %p, pc %s+0x%llx, lr %s+0x%llx\n", sig, si->si_addr,
		f, (unsigned long long)off, lf, (unsigned long long)lroff);
	if (km_why[0]) fprintf(stderr, "kmem: %s\n", km_why);
	backtrace_from(uc->uc_mcontext->__ss.__fp);
	{	/* its registers, and its stack as it sees it and by the kernel's tables */
		__uint64_t *x = uc->uc_mcontext->__ss.__x;
		uint64_t sp = uc->uc_mcontext->__ss.__sp;
		for (int i = 0; i < 28; i += 4) fprintf(stderr, "  x%-2d %016llx %016llx %016llx %016llx\n", i, x[i], x[i + 1], x[i + 2], x[i + 3]);
		fprintf(stderr, "  x28 %016llx fp %016llx sp %016llx, processor %d, esr %x\n", x[28], uc->uc_mcontext->__ss.__fp, (unsigned long long)sp, kcpu_me()->no, esr);
		for (int i = -24; i < 200; i++) {
			uint64_t v = 0, t = 0; mach_vm_size_t got;
			int seen = mach_vm_read_overwrite(mach_task_self(), sp + i * 8LL, 8, (mach_vm_address_t)&v, &got) == KERN_SUCCESS, is = km_rw(sp + i * 8LL, &t, 8, 0);
			if (i > 7 && !v && !t) continue;
			fprintf(stderr, "  sp%+4d: %016llx %016llx%s%s %s\n", i * 8, (unsigned long long)v, (unsigned long long)t, seen ? "" : " (not mapped)", is ? "" : " (no page)", t >> 44 == 4 ? sym_at(t, &off) : "");
		}
		km_dump_walk(sp);
		uint64_t far = ktrap_last_far();
		fprintf(stderr, "  entries: of the stack %016llx, of its last exception's address %llx %016llx\n", (unsigned long long)km_entry(sp), (unsigned long long)far, (unsigned long long)km_entry(far));
	}
	others();
	report();
	_exit(71);
}

static int fault(siginfo_t *si, ucontext_t *uc, uint32_t *esr_, uint64_t *fault_va)
{
	uint64_t pc = uc->uc_mcontext->__ss.__pc, va = (uint64_t)si->si_addr;
	uint32_t esr = *esr_, ec = esr >> 26;
	int cm = (ec & ~1u) == 0x24 && (esr & (1u << 8)), data = (ec & ~1u) == 0x24, write = data && (esr & (1u << 6)) && !cm;
	/* the kernel's instruction there; `moved` if a branch to a stub is in its place */
	uint32_t insn = 0, moved = 0;
	int ours = is_copy_of_ours(pc);
	static uint64_t lost[KCPUS];	/* a group where the next exclusive load is to be done by hand */
	uint64_t *mylost = &lost[kcpu_me()->no];
	if (data && pc >= KM_KSEG0_BASE) { insn = *(uint32_t *)pc; uint32_t was = kfast_original(pc, insn); if (was != insn) moved = insn = was; }
	kemul_insn = moved;
	/* a file's data on its way into Windows' cache (CcNtMove): all of it now, from RAM to RAM. A mirror
	 * for each 16 KiB costs a signal and two system calls, and as much again when it is written to
	 * the disk. Not out of the cache: those mirrors stay, and the next read needs none of this */
	static uint64_t move, move_end;
	if (!move_end) {
		uint64_t o;
		move = move_end = sym("CcNtMove");
		while (move && (sym_at(move_end, &o), move_end - o == move)) move_end += 4;
		if (!move) move_end = 1;
	}
	uint64_t lr = uc->uc_mcontext->__ss.__lr;
	if (write && lr >= move && lr < move_end && uc->uc_mcontext->__ss.__x[3] >= KM_KSEG0_BASE && copy_for_kernel(uc, 8192)) return 1;
	int how = *mylost && (va & ~0x3FFFULL) == *mylost && data && !write && (insn & 0x3FC00000) == 0x08400000 && km_present(va) ? 2 : km_fault(va, write, !data);
	if (how == 1) return 1;
	if (how == 2) {
		if (cm) { slow_cm++; km_last_kind = 3; sample_fn(pc); uc->uc_mcontext->__ss.__pc = pc + 4; return 1; }
		kemul_fault_va = 0;
		if (data && copy_for_kernel(uc, 0)) return 1;
		if (ours) {	/* one of our copies, at a page that is not there: the kernel's, at its own routine */
			*fault_va = km_stopped_va;	/* (not always the one that faulted: the other page may be the one missing) */
			*esr_ = (esr & ~(1u << 6)) | (km_stopped_write ? 1u << 6 : 0);
			slow_failed++;
			return 0;
		}
		if (data && kemul_access(uc, kfast_off ? km_xlate : km_xlate_fast)) {
			if (kemul_lost_va && kcpu_count > 1) { *mylost = va & ~0x3FFFULL; km_unshare(va); }
			if (!kfast_off && !moved && km_is_code(pc)) kfast_note(pc, insn);
			note_slow(va, pc, uc->uc_mcontext->__ss.__lr, uc->uc_mcontext->__ss.__fp);
			return 1;
		}
		slow_failed++;
		/* an access that runs into a page that is not there: the kernel's to fix, at that page */
		if (kemul_fault_va) *fault_va = kemul_fault_va;
		else fprintf(stderr, "kemul: cannot do instruction 0x%08x\n", insn);
	}
	if (is_copy_of_ours(uc->uc_mcontext->__ss.__pc)) {	/* the kernel's fault, at its own routine */
		uint64_t p = uc->uc_mcontext->__ss.__pc;
		uc->uc_mcontext->__ss.__pc = p == (uint64_t)kfast_fill_bytes ? copy_fill : p == (uint64_t)kfast_copy_backward ? copy_bwd : copy_fwd;
	}
	return 0;
}

static void on_alarm(int sig, siginfo_t *si, void *ctx)
{
	(void)sig; (void)si;
	ucontext_t *uc = ctx;
	uint64_t o, lo;
	const char *f = sym_at(uc->uc_mcontext->__ss.__pc, &o), *l = sym_at(uc->uc_mcontext->__ss.__lr, &lo);
	fprintf(stderr, "kstart: timed out; pc %s+0x%llx, lr %s+0x%llx\n", f, (unsigned long long)o, l, (unsigned long long)lo);
	{	/* where the last interrupt came in, and the timer */
		uint64_t elr = *ksys_reg(KSYS_ENC(3, 0, 4, 0, 1)), eo;
		const char *e = sym_at(elr, &eo);
		fprintf(stderr, "kstart: last interrupt at %s+0x%llx; timer ctl %llx, deadline %lld ticks from now\n", e, (unsigned long long)eo,
			(unsigned long long)*ksys_reg(KSYS_ENC(3, 3, 14, 3, 1)), (long long)(*ksys_reg(KSYS_ENC(3, 3, 14, 3, 2)) - ksys_counter()));
	}
	backtrace_from(uc->uc_mcontext->__ss.__fp);
	others();
	report();
	_exit(73);
}

/* LIBEROXS_TIMES=1: when start-up reaches what, in ms since this process began */
static int times;
void kstart_time(const char *what)
{
	static double t0;
	if (!times) return;
	struct timeval now;
	if (!t0) {
		struct kinfo_proc p; size_t n = sizeof p;
		int q[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid() };
		if (sysctl(q, 4, &p, &n, NULL, 0)) return;
		t0 = (double)p.kp_proc.p_starttime.tv_sec * 1e3 + p.kp_proc.p_starttime.tv_usec / 1e3;
	}
	gettimeofday(&now, NULL);
	fprintf(stderr, "time: %7.1f ms  %s\n", (double)now.tv_sec * 1e3 + now.tv_usec / 1e3 - t0, what);
}
extern int ktrap_slow_ms;	/* ktrap.c */
static void on_program(uint64_t root)
{
	static uint64_t seen[512]; static int n;
	kcpu_lock();
	int known = 0;
	for (int i = 0; i < n; i++) known |= seen[i] == root;
	if (!known) {
		uint64_t thread = 0, process = 0; char name[16] = "?";
		km_rw(kcpu_pcr() + 0x988, &thread, 8, 0);
		km_rw(thread + 0x240, &process, 8, 0);
		km_rw(process + 0x328, name, 15, 0);
		name[15] = 0;
		if (n < 512) seen[n++] = root;
		kstart_time(name);
	}
	kcpu_unlock();
}

/* LIBEROXS_WAKES=SECONDS: from then on, which threads an idle Windows wakes for */
static struct { uint64_t thread, start; char name[16]; long n; } wakes[256];
static int nwakes;
static uint64_t wakes_from, wakes_freq;
static struct kirq_stats wakes_before;
static void on_wake(void)
{
	static int begun;
	if (ksys_counter() < wakes_from) return;
	kcpu_lock();
	if (!begun) { begun = 1; wakes_before = kirq_stats; }
	uint64_t thread = 0, process = 0;
	int i = 0;
	km_rw(kcpu_pcr() + 0x988, &thread, 8, 0);
	while (i < nwakes && wakes[i].thread != thread) i++;
	if (i == nwakes && nwakes < 256) {
		nwakes++;
		wakes[i].thread = thread;
		km_rw(thread + 0x240, &process, 8, 0);
		km_rw(process + 0x328, wakes[i].name, 15, 0);
	}
	if (i < 256) wakes[i].n++;
	kcpu_unlock();
}
static void print_wakes(void)
{
	double s = (double)(ksys_counter() - wakes_from) / (double)wakes_freq;
	fprintf(stderr, "wakes: %.0f a second by the timer, %.0f by others, over %.0f s; a program ran first:\n",
		(double)(kirq_stats.woken_timer - wakes_before.woken_timer) / s, (double)(kirq_stats.woken_other - wakes_before.woken_other) / s, s);
	for (int i = 0; i < nwakes; i++)
		if ((double)wakes[i].n / s >= .2) fprintf(stderr, "  %6.1f a second  %-15s thread %#llx\n", (double)wakes[i].n / s, wakes[i].name, (unsigned long long)wakes[i].thread);
}

static int on_brk(void *ctx, uint32_t imm)
{
	ucontext_t *uc = ctx;
	uint64_t pc = uc->uc_mcontext->__ss.__pc, off;
	if (imm == 0xf000 && !strcmp(sym_at(pc, &off), "KiThreadStartup")) {	/* the name only for this one */
		/* a thread's system routine returned: it is a user thread, about to
		 * leave for user mode (KiThreadStartup reads x18 there, which macOS
		 * has cleared). The host takes it to the VM. */
		uint64_t pcr = kcpu_pcr(), thread = 0, trap = 0, process = 0, upc = 0, usp = 0;
		char name[16] = "?";
		km_rw(pcr + 0x988, &thread, 8, 0);	/* PcCurrentThread */
		km_rw(thread + 0x88, &trap, 8, 0);	/* ThTrapFrame */
		km_rw(thread + 0x240, &process, 8, 0);	/* ThProcess */
		km_rw(process + 0x328, name, 15, 0);	/* EPROCESS ImageFileName (PsGetProcessImageFileName) */
		km_rw(trap + 0x148, &upc, 8, 0);	/* KTRAP_FRAME Pc */
		km_rw(trap + 0x98, &usp, 8, 0);	/* KTRAP_FRAME Sp */
		name[15] = 0;
		printf("user mode: a thread of %s starts, thread %#llx, pc %#llx, sp %#llx\n", name,
		       (unsigned long long)thread, (unsigned long long)upc, (unsigned long long)usp);
		if (getenv("LIBEROXS_VERBOSE")) {
			uint64_t base = sym("PspSystemDllBase"), entry = sym("PspSystemDllEntryPoint");
			fprintf(stderr, "kstart: PspSystemDllBase %#llx, PspSystemDllEntryPoint %#llx\n",
				(unsigned long long)(base ? *(uint64_t *)base : 0), (unsigned long long)(entry ? *(uint64_t *)entry : 0));
		}
		ktrap_thread_user(ctx, trap);
		return 1;
	}
	return ktrap_brk(ctx, imm);
}

/* the newest part of the kernel's print log (LIBEROXS_LOG=bytes, default 4096; 0 for none) */
static void show_log(void)
{
	const char *e = getenv("LIBEROXS_LOG");
	long want = e ? atol(e) : 4096;
	uint64_t pbuf = sym("KdPrintCircularBuffer"), pwr = sym("KdPrintWritePointer");
	uint64_t psize = sym("KdPrintBufferSize"), prc = sym("KdPrintRolloverCount");
	if (want <= 0 || !pbuf || !pwr || !psize || !prc) return;
	uint64_t buf = *(uint64_t *)pbuf, wr = *(uint64_t *)pwr;
	uint32_t size = *(uint32_t *)psize, rolled = *(uint32_t *)prc;
	if (!buf || !size) return;
	uint64_t off = wr - buf;
	if (off > size) off = 0;
	uint64_t have = rolled ? size : off;
	if ((uint64_t)want > have) want = have;
	static char out[8 << 20];	/* no malloc here: this runs in a signal handler */
	if ((uint64_t)want > sizeof out) want = sizeof out;
	for (long i = 0; i < want; i++) {
		uint64_t at = buf + (off + size - want + i) % size;
		if (!km_rw(at, &out[i], 1, 0)) out[i] = '?';
	}
	fprintf(stderr, "---- the kernel's log, last %ld bytes ----\n", want);
	fflush(stderr);
	for (long done = 0; done < want; ) { long n = write(2, out + done, want - done); if (n <= 0) break; done += n; }
	fprintf(stderr, "\n---- end of log ----\n");
}

static void report(void)
{
	kscreen_save();
	show_log();
	for (int k = 0; k < 6; k++) {	/* the busiest groups */
		int best = -1;
		for (int i = 0; i < 64; i++)
			if (slow[i].n > 0 && (best < 0 || slow[i].n > slow[best].n)) best = i;
		if (best < 0) break;
		char n[3][160];
		uint64_t v[3] = { slow[best].pc, slow[best].lr, slow[best].lr2 };
		for (int j = 0; j < 3; j++) {
			uint64_t o, mo; const char *f = sym_at(v[j], &o), *m = module_at(v[j], &mo);
			if (strcmp(m, "?") && strcmp(m, "ntoskrnl.exe")) snprintf(n[j], sizeof n[j], "%s+0x%llx", m, (unsigned long long)mo);
			else snprintf(n[j], sizeof n[j], "%s+0x%llx", f, (unsigned long long)o);
		}
		fprintf(stderr, "  slow: %ld at 0x%llx (first from %s < %s < %s)\n", slow[best].n, (unsigned long long)slow[best].g, n[0], n[1], n[2]);
		char pname[16] = "?";
		if (slow[best].proc) { km_rw(slow[best].proc + 0x328, pname, 15, 0); pname[15] = 0; }
		fprintf(stderr, "        its entries while busy (in %s):", pname);
		for (int i = 0; i < 4; i++) {
			uint64_t en = slow[best].e[i];
			if (en == ~0ULL) fprintf(stderr, " none"); else fprintf(stderr, " %016llx", (unsigned long long)en);
		}
		fprintf(stderr, "\n");
		slow[best].n = -slow[best].n;
	}
	for (int i = 0; i < 64; i++) if (slow[i].n < 0) slow[i].n = -slow[i].n;
	fprintf(stderr, "memory: %ld groups done access by access where the host's own memory is\n", km_stats.taken);
	fprintf(stderr, "memory: %ld flushes, %ld mirrors looked at\n", km_stats.flushes, km_stats.rechecked);
	if (km_stats.crowded) fprintf(stderr, "memory: %ld old mirrors went to make room\n", km_stats.crowded);
	fprintf(stderr, "memory: %ld copies and fills finished by the host, %ld MB\n", km_stats.bulk, km_stats.bulk_bytes >> 20);
	fprintf(stderr, "memory: accesses one by one: %ld in all, %ld where a group's pages are scattered, %ld where some are missing\n",
		km_stats.split, km_stats.split_scattered, km_stats.split_missing);
	km_region_report();
	report_samples();
	report_fns();
	{
		uint64_t h = sym("MiUmGroupHits"), m = sym("MiUmGroupMisses");
		if (h && m) fprintf(stderr, "memory: the kernel's frame choice: %lld pages next to their group, %lld not\n",
				    (long long)*(int64_t *)h, (long long)*(int64_t *)m);
		extern long km_drop_user, km_drop_kernel, km_sw0, km_sw1;
		fprintf(stderr, "memory: switches: %ld of TTBR0, %ld of TTBR1; mirrors dropped by them: %ld user, %ld kernel\n", km_sw0, km_sw1, km_drop_user, km_drop_kernel);
		const char *names[] = { "MmNonPagedPoolStart", "MmPagedPoolStart" };
		for (int i = 0; i < 2; i++) {
			uint64_t a = sym(names[i]);
			if (!a) continue;
			uint64_t v = *(uint64_t *)a;
			fprintf(stderr, "memory: %s 0x%llx, first entries:", names[i], (unsigned long long)v);
			for (int k = 0; k < 8; k++) fprintf(stderr, " %llx", (unsigned long long)(km_entry(v + k * 4096ULL) >> 12 & 0xfffffff));
			fprintf(stderr, "\n");
		}
	}
	if (km_fast_checked) fprintf(stderr, "check: %ld entries of the look-up table compared with the kernel's tables, %ld behind them for a moment\n", km_fast_checked, km_fast_behind);
	if (!kfast_off) fprintf(stderr, "looked up in place: %ld instructions (%ld could not be), %ld pages entered, %ld forgotten, %ld flushes, %ld switches (%ld to a new address space), %ld moved out of the way, %ld drivers' copy routines\n",
		kfast_stats.sites, kfast_stats.refused, kfast_stats.fills, kfast_stats.forgotten, kfast_stats.flushes, kfast_stats.switches, kfast_stats.fresh, kfast_stats.evicted, kfast_stats.copies);
	fprintf(stderr, "memory: %ld mirrored (%ld write/execute flips, %ld copies of code), %ld removed (%ld address-space switches), %ld pages dirtied, %ld TLBIs; %ld accesses done by the host (%ld unknown); %ld exceptions delivered, %ld resumed\n",
		km_stats.mirrored, km_stats.flips, km_stats.copies, km_stats.unmirrored, km_stats.switches, km_stats.dirtied, km_stats.tlbi, kemul_stats.done, kemul_stats.unknown,
		ktrap_stats.delivered, ktrap_stats.resumed);
	ksound_report();
	kgpu_report();
	kdisk_report();
	if (knet_stats.sent || knet_stats.received)
		fprintf(stderr, "net: %llu frames sent, %llu received, %llu dropped (queue full), %llu empty polls\n",
			(unsigned long long)knet_stats.sent, (unsigned long long)knet_stats.received,
			(unsigned long long)knet_stats.dropped, (unsigned long long)knet_stats.empty);
	{ extern long kcon_reads, kcon_read_bytes; fprintf(stderr, "console: %ld reads of the keyboard, %ld bytes\n", kcon_reads, kcon_read_bytes); }
	if (wakes_from) print_wakes();
	fprintf(stderr, "interrupts: %ld timer, %ld taken, %ld waited for the kernel's code; %.1f s asleep in WFI\nemulated: mrs %ld, msr %ld, msr #imm %ld, sys %ld, wfi %ld, eret %ld; debug prints %ld\n",
		kirq_stats.timer, kirq_stats.taken, kirq_stats.deferred, kirq_stats.slept_ns / 1e9,
		ksys_stats.mrs, ksys_stats.msr, ksys_stats.msr_imm, ksys_stats.sys, ksys_stats.wfi, ksys_stats.eret, ksys_stats.brk_print);
	fprintf(stderr, "user mode: %ld entries to the VM, %ld returns from the kernel; %ld system calls, %ld page faults, %ld other exceptions, "
		"%ld interrupts (%ld stops of the VM) (%ld as an exception was on its way)\n", kuser_stats.entries, ktrap_stats.to_user, kuser_stats.svc, kuser_stats.aborts,
		kuser_stats.other, kuser_stats.irqs, kuser_stats.kicks, kuser_stats.kicks_in_vector);
	fprintf(stderr, "user mode: the VM's TLB emptied at %ld entries, its I-cache too at %ld\n", kuser_stats.emptied_tlb, kuser_stats.emptied_all);
	fprintf(stderr, "user mode: the VM's counter set %ld times\n", kuser_stats.counter_set);
	if (kuser_stats.host_calls) fprintf(stderr, "user mode: %ld calls to the host (console)\n", kuser_stats.host_calls);
	if (kcpu_count > 1) fprintf(stderr, "processors: the lock taken %ld times, waited for %ld; %ld times another's look-ups waited for (%ld stops), %ld flushes of programs' processors at once\n",
		kcpu_stats.locks, kcpu_stats.slept, kcpu_stats.settled, kcpu_stats.stopped, kuser_stats.broadcasts);
	kuser_report();
	if (getenv("LIBEROXS_SYSCALLS")) modules();
}

/*
 * x64 programs are linked for 0x140000000, and some can go nowhere else, so
 * that piece of macOS's range is theirs (MI_LIBEROXS_IMAGE_START in the
 * kernel). macOS places this process at random and has something there about
 * one time in six: then start again, for another draw.
 */
static void reserve_images(char **argv)
{
	const char *e = getenv("LIBEROXS_DRAW");
	int draw = e ? atoi(e) : 0;
	char path[4096], n[16];
	uint32_t size = sizeof path;
	if (km_reserve_piece(0x0000000140000000ULL, 0x0000000150000000ULL)) { unsetenv("LIBEROXS_DRAW"); return; }
	if (draw < 40 && !_NSGetExecutablePath(path, &size)) {
		snprintf(n, sizeof n, "%d", draw + 1);
		setenv("LIBEROXS_DRAW", n, 1);
		execv(path, argv);
	}
	fprintf(stderr, "liberoxs: macOS keeps memory at 0x140000000, where programs go; cannot start\n");
	exit(1);
}

int main(int argc, char **argv)
{
	if (argc == 2 && !strcmp(argv[1], "helper")) return khelper_main();	/* ksandbox.c */
	const char *own = getenv("LIBEROXS_DISK"), *kept = getenv("LIBEROXS_DISK_KEEP");
	if (own && kept && atoi(kept) && !getenv("LIBEROXS_NOJOIN")) {	/* that Windows is running already? */
		int code = kterm_join(own);
		if (code >= 0) return code;
	}
	reserve_images(argv);
	if (argc < 3) { fprintf(stderr, "usage: kstart ntoskrnl.exe ntoskrnl.syms [step]\n"); return 2; }
	setvbuf(stdout, NULL, _IONBF, 0);
	if (!khelper_start()) return 1;	/* outside the sandbox: starts the window, the sound, the renderers */
	if ((times = getenv("LIBEROXS_TIMES") != NULL)) { kuser_on_program = on_program; ktrap_slow_ms = atoi(getenv("LIBEROXS_TIMES")) > 1 ? atoi(getenv("LIBEROXS_TIMES")) : 0; kstart_time("the host"); }
	if (getenv("LIBEROXS_WAKES")) {
		__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(wakes_freq));
		wakes_from = ksys_counter() + (uint64_t)atoi(getenv("LIBEROXS_WAKES")) * wakes_freq;
		kuser_on_wake = on_wake;
	}
	kcpu_init();
	kcpu_count = getenv("LIBEROXS_CPUS") ? atoi(getenv("LIBEROXS_CPUS")) : 2;
	if (kcpu_count < 1 || kcpu_count > KCPUS) { fprintf(stderr, "liberoxs: LIBEROXS_CPUS is 1 to %d\n", KCPUS); return 2; }
	/* programs' memory is looked up, not mapped here: with several processors each has another program's,
	 * and with one every switch between programs threw the mirrors away (LIBEROXS_USERMIRROR=1: the old way, one processor) */
	if (kcpu_count > 1 || !getenv("LIBEROXS_USERMIRROR")) setenv("LIBEROXS_NOUSERMIRROR", "1", 1);
	/* the terminal's standard output is the Windows console's alone (kcon.c);
	 * the host's own messages go to standard error */
	if (kcon_wanted() && !getenv("LIBEROXS_GUI")) kcon_init();
	if (knet_init() < 0) return 1;	/* the network: libslirp behind Windows' adapter */
	ksound_init();	/* the sound card: the Mac's speakers, or a file */
	if (kshare_init() < 0) return 1;	/* LIBEROXS_SHARE: a Mac folder as a drive */
	/* program addresses above the host's own memory: kept free of it (km_fault) */
	km_reserve_programs(0x0000008000000000ULL, 0x0000400000000000ULL);
	ksys_install();
	struct sigaction sa = { .sa_sigaction = on_segv, .sa_flags = SA_SIGINFO | SA_NODEFER | SA_ONSTACK };
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	struct sigaction al = { .sa_sigaction = on_alarm, .sa_flags = SA_SIGINFO | SA_ONSTACK };
	sigaction(SIGALRM, &al, NULL);
	alarm(getenv("LIBEROXS_TIMEOUT") ? atoi(getenv("LIBEROXS_TIMEOUT")) : 20);

	ksys_on_tlbi = getenv("LIBEROXS_CHECK") ? tlbi_checked : km_tlbi;
	ksys_on_msr = getenv("LIBEROXS_CHECK") ? msr_checked : km_msr;
	ksys_on_brk = on_brk;
	ksys_on_ic = km_ic;
	ksys_on_at = km_at;
	/* the CPU the kernel sees: an Apple core, with what this Mac's M-series has
	 * (sysctl hw.optional.arm): CSV2/CSV3 (no Meltdown, so no KVA shadow), DIT,
	 * LSE atomics, AES/SHA/CRC32; 48-bit physical addresses, 16-bit ASIDs, 4 KiB granule */
	*ksys_reg(KSYS_ENC(3, 0, 0, 0, 0)) = 0x611F0000ULL;	/* MIDR_EL1: implementer Apple */
	*ksys_reg(KSYS_ENC(3, 0, 0, 4, 0)) = (1ULL << 60) | (1ULL << 56) | (1ULL << 48) | 0x11;	/* ID_AA64PFR0_EL1 */
	*ksys_reg(KSYS_ENC(3, 0, 0, 6, 0)) = (2ULL << 20) | (1ULL << 16) | (1ULL << 12) | (1ULL << 8) | (2ULL << 4);	/* ID_AA64ISAR0_EL1 */
	*ksys_reg(KSYS_ENC(3, 0, 0, 7, 0)) = 5 | (2ULL << 4) | (1ULL << 20) | (0xFULL << 24);	/* ID_AA64MMFR0_EL1 */
	/* what a loader has set before the kernel, and what the VM runs with (kuser.c): programs see these in the registry */
	*ksys_reg(KSYS_ENC(3, 0, 1, 0, 0)) = 0x1005;	/* SCTLR_EL1: MMU and caches on */
	*ksys_reg(KSYS_ENC(3, 0, 10, 2, 0)) = 0x444400FF444400FFULL;	/* MAIR_EL1: ARM64_NT_MAIR_VALUE, kuser.c's NT_MAIR */
	*ksys_reg(KSYS_ENC(3, 0, 0, 5, 0)) = 0x00100106ULL;	/* ID_AA64DFR0_EL1: Armv8 debug, 2 breakpoints and watchpoints */
	ksys_caches();
	static liberoxs_boot boot;
	boot.Version = 10;
	ktime_zone_get(&boot.Zone);
	{	/* the clock: the Mac's local time, as a PC's clock holds it for Windows */
		struct timeval tv;
		struct tm tm;
		gettimeofday(&tv, NULL);
		__asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(boot.CounterAtTime));
		__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(boot.CounterFrequency));
		localtime_r(&tv.tv_sec, &tm);
		boot.LocalTime = ((uint64_t)(tv.tv_sec + tm.tm_gmtoff) + 11644473600ULL) * 10000000ULL + (uint64_t)tv.tv_usec * 10;
	}
	/* the boot disk (LIBEROXS_DISK, else the stock build's image; LIBEROXS_DISK=none for none),
	 * whose Windows volume goes into RAM as a boot loader's RAM disk does */
	char outdir[1024], default_disk[1100];
	snprintf(outdir, sizeof outdir, "%s", argv[1]);
	snprintf(outdir, sizeof outdir, "%s", dirname(dirname(outdir)));	/* the build: .../ntos/ntoskrnl.exe */
	snprintf(default_disk, sizeof default_disk, "%s/LiberNT.img", outdir);
	const char *disk = getenv("LIBEROXS_DISK");
	if (!disk) disk = default_disk;	/* the image of the same build as the kernel */
	/* LIBEROXS_DISK_KEEP=1: the volume in RAM is the file itself, so changes stay */
	int keep = getenv("LIBEROXS_DISK_KEEP") && !strcmp(getenv("LIBEROXS_DISK_KEEP"), "1");
	int disk_fd = strcmp(disk, "none") ? open(disk, keep ? O_RDWR : O_RDONLY) : -1;
	if (getenv("LIBEROXS_RAM") && atoll(getenv("LIBEROXS_RAM")) >= 256)
		RAM_BYTES = (uint64_t)atoll(getenv("LIBEROXS_RAM")) << 20;
	uint64_t disk_off = 0, disk_len = 0, disk_page = 0;	/* its first page in RAM */
	uint8_t *disk_hive = NULL;	/* the SYSTEM hive on it */
	uint64_t disk_hive_len = 0, disk_bytes = 0;
	int copy_fd = -1, copy_errno = 0;	/* a disk whose changes are dropped */
	int real_disk = 0, has_agent = 0;	/* has_agent: lxagent.exe is on it (not on one from before 24 December 2026) */
	/* one Windows for a disk: two would destroy it */
	if (kterm_claim >= 0) close(kterm_claim);
	if (disk_fd >= 0 && flock(disk_fd, (keep ? LOCK_EX : LOCK_SH) | LOCK_NB)) {
		char text[1200];
		snprintf(text, sizeof text, "a Windows is running on %s already; close it first", disk);
		kcon_say(text);
		return getenv("LIBEROXS_DOCK") ? ENDING : 1;
	}
	if (disk_fd >= 0) {
		fcntl(disk_fd, F_SETFD, FD_CLOEXEC);
		if (keep) {	/* for tools/liberoxs --envs and --stop: who runs it, and how */
			char mode[1100];
			snprintf(mode, sizeof mode, "%s.mode", disk);
			int m = open(mode, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
			FILE *f = m < 0 ? NULL : fdopen(m, "w");
			const char *run = getenv("LIBEROXS_RUN"), *apps = getenv("LIBEROXS_WINDOWS");
			if (f) {
				if (getenv("LIBEROXS_GUI")) signal(SIGUSR1, SIG_IGN);	/* until kscreen_init */
				fprintf(f, "%d %s\n", getpid(), !getenv("LIBEROXS_GUI") ? "terminal" : apps && atoi(apps) ? "apps" : run && *run ? "window" : "desktop");
				fclose(f);
			}
		}
		if (!keep) { copy_fd = throwaway(disk); copy_errno = errno; }
	}
	/* What is on the disk is Windows' programs' doing. From before it is read this process has only what it needs */
	kgpu_find(NULL, NULL);
	const char *why = ksandbox_enter(outdir, argv[2], disk, keep);
	if (why) { fprintf(stderr, "liberoxs: the sandbox: %s\n", why); return 1; }
	if (disk_fd >= 0) {
		struct stat st;
		fstat(disk_fd, &st);
		disk_bytes = st.st_size;
		find_volume(disk_fd, &disk_off, &disk_len);
		void *view = mmap(NULL, disk_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE, disk_fd, 0);
		if (view != MAP_FAILED) {
			uint64_t n;
			uint8_t *a = kntfs_read((uint8_t *)view + disk_off, disk_len, "Windows/System32/lxagent.exe", &n);
			has_agent = a != NULL;
			free(a);
			disk_hive = kntfs_system_hive((uint8_t *)view + disk_off, disk_len, &disk_hive_len);
			munmap(view, disk_bytes);
		}
		/* a Windows with the driver for it (lxdisk) has a hard disk; an older one's disk is put in RAM, as X: */
		real_disk = disk_off && disk_hive && memmem(disk_hive, disk_hive_len, "lxdisk", 6);
		/* one that was kept in memory and became a hard disk stays X: (tools/convert) */
		name_drive(real_disk && !memmem(disk_hive, disk_hive_len, "LiberoxsDriveX", 14) ? "C:" : "X:");
		if (!real_disk) RAM_BYTES += (disk_len + (2 << 20) - 1) & ~((2ULL << 20) - 1);
	} else if (strcmp(disk, "none"))
		fprintf(stderr, "kstart: no disk (%s: %s)\n", disk, strerror(errno));
	/* accesses that look their page up themselves: with programs' memory not mapped here, or to compare */
	kfast_off = getenv("LIBEROXS_FAST") ? !atoi(getenv("LIBEROXS_FAST")) : !getenv("LIBEROXS_NOUSERMIRROR");
	void *ram = km_init(RAM_FIRST_PAGE, RAM_BYTES / 4096);
	uint64_t gpu_bytes = kgpu_init(RAM_FIRST_PAGE + RAM_BYTES / 4096);	/* the Mac's GPU, for programs */
	if (real_disk) {
		if (!keep) {
			close(disk_fd);
			if ((disk_fd = copy_fd) < 0) { errno = copy_errno; perror(disk); return 1; }
		}
		uint32_t mbr[128];
		if (pread(disk_fd, mbr, 512, 0) != 512) { perror(disk); return 1; }
		memcpy(&boot.DiskSignature, (uint8_t *)mbr + 440, 4);
		for (int i = 0; i < 128; i++) boot.DiskCheckSum -= mbr[i];	/* with this the sector adds up to 0 */
		kdisk_start(disk_fd, disk_bytes, RAM_FIRST_PAGE, RAM_BYTES / 4096);
		boot.ArcBootDevice = "multi(0)disk(0)rdisk(0)partition(2)";
		printf("disk: %s, %llu MiB, %s\n", disk, (unsigned long long)(disk_bytes >> 20), keep ? "kept" : "changes are dropped at the end");
	} else if (disk_fd >= 0) {
		uint64_t pg = disk_page = km_take((disk_len + 4095) / 4096, 16, KM_DISK);
		if (keep && ((disk_off | disk_len) & 4095)) { fprintf(stderr, "kstart: %s: the volume is not page-aligned; it cannot be kept\n", disk); keep = 0; }
		if (keep) {
			if (!km_back_with_file(pg, disk_len / 4096, disk_fd, disk_off)) { perror(disk); return 1; }
		} else if (read_sparse(disk_fd, disk_off, disk_len, km_va(pg))) { perror(disk); return 1; }
		if (!keep) close(disk_fd);	/* open: the lock on it */
		boot.ArcBootDevice = "ramdisk(0)";
		printf(keep ? "disk: %s, volume at %llu MiB, %llu MiB, kept (changes are written to the file)\n"
			    : "disk: %s, volume at %llu MiB, %llu MiB, in RAM\n", disk,
		       (unsigned long long)(disk_off >> 20), (unsigned long long)(disk_len >> 20));
	}

	/* the language tables, first in RAM */
	{
		const char *nls = getenv("LIBEROXS_NLS");	/* folder with c_1252.nls, c_437.nls, l_intl.nls */
		const char *names[3] = { "c_1252.nls", "c_437.nls", "l_intl.nls" };
		void **to[3] = { &boot.NlsAnsi, &boot.NlsOem, &boot.NlsCase };
		uint8_t buf[1 << 20];
		if (!nls) nls = "build/nls";
		for (int i = 0; i < 3; i++) {
			char p[1024];
			snprintf(p, sizeof p, "%s/%s", nls, names[i]);
			uint64_t n = load_file(p, buf, sizeof buf);
			uint64_t pg = km_take(n / 4096, 1, KM_NLS);
			memcpy(km_va(pg), buf, n);
			*to[i] = km_va(pg);
		}
	}

	/* the SYSTEM hive, as a boot loader finds it: from Windows' own disk, so what
	 * Windows writes there stays (LIBEROXS_HIVE: this file instead). A volume it
	 * cannot be read from gets the build's */
	{
		const char *hive = getenv("LIBEROXS_HIVE");
		uint8_t *h = NULL;
		uint64_t n = 0;
		if (!hive && (h = disk_hive)) n = disk_hive_len;
		else if (!hive && disk_page)
			fprintf(stderr, "registry: no SYSTEM hive on the disk; using the build's\n");
		if (!h) {
			char built[1100];
			snprintf(built, sizeof built, "%s/boot/bootdata/preinstall/system", outdir);
			if (!hive) hive = built;
			FILE *f = fopen(hive, "rb");
			if (!f) { perror(hive); return 1; }
			fseek(f, 0, SEEK_END);
			n = ftell(f);
			rewind(f);
			if (!(h = malloc(n)) || fread(h, 1, n, f) != n) { perror(hive); return 1; }
			fclose(f);
		}
		uint64_t pg = km_take((n + 4095) / 4096, 1, KM_REGISTRY);
		memcpy(km_va(pg), h, n);
		free(h);
		boot.RegistryBase = km_va(pg);
		boot.RegistryLength = n;
		/* what winlogon does: with SetupType 1 it runs Setup\CmdLine, before any
		 * logon; with 0 it logs the user on. The hive keeps what an earlier run
		 * was given, so each run says what it wants. */
		if (getenv("LIBEROXS_GUI")) {
			/* how large Windows draws, in every hardware profile the disk has */
			uint32_t dpi;
			kscreen_size(&screen_w, &screen_h, &dpi);
			for (int set = 1; set <= 9; set++) for (int prof = 0; prof < 2; prof++) {
				char path[80];
				snprintf(path, sizeof path, "ControlSet00%d\\Hardware Profiles\\000%d\\Software\\Fonts", set, prof);
				kcon_dword(km_va(pg), n, path, "LogPixels", &dpi, 1);
			}
		}
		const char *run = NULL;
		uint32_t type = 1, unfinished = 1;
		if (!getenv("LIBEROXS_GUI")) {
			if (kcon_wanted()) run = "lxcon";	/* a program's console on this terminal (kcon.c) */
		} else if (!(run = getenv("LIBEROXS_RUN"))) {
			/* the desktop: Windows' own first-start setup once, then the user */
			kcon_setup_dword(km_va(pg), n, "SystemSetupInProgress", &unfinished, 0);
			run = "setup -mini";
			type = unfinished ? 1 : 0;
			fprintf(stderr, unfinished ? "logon: the first time: Windows sets itself up, then logs on\n" : "logon: the user of this disk\n");
		}
		else if (type && has_agent && strcmp(run, "setup -mini")) run = "lxagent -r";	/* it asks the host for the program (kcon.c) */
		/* a long command does not fit in the hive's cell: lxcon asks the host for it (kcon.c) */
		if (run && !kcon_set_setup_cmdline(km_va(pg), n, run)) run = kcon_set_setup_cmdline(km_va(pg), n, "lxcon") ? "lxcon" : run;
		if (run && (!kcon_set_setup_cmdline(km_va(pg), n, run) || !kcon_setup_dword(km_va(pg), n, "SetupType", &type, 1)))
			fprintf(stderr, "registry: Setup in the SYSTEM hive could not be set to run %s\n", run);
	}

	/* KUSER_SHARED_DATA: one page in RAM, mapped in the boot tables like a loader
	 * would; with the three pages after it, so that macOS can mirror the 16 KiB */
	uint64_t shared = km_take(4, 4, KM_DATA);

	boot.SmbiosPage = km_take(1, 1, KM_DATA);
	ksmbios_fill(km_va(boot.SmbiosPage), boot.SmbiosPage << 12, kcpu_count, RAM_BYTES);

	/* LIBEROXS_GUI: a framebuffer in RAM, described to the kernel as the
	 * firmware's (UEFI GOP); LiberNT's Basic Display driver draws into it
	 * and the host shows it (kscreen.c) */
	if (getenv("LIBEROXS_GUI")) {
		uint32_t w = screen_w, h = screen_h;
		uint64_t bytes = kscreen_bytes();	/* room for the largest; macOS gives memory only to what is used */
		uint64_t pg = km_take((bytes + 4095) / 4096, 4, KM_SCREEN);
		boot.ScreenPage = pg;
		boot.ScreenWidth = w;
		boot.ScreenHeight = h;
		kscreen_init(km_va(pg), w, h, bytes);
	}
	kscreen_events();
	if (own && kept && atoi(kept) && kcon_wanted()) kterm_serve(own);	/* other terminals may join */
	if (getenv("LIBEROXS_GUI") && !getenv("LIBEROXS_VERBOSE") && isatty(2)) { kcon_log(2); if (isatty(1)) dup2(2, 1); }

	/* the boot page tables */
	km_build_tables();
	for (int i = 0; i < 4; i++) km_map(SHARED_DATA + i * 4096ULL, shared + i, KM_KERNEL_RW);

	/* the kernel itself, in RAM: at its KSEG0 address, as LiberNT's loader puts it */
	uint64_t ksize = pe_size(argv[1]);
	if (!ksize) { fprintf(stderr, "kstart: %s is not a PE image\n", argv[1]); return 1; }
	uint64_t kpage = km_take((ksize + 4095) / 4096, 512, KM_CODE);
	if (pe_load_into(&k, argv[1], (uint64_t)km_va(kpage), 1)) return 1;
	/* the HAL and the boot drivers, from the same build as the kernel */
	{
		const char *out = outdir;
		char path[1200];
		kl_module *km = kload_add_loaded(&k, "ntoskrnl.exe");
		trap_image = &km->img;
		km->first_page = kpage;
		static const struct { const char *file, *name, *service, *group; int with; /* 1: the real disk only, 2: the RAM disk only */ } mods[] = {
			{ "hal/halarm/hal.dll", "hal.dll", NULL, NULL },
			{ "drivers/base/bootvid/bootvid.dll", "bootvid.dll", NULL, NULL },
			{ "drivers/base/kdrosdbg/kdcom.dll", "kdcom.dll", NULL, NULL },
			{ "drivers/storage/mountmgr/mountmgr.sys", "mountmgr.sys", "MountMgr", "System Bus Extender" },
			{ "drivers/storage/partmgr/partmgr.sys", "partmgr.sys", "partmgr", "System Bus Extender", 1 },
			{ "drivers/storage/port/storport/storport.sys", "storport.sys", "storport", "SCSI Miniport", 1 },
			{ "drivers/storage/port/lxdisk/lxdisk.sys", "lxdisk.sys", "lxdisk", "SCSI Miniport", 1 },
			{ "drivers/storage/class/classpnp/classpnp.sys", "classpnp.sys", "", NULL, 1 },
			{ "drivers/storage/class/disk/disk.sys", "disk.sys", "Disk", "SCSI Class", 1 },
			{ "drivers/storage/class/ramdisk/ramdisk.sys", "ramdisk.sys", "RamDisk", NULL, 2 },
			{ "drivers/filesystems/ntfs_new/ntfs.sys", "ntfs.sys", "Ntfs", "Boot File System" },
			/* the file system filters' manager, and what answers \\server paths: Start 0 too */
			{ "drivers/filters/fltmgr/fltmgr.sys", "fltmgr.sys", "fltmgr", "FSFilter Infrastructure" },
			{ "drivers/filesystems/mup/mup.sys", "mup.sys", "Mup", "Network" },
			/* boot drivers (Start 0) whose DriverEntry others rely on: loaded later as
			 * a mere import, ndis.sys would never set up its lists. TODO: every Start 0
			 * service in the hive, as a boot loader does (plan 3.x). */
			{ "drivers/network/ndis/ndis.sys", "ndis.sys", "Ndis", "NDIS Wrapper" },
			{ "drivers/network/netio/netio.sys", "netio.sys", "Netio", "NDIS Wrapper" },
			/* \Device\KsecDD: the seed of every process's random numbers
			 * (RtlGenRandom, BCryptGenRandom; .NET needs them) */
			{ "drivers/crypto/ksecdd/ksecdd.sys", "ksecdd.sys", "ksecdd", "Base" },
		};
		int nmods = boot.ArcBootDevice ? (int)(sizeof mods / sizeof mods[0]) : 3;
		for (int i = 0; i < nmods; i++) {
			char rel[96];
			if (mods[i].with && mods[i].with != (real_disk ? 1 : 2)) continue;
			snprintf(path, sizeof path, "%s/%s", out, mods[i].file);
			snprintf(rel, sizeof rel, "system32\\%s%s", mods[i].service ? "drivers\\" : "", mods[i].name);
			if (!kload_file(path, mods[i].name, rel, mods[i].service, mods[i].group, mods[i].service ? KM_DRIVER : KM_HAL))
				return 1;
		}
		for (int i = 0; i < kl_count; i++)	/* the kernel's imports too, before its code is read-only */
			if (kload_bind(&kl_modules[i], import_trap)) return 1;
		load_syms(argv[2]);
		if (!getenv("LIBEROXS_NOPATCH")) {	/* (to compare) */
			kpatch_vars v = { sym("KiArm64EmptyUserRootPhysical") };
			long n = 0;
			for (int i = 0; i < kl_count && v.empty_root; i++) {
				pe_image *m = &kl_modules[i].img;
				for (uint32_t j = 0; j < m->nsections; j++)
					if (m->sections[j].flags & 0x20000000)
						n += kpatch_code((uint32_t *)(m->base + m->sections[j].va), m->sections[j].size, &v);
			}
			kpatch_done();
			fprintf(stderr, "code: %ld privileged instructions need no trap\n", n);
		}
		km_roots = (volatile uint64_t *)sym("KiLiberoxsRoots");
		km_empty_root = (volatile uint64_t *)sym("KiArm64EmptyUserRootPhysical");
		for (int i = 1; i < kl_count; i++)
			if (kload_protect(&kl_modules[i])) return 1;
		for (int i = 1; i < kl_count && i - 1 < KL_MAX; i++) {
			kl_module *m = &kl_modules[i];
			__typeof__(boot.Modules[0]) *b = &boot.Modules[boot.ModuleCount++];
			b->Base = (uint64_t)m->img.base;
			b->Size = m->img.size;
			b->Entry = m->img.entry;
			snprintf(b->BaseName, sizeof b->BaseName, "%s", m->base_name);
			snprintf(b->FilePath, sizeof b->FilePath, "%s", m->file_path);
			snprintf(b->Service, sizeof b->Service, "%s", m->service);
			snprintf(b->Group, sizeof b->Group, "%s", m->group);
			printf("%s at %p\n", m->base_name, m->img.base);
		}
	}
	if (!kfast_off) {
		copy_fwd = copy_entry("LxCopyForward", kfast_copy_forward);
		copy_bwd = copy_entry("LxCopyBackward", kfast_copy_backward);
		copy_fill = copy_entry("LxFill", kfast_fill_bytes);
		kfast_start();
		kfast_rooms = (const volatile uint64_t (*)[2])sym("MiUmHostRoom");
	}
	*(uint32_t *)sym("KeBugCheckEx") = KSYS_BRK_BUGCHECK;	/* before the code goes read-only */
	*(uint32_t *)sym("KdbPrompt") = KSYS_BRK_DEBUGGER;
	uint32_t *trap_return = (uint32_t *)sym("KiTrapReturn");	/* it reads x18: the host returns to user mode instead */
	trap_return[0] = 0x58000050;	/* ldr x16, .+8; br x16; and the address */
	trap_return[1] = 0xD61F0200;
	memcpy(&trap_return[2], &(uint64_t){ (uint64_t)kx_trap_return }, 8);
	ksys_on_bugcheck = on_bugcheck;
	if (pe_protect(&k)) { perror("protect"); return 1; }
	for (uint32_t i = 0; i < k.nsections; i++) {	/* and the same in the boot tables */
		struct pe_section *sc = &k.sections[i];
		uint64_t first = kpage + sc->va / 4096, n = (sc->size + 4095) / 4096;
		if (sc->flags & 0x20000000) km_set_kseg0(first, n, KM_KERNEL_RX);	/* IMAGE_SCN_MEM_EXECUTE */
		else if (!(sc->flags & 0x80000000)) km_set_kseg0(first, n, KM_KERNEL_RO);	/* not MEM_WRITE */
	}
	printf("ntoskrnl.exe at %p (%ld relocations), RAM %llu MiB at %p, %d symbols\n",
	       k.base, k.relocs_applied, RAM_BYTES >> 20, ram, nsyms);

	if (!kfast_off) {	/* all code private, so that it can be changed; and no page of RAM is ever code here */
		for (int i = 0; i < kl_count; i++) {
			pe_image *m = &kl_modules[i].img;
			for (uint32_t j = 0; j < m->nsections; j++)
				if (m->sections[j].flags & 0x20000000)
					km_private_code((uint64_t)m->base + m->sections[j].va, (uint64_t)m->base + m->sections[j].va + m->sections[j].size);
		}
		uint64_t pages = 512, at = km_take(pages, 4, KM_CODE);
		km_set_kseg0(at, pages, KM_KERNEL_RX);
		km_private_code((uint64_t)km_va(at), (uint64_t)km_va(at + pages));
		kfast_arena((uint64_t)km_va(at), pages * 4096);
	}

	*(uint64_t *)sym("KeArm64CurrentPcr") = kcpu_pcr();	/* zeroes, until KiInitializeSystem installs its own */

	boot.RamBase = (uint64_t)ram;
	boot.RamFirstPage = RAM_FIRST_PAGE;
	boot.RamPageCount = RAM_BYTES / 4096;
	boot.KernelBase = (uint64_t)k.base;
	boot.KernelSize = k.size;
	boot.KernelEntry = k.entry;
	boot.LoadOptions = getenv("LIBEROXS_OPTIONS") ? getenv("LIBEROXS_OPTIONS") : "NOEXECUTE=OPTIN";	/* as Windows has it */
	ktrap_verbose = getenv("LIBEROXS_VERBOSE") != NULL;
	boot.RunCount = km_runs(boot.Runs, KM_RUNS);
	for (uint32_t i = 0; i < boot.RunCount; i++)
		printf("  RAM 0x%09llx-0x%09llx %s\n", (unsigned long long)boot.Runs[i].base_page << 12,
		       (unsigned long long)(boot.Runs[i].base_page + boot.Runs[i].page_count) << 12,
		       (const char *[]){ "free", "kernel code", "loader data", "NLS", "registry", "HAL", "boot driver", "disk", "screen" }[boot.Runs[i].type]);
	kirq_start(&(kirq_targets){
		.pending = (volatile uint32_t *)sym("LiberoxsPending"),
		.enabled = (volatile uint32_t *)sym("LiberoxsEnabled"),
		.vector = sym("KiArm64PermVectorIrqSpx_Handler"),
		.code_lo = KM_KSEG0_BASE + (RAM_FIRST_PAGE << 12), .code_hi = KM_KSEG0_BASE + (RAM_FIRST_PAGE << 12) + RAM_BYTES,
		.own_pending = (volatile uint32_t *)sym("LiberoxsOwnPending"),
		.own_enabled = (volatile uint32_t *)sym("LiberoxsOwnEnabled"),
	});
	if (!sym("LiberoxsOwnPending")) { fprintf(stderr, "kstart: the kernel is older than this program\n"); return 1; }	/* (they share the processors' blocks: lxdaif.h) */
	kx_targets.handler = sym("KiLiberoxsSyncEntry");	/* into KiArm64HandleSynchronousException, unwindably */
	if (!kx_targets.handler) { fprintf(stderr, "kstart: the kernel has no KiLiberoxsSyncEntry\n"); return 1; }
	kx_targets.restore_irql = sym("KiRestoreTrapFrameIrql");
	kx_targets.thread_startup_exit = sym("KiArm64ThreadStartupExit");
	kx_targets.irq_dispatch = sym("KiArm64InterruptDispatchOnIsrStack");
	kx_targets.irq_save_debug = sym("KiArm64SaveIrqUserDebugState");
	kx_targets.irq_load_debug = sym("KiArm64LoadIrqUserDebugState");
	kuser_verbose = getenv("LIBEROXS_VERBOSE") != NULL;
	km_explain = ktrap_verbose;
	if (strcmp(getenv("LIBEROXS_VM") ? getenv("LIBEROXS_VM") : "", "none") &&
	    kuser_init(kfast_off ? ram : (void *)(KM_PHYS_MAP + (RAM_FIRST_PAGE << 12)), RAM_FIRST_PAGE << 12, RAM_BYTES) && gpu_bytes)
		kuser_map(km_va(KGPU_PAGE), KGPU_PAGE << 12, gpu_bytes);
	void (*start)(liberoxs_boot *) = (void *)sym("LiberoxsStartKernel");
	atexit(report);
	start(&boot);
	printf("LiberoxsStartKernel returned\n");
	return 0;
}

void kstart_backtrace(uint64_t fp) { backtrace_from(fp); }
