/*
 * hvf-trap: linoxs milestone M1, a standalone HVF trap prototype.
 *
 * One VM, one vCPU (topology A). A static aarch64 Linux ELF runs at EL0 under
 * host-built stage-1 tables; every EL0 exception goes through the EL1 shim
 * (src/shim.S) to the host with `hvc #2`, and back with `eret`. No Linux kernel
 * is involved: syscalls are stubs, page faults are served from a trivial VMA
 * list. See README.md.
 *
 * Usage:
 *   hvf-trap [options] prog [args...]   run a static aarch64 Linux ELF
 *   hvf-trap --floor N                  bare VM exit/entry loop, N exits
 *   hvf-trap --native N                 macOS getppid() loop, for reference
 * Options:
 *   --stats        exit counts on stderr when the program ends
 *   --bench        time every getppid trap; print the distribution
 *   --trace        print every VM exit
 *   --ram MiB      guest RAM size (default 256)
 *   --regs gpr|all copy the full register frame out and back on every syscall
 *                  (gpr: x0-x30 and EL0 system state; all: also FP/SIMD)
 *   --shim plain|framed|framed-fp
 *                  plain (default): EL0 registers stay in the vCPU, the host
 *                  uses hv_vcpu_get/set_reg. framed: the shim saves the frame
 *                  to guest RAM and restores it; framed-fp also saves FP/SIMD.
 *   --skip-tlbi    never invalidate the TLB (negative test for tests/guest/tlb)
 */
#include <mach/mach.h>
#include <sys/mman.h>
#include <Hypervisor/Hypervisor.h>
#include <errno.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <sys/qos.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "s1pt.h"
#include "shim_abi.h"

#define PAGE S1_PAGE

static void die(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fputs("hvf-trap: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
	exit(125);
}

#define HV(x)                                                                \
	do {                                                                 \
		hv_return_t r_ = (x);                                        \
		if (r_ != HV_SUCCESS)                                        \
			die("%s returned 0x%x", #x, (unsigned)r_);           \
	} while (0)

/* ------------------------------------------------------------------ */
/* Guest physical memory: one region, a 4 KiB page allocator.          */

#define RAM_IPA 0x40000000ULL

static struct {
	uint8_t *host;
	uint64_t size;
	uint64_t bump;		/* next never-used offset */
	uint64_t *free;		/* stack of freed PAs */
	uint64_t nfree, cap;
	uint64_t in_use, peak;
} ram;

static inline void *gpa_ptr(uint64_t pa)
{
	if (pa < RAM_IPA || pa - RAM_IPA >= ram.size)
		die("guest PA 0x%llx outside RAM", pa);
	return ram.host + (pa - RAM_IPA);
}

static uint64_t page_alloc(void)
{
	uint64_t pa;
	if (ram.nfree)
		pa = ram.free[--ram.nfree];
	else if (ram.bump + PAGE <= ram.size)
		pa = RAM_IPA + (ram.bump += PAGE) - PAGE;
	else
		return 0;
	memset(gpa_ptr(pa), 0, PAGE);
	if (++ram.in_use > ram.peak)
		ram.peak = ram.in_use;
	return pa;
}

static void page_free(uint64_t pa)
{
	if (ram.nfree == ram.cap) {
		ram.cap = ram.cap ? ram.cap * 2 : 1024;
		ram.free = realloc(ram.free, ram.cap * sizeof *ram.free);
	}
	ram.free[ram.nfree++] = pa;
	ram.in_use--;
}

static void *mem_ptr(void *ctx, uint64_t pa) { (void)ctx; return gpa_ptr(pa); }
static uint64_t mem_alloc(void *ctx) { (void)ctx; return page_alloc(); }
static void mem_free(void *ctx, uint64_t pa) { (void)ctx; page_free(pa); }
static const s1pt_mem ram_ops = { NULL, mem_ptr, mem_alloc, mem_free };

/* ------------------------------------------------------------------ */
/* Shim                                                                 */

extern const uint8_t shim_blob[], shim_blob_end[];
extern const uint64_t shim_off_eret, shim_off_tlbi, shim_off_floor, shim_off_mailbox,
	shim_off_vectors_framed;

#define SHIM_VA 0xffffffffffe00000ULL	/* TTBR1, EL1 only */

static struct {
	uint64_t pa;		/* first page */
	uint64_t *mailbox;	/* host view */
	uint8_t *frame;		/* host view of the framed vectors' register frame */
	uint64_t frame_va;
	s1pt pt;		/* TTBR1 tables: the shim only */
} shim;

static void shim_install(void)
{
	size_t len = (size_t)(shim_blob_end - shim_blob);
	if (len != SHIM_PAGES * PAGE)
		die("shim blob is %zu bytes, expected %llu", len, SHIM_PAGES * PAGE);
	/* contiguous pages: the allocator is a bump allocator at this point */
	shim.pa = page_alloc();
	for (int i = 1; i < SHIM_PAGES; i++)
		if (page_alloc() != shim.pa + i * PAGE)
			die("shim pages not contiguous");
	memcpy(gpa_ptr(shim.pa), shim_blob, len);
	sys_icache_invalidate(gpa_ptr(shim.pa), SHIM_CODE_PAGES * PAGE);
	shim.mailbox = (uint64_t *)((uint8_t *)gpa_ptr(shim.pa) + shim_off_mailbox);
	shim.frame_va = SHIM_VA + SHIM_PAGES * PAGE - FRAME_SIZE;
	shim.frame = (uint8_t *)gpa_ptr(shim.pa) + (shim.frame_va - SHIM_VA);
	const uint64_t code = SHIM_CODE_PAGES * PAGE;
	if (s1pt_init(&shim.pt, &ram_ops, 48) ||
	    s1pt_map(&shim.pt, SHIM_VA, shim.pa, code, S1_KERN_RX) ||
	    s1pt_map(&shim.pt, SHIM_VA + code, shim.pa + code, SHIM_PAGES * PAGE - code, S1_KERN_RW))
		die("shim mapping failed");
}

/* ------------------------------------------------------------------ */
/* The one process: address space, VMAs, TLB queue                      */

#define ASID 1ULL
#define STACK_TOP 0x0000fffffffff000ULL
#define STACK_MAX (8ULL << 20)
#define MMAP_BASE 0x0000100000000000ULL
#define MAX_VMAS 256

enum { V_R = 1, V_W = 2, V_X = 4 };

typedef struct vma {
	uint64_t start, end;
	int prot;
	const char *what;
} vma;

static struct {
	s1pt pt;
	vma vmas[MAX_VMAS];
	int nvma;
	uint64_t mmap_next;
	/* pending TLB invalidations, applied by the shim before the next eret */
	uint64_t tlbq[TLBQ_MAX][2];
	int ntlb;
	bool tlb_all;
} proc;

static uint64_t attrs_for(int prot)
{
	if (prot & V_X)
		return (prot & V_W) ? S1_USER_RWX : S1_USER_RX;
	return (prot & V_W) ? S1_USER_RW : S1_USER_RO;
}

static vma *vma_find(uint64_t va)
{
	for (int i = 0; i < proc.nvma; i++)
		if (va >= proc.vmas[i].start && va < proc.vmas[i].end)
			return &proc.vmas[i];
	return NULL;
}

static void vma_add(uint64_t start, uint64_t end, int prot, const char *what)
{
	if (proc.nvma == MAX_VMAS)
		die("too many VMAs");
	proc.vmas[proc.nvma++] = (vma){ start, end, prot, what };
}

static void tlb_queue_page(void *arg, uint64_t va, uint64_t desc)
{
	(void)arg;
	page_free(desc & S1_ADDR_MASK);
	if (proc.ntlb == TLBQ_MAX)
		proc.tlb_all = true;
	if (proc.tlb_all)
		return;
	proc.tlbq[proc.ntlb][0] = 1;	/* vae1is */
	proc.tlbq[proc.ntlb][1] = ASID << 48 | (va >> 12 & 0xfffffffffffULL);
	proc.ntlb++;
}

/* Drop pages in [start, end): free them and queue TLB invalidation. */
static void drop_pages(uint64_t start, uint64_t end)
{
	s1pt_unmap(&proc.pt, start, end - start, tlb_queue_page, NULL);
}

/* Remove [start, end) from the VMA list, splitting where needed. */
static void vma_remove(uint64_t start, uint64_t end)
{
	for (int i = 0; i < proc.nvma; i++) {
		vma *v = &proc.vmas[i];
		if (v->end <= start || v->start >= end)
			continue;
		if (v->start < start && v->end > end) {
			vma tail = *v;
			tail.start = end;
			v->end = start;
			vma_add(tail.start, tail.end, tail.prot, tail.what);
		} else if (v->start < start) {
			v->end = start;
		} else if (v->end > end) {
			v->start = end;
		} else {
			proc.vmas[i--] = proc.vmas[--proc.nvma];
		}
	}
	drop_pages(start, end);
}

/* Copy bytes into the address space through the tables (pages must exist). */
static void copy_to_user(uint64_t va, const void *src, uint64_t len)
{
	const uint8_t *s = src;
	while (len) {
		uint64_t d = s1pt_lookup(&proc.pt, va);
		if (!d)
			die("copy_to_user: 0x%llx not mapped", va);
		uint64_t n = PAGE - (va & (PAGE - 1));
		if (n > len)
			n = len;
		memcpy((uint8_t *)gpa_ptr(d & S1_ADDR_MASK) + (va & (PAGE - 1)), s, n);
		va += n, s += n, len -= n;
	}
}

static bool copy_from_user(void *dst, uint64_t va, uint64_t len)
{
	uint8_t *p = dst;
	while (len) {
		uint64_t d = s1pt_lookup(&proc.pt, va);
		if (!d)
			return false;
		uint64_t n = PAGE - (va & (PAGE - 1));
		if (n > len)
			n = len;
		memcpy(p, (uint8_t *)gpa_ptr(d & S1_ADDR_MASK) + (va & (PAGE - 1)), n);
		va += n, p += n, len -= n;
	}
	return true;
}

/* Map a fresh zero page at va (page aligned) with the VMA's protection. */
static bool map_zero_page(uint64_t va, int prot)
{
	uint64_t pa = page_alloc();
	if (!pa)
		return false;
	if (s1pt_map(&proc.pt, va, pa, PAGE, attrs_for(prot)))
		die("map 0x%llx failed", va);
	return true;
}

/* ------------------------------------------------------------------ */
/* ELF loader: static aarch64 ET_EXEC                                   */

#define PT_LOAD 1
#define PF_X 1
#define PF_W 2
#define PF_R 4

typedef struct {
	uint8_t ident[16];
	uint16_t type, machine;
	uint32_t version;
	uint64_t entry, phoff, shoff;
	uint32_t flags;
	uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} Elf64_Ehdr;

typedef struct {
	uint32_t type, flags;
	uint64_t offset, vaddr, paddr, filesz, memsz, align;
} Elf64_Phdr;

static uint64_t load_elf(const char *path, uint64_t *brk_out)
{
	int fd = open(path, O_RDONLY);
	struct stat st;
	if (fd < 0 || fstat(fd, &st) < 0)
		die("%s: %s", path, strerror(errno));
	uint8_t *f = malloc((size_t)st.st_size);
	if (read(fd, f, (size_t)st.st_size) != st.st_size)
		die("%s: short read", path);
	close(fd);

	Elf64_Ehdr *eh = (Elf64_Ehdr *)f;
	if ((size_t)st.st_size < sizeof *eh || memcmp(eh->ident, "\177ELF", 4) ||
	    eh->ident[4] != 2 || eh->ident[5] != 1)
		die("%s: not a 64-bit little-endian ELF", path);
	if (eh->machine != 183)
		die("%s: not aarch64", path);
	if (eh->type != 2)
		die("%s: ELF type %u; only static ET_EXEC is supported (no static-pie)", path, eh->type);
	if (eh->phentsize != sizeof(Elf64_Phdr) ||
	    eh->phoff + (uint64_t)eh->phnum * sizeof(Elf64_Phdr) > (uint64_t)st.st_size)
		die("%s: bad program headers", path);

	uint64_t brk = 0;
	for (int i = 0; i < eh->phnum; i++) {
		Elf64_Phdr *ph = (Elf64_Phdr *)(f + eh->phoff) + i;
		if (ph->type == 3 /* PT_INTERP */)
			die("%s: dynamically linked (PT_INTERP); only static binaries", path);
		if (ph->type != PT_LOAD || ph->memsz == 0)
			continue;
		if (ph->filesz > ph->memsz || ph->offset + ph->filesz > (uint64_t)st.st_size)
			die("%s: bad PT_LOAD", path);
		int prot = (ph->flags & PF_R ? V_R : 0) | (ph->flags & PF_W ? V_W : 0) |
			   (ph->flags & PF_X ? V_X : 0);
		uint64_t start = ph->vaddr & ~(PAGE - 1);
		uint64_t end = (ph->vaddr + ph->memsz + PAGE - 1) & ~(PAGE - 1);
		for (uint64_t va = start; va < end; va += PAGE) {
			uint64_t d = s1pt_lookup(&proc.pt, va);
			if (d) {
				/* page shared with the previous segment: widen its permissions */
				vma *v = vma_find(va);
				int p = (v ? v->prot : 0) | prot;
				s1pt_unmap(&proc.pt, va, PAGE, NULL, NULL);
				s1pt_map(&proc.pt, va, d & S1_ADDR_MASK, PAGE, attrs_for(p));
			} else if (!map_zero_page(va, prot)) {
				die("out of guest RAM loading %s", path);
			}
		}
		copy_to_user(ph->vaddr, f + ph->offset, ph->filesz);
		if (prot & V_X)
			for (uint64_t va = start; va < end; va += PAGE)
				sys_icache_invalidate(
					gpa_ptr(s1pt_lookup(&proc.pt, va) & S1_ADDR_MASK), PAGE);
		vma_add(start, end, prot, "elf");
		if (end > brk)
			brk = end;
	}
	*brk_out = brk;
	uint64_t entry = eh->entry;
	free(f);
	return entry;
}

/* Initial stack per the Linux aarch64 ABI: argc, argv, NULL, envp NULL, auxv. */
static uint64_t setup_stack(int argc, char **argv)
{
	const uint64_t eager = 4 * PAGE;
	vma_add(STACK_TOP - STACK_MAX, STACK_TOP, V_R | V_W, "stack");
	for (uint64_t va = STACK_TOP - eager; va < STACK_TOP; va += PAGE)
		if (!map_zero_page(va, V_R | V_W))
			die("out of guest RAM for the stack");

	uint64_t sp = STACK_TOP;
	uint64_t *ptrs = calloc((size_t)argc + 1, sizeof *ptrs);
	for (int i = argc - 1; i >= 0; i--) {
		size_t n = strlen(argv[i]) + 1;
		sp -= n;
		copy_to_user(sp, argv[i], n);
		ptrs[i] = sp;
	}
	uint8_t rnd[16];
	arc4random_buf(rnd, sizeof rnd);
	sp -= 16;
	copy_to_user(sp, rnd, 16);
	uint64_t at_random = sp;

	enum { AT_NULL = 0, AT_PAGESZ = 6, AT_ENTRY = 9, AT_RANDOM = 25 };
	uint64_t auxv[] = { AT_PAGESZ, PAGE, AT_RANDOM, at_random, AT_NULL, 0 };
	uint64_t words = 1 + (uint64_t)argc + 1 + 1 + sizeof auxv / 8;
	sp = (sp - words * 8) & ~15ULL;
	if (STACK_TOP - sp > eager)
		die("arguments too large");
	uint64_t p = sp, v = (uint64_t)argc, z = 0;
	copy_to_user(p, &v, 8), p += 8;
	copy_to_user(p, ptrs, 8 * (uint64_t)argc), p += 8 * (uint64_t)argc;
	copy_to_user(p, &z, 8), p += 8;		/* argv NULL */
	copy_to_user(p, &z, 8), p += 8;		/* envp NULL */
	copy_to_user(p, auxv, sizeof auxv);
	free(ptrs);
	return sp;
}

/* ------------------------------------------------------------------ */
/* vCPU                                                                 */

static hv_vcpu_t vcpu;
static hv_vcpu_exit_t *vexit;

static inline uint64_t reg(hv_reg_t r)
{
	uint64_t v;
	HV(hv_vcpu_get_reg(vcpu, r, &v));
	return v;
}
static inline void set_reg(hv_reg_t r, uint64_t v) { HV(hv_vcpu_set_reg(vcpu, r, v)); }
static inline uint64_t sysreg(hv_sys_reg_t r)
{
	uint64_t v;
	HV(hv_vcpu_get_sys_reg(vcpu, r, &v));
	return v;
}
static inline void set_sysreg(hv_sys_reg_t r, uint64_t v) { HV(hv_vcpu_set_sys_reg(vcpu, r, v)); }

static struct {
	unsigned va_bits_ttbr;
	uint64_t mmfr0;
	bool asid16;
} cpu;

static void vm_create(uint64_t ram_size)
{
	hv_vm_config_t cfg = hv_vm_config_create();
	HV(hv_vm_create(cfg));
	os_release(cfg);
	void *p;
	HV(hv_vm_allocate(&p, ram_size, HV_ALLOCATE_DEFAULT));
	ram.host = p;
	ram.size = ram_size;
	HV(hv_vm_map(p, RAM_IPA, ram_size, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC));
	HV(hv_vcpu_create(&vcpu, &vexit, NULL));
}

/* MMU, vectors, FP access. The host programs every EL1 register directly. */
static void vcpu_setup_el1(void)
{
	cpu.mmfr0 = sysreg(HV_SYS_REG_ID_AA64MMFR0_EL1);
	unsigned parange = cpu.mmfr0 & 0xf, asidbits = (cpu.mmfr0 >> 4) & 0xf,
		 tgran4 = (cpu.mmfr0 >> 28) & 0xf;
	if (tgran4 != 0 && tgran4 != 1)
		die("4 KiB stage-1 granule not supported (ID_AA64MMFR0_EL1 = 0x%llx)", cpu.mmfr0);
	cpu.asid16 = asidbits == 2;
	(void)parange;

	uint64_t mair = 0xffULL << (8 * S1_MAIR_NORMAL) |	/* normal, WB RW-allocate */
			0x00ULL << (8 * S1_MAIR_DEVICE);	/* device nGnRnE */
	uint64_t tcr = 16ULL << 0		/* T0SZ: 48-bit user VA */
		     | 1ULL << 8 | 1ULL << 10	/* IRGN0, ORGN0: WB WA */
		     | 3ULL << 12		/* SH0 inner */
		     | 0ULL << 14		/* TG0 4 KiB */
		     | 16ULL << 16		/* T1SZ: 48-bit kernel VA */
		     | 1ULL << 24 | 1ULL << 26	/* IRGN1, ORGN1 */
		     | 3ULL << 28		/* SH1 */
		     | 2ULL << 30		/* TG1 4 KiB */
		     | 1ULL << 32		/* IPS 36 bits (VM default IPA size) */
		     | (cpu.asid16 ? 1ULL << 36 : 0) /* AS */
		     | 1ULL << 37;		/* TBI0, as Linux sets for EL0 */
	uint64_t sctlr = 1ULL << 0		/* M */
		       | 1ULL << 2		/* C */
		       | 1ULL << 3 | 1ULL << 4	/* SA, SA0 */
		       | 1ULL << 12		/* I */
		       | 1ULL << 14		/* DZE: dc zva at EL0 */
		       | 1ULL << 15		/* UCT: CTR_EL0 at EL0 */
		       | 1ULL << 16 | 1ULL << 18	/* nTWI, nTWE */
		       | 1ULL << 26		/* UCI: cache maintenance at EL0 */
		       | 1ULL << 11 | 1ULL << 20 | 1ULL << 22 | 1ULL << 23
		       | 1ULL << 28 | 1ULL << 29;	/* RES1 in ARMv8.0 */
	set_sysreg(HV_SYS_REG_MAIR_EL1, mair);
	set_sysreg(HV_SYS_REG_TCR_EL1, tcr);
	set_sysreg(HV_SYS_REG_TTBR1_EL1, shim.pt.root);
	/* VBAR_EL1 and SP_EL1 depend on the vector table in use: see main() */
	set_sysreg(HV_SYS_REG_CPACR_EL1, 3ULL << 20);	/* FPEN: no FP/SIMD traps */
	set_sysreg(HV_SYS_REG_SCTLR_EL1, sctlr);
}

/* ------------------------------------------------------------------ */
/* Stub syscalls                                                        */

enum {
	NR_write = 64, NR_exit = 93, NR_exit_group = 94, NR_getppid = 173,
	NR_munmap = 215, NR_mmap = 222, NR_madvise = 233,
};

#define GETPPID_VALUE 1

/* Linux errno values: the host's <errno.h> is macOS's (ENOSYS is 78 there). */
enum { L_EIO = 5, L_EBADF = 9, L_EFAULT = 14, L_EINVAL = 22, L_ENOSYS = 38 };

static struct {
	bool stats, bench, trace;
	bool skip_tlbi;	/* negative test only: drop TLB requests on the floor */
	int regs;	/* per-trap register copy: 0 as needed, 1 GPRs+sys, 2 also FP/SIMD */
	int framed;	/* 0 plain vectors; 1 framed vectors; 2 framed, FP/SIMD too */
} opt;

/* EL0 state access: through the vCPU (plain vectors) or the frame (framed). */
#define FR(off) (*(uint64_t *)(shim.frame + (off)))
static inline uint64_t ux(int n) { return opt.framed ? FR(F_X(n)) : reg(HV_REG_X0 + n); }
static inline void set_ux(int n, uint64_t v)
{
	if (opt.framed)
		FR(F_X(n)) = v;
	else
		set_reg(HV_REG_X0 + n, v);
}
static inline uint64_t u_esr(void) { return opt.framed ? FR(F_ESR) : sysreg(HV_SYS_REG_ESR_EL1); }
static inline uint64_t u_far(void) { return opt.framed ? FR(F_FAR) : sysreg(HV_SYS_REG_FAR_EL1); }
static inline uint64_t u_pc(void) { return opt.framed ? FR(F_PC) : sysreg(HV_SYS_REG_ELR_EL1); }

/*
 * What a real kernel backend would copy per trap (pt_regs and friends): all
 * GPRs, SP_EL0, PC (ELR_EL1), PSTATE (SPSR_EL1), TPIDR_EL0, ESR/FAR, and with
 * --regs all also the 32 Q registers, FPCR and FPSR. Read everything on exit,
 * write everything back before resuming. Measures the cost of that copy.
 */
static struct {
	uint64_t x[31], sp, pc, pstate, tpidr, far, fpcr, fpsr;
	hv_simd_fp_uchar16_t q[32];
} frame;

static void frame_save(void)
{
	for (int r = 0; r < 31; r++)
		HV(hv_vcpu_get_reg(vcpu, HV_REG_X0 + r, &frame.x[r]));
	HV(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_SP_EL0, &frame.sp));
	HV(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ELR_EL1, &frame.pc));
	HV(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_SPSR_EL1, &frame.pstate));
	HV(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_TPIDR_EL0, &frame.tpidr));
	HV(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_FAR_EL1, &frame.far));
	if (opt.regs > 1) {
		HV(hv_vcpu_get_reg(vcpu, HV_REG_FPCR, &frame.fpcr));
		HV(hv_vcpu_get_reg(vcpu, HV_REG_FPSR, &frame.fpsr));
		for (int r = 0; r < 32; r++)
			HV(hv_vcpu_get_simd_fp_reg(vcpu, HV_SIMD_FP_REG_Q0 + r, &frame.q[r]));
	}
}

static void frame_restore(void)
{
	for (int r = 0; r < 31; r++)
		HV(hv_vcpu_set_reg(vcpu, HV_REG_X0 + r, frame.x[r]));
	HV(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SP_EL0, frame.sp));
	HV(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_ELR_EL1, frame.pc));
	HV(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SPSR_EL1, frame.pstate));
	HV(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TPIDR_EL0, frame.tpidr));
	if (opt.regs > 1) {
		HV(hv_vcpu_set_reg(vcpu, HV_REG_FPCR, frame.fpcr));
		HV(hv_vcpu_set_reg(vcpu, HV_REG_FPSR, frame.fpsr));
		for (int r = 0; r < 32; r++)
			HV(hv_vcpu_set_simd_fp_reg(vcpu, HV_SIMD_FP_REG_Q0 + r, frame.q[r]));
	}
}

static struct {
	uint64_t exits, syscalls, faults, tlb_resumes, other, signals;
	uint64_t by_nr[512];
	uint64_t canceled, vtimer;
} st;

static int exit_status = -1;

static long sys_write(uint64_t fd, uint64_t buf, uint64_t len)
{
	if (fd != 1 && fd != 2)
		return -L_EBADF;
	uint8_t tmp[4096];
	uint64_t done = 0;
	while (done < len) {
		uint64_t n = len - done > sizeof tmp ? sizeof tmp : len - done;
		if (!copy_from_user(tmp, buf + done, n))
			/* M1: no fault-in on behalf of the kernel; EFAULT unless paged in */
			return done ? (long)done : -L_EFAULT;
		if (write(fd == 1 ? 1 : 2, tmp, n) != (ssize_t)n)
			return -L_EIO;
		done += n;
	}
	return (long)done;
}

static long sys_mmap(uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags, int64_t fd)
{
	const uint64_t L_MAP_FIXED = 0x10, L_MAP_ANONYMOUS = 0x20;
	(void)addr;
	if (!(flags & L_MAP_ANONYMOUS) || fd != -1 || (flags & L_MAP_FIXED))
		return -L_ENOSYS;	/* stub: anonymous, kernel-chosen address only */
	len = (len + PAGE - 1) & ~(PAGE - 1);
	if (!len)
		return -L_EINVAL;
	uint64_t va = proc.mmap_next;
	proc.mmap_next += len + PAGE;	/* guard gap */
	vma_add(va, va + len, (int)(prot & 7), "anon");
	return (long)va;	/* nothing mapped: pages come on first touch */
}

static long sys_munmap(uint64_t addr, uint64_t len)
{
	if (addr & (PAGE - 1))
		return -L_EINVAL;
	len = (len + PAGE - 1) & ~(PAGE - 1);
	vma_remove(addr, addr + len);
	return 0;
}

static long sys_madvise(uint64_t addr, uint64_t len, uint64_t advice)
{
	const uint64_t L_MADV_DONTNEED = 4;
	if (advice != L_MADV_DONTNEED)
		return 0;
	if (addr & (PAGE - 1))
		return -L_EINVAL;
	len = (len + PAGE - 1) & ~(PAGE - 1);
	drop_pages(addr, addr + len);	/* private anon: next touch reads zero */
	return 0;
}

/* Returns false when the process has ended. */
static bool handle_syscall(uint64_t nr)
{
	long ret;
	st.syscalls++;
	st.by_nr[nr < 512 ? nr : 511]++;
	switch (nr) {
	case NR_getppid:
		ret = GETPPID_VALUE;
		break;
	case NR_write:
		ret = sys_write(ux(0), ux(1), ux(2));
		break;
	case NR_exit:
	case NR_exit_group:
		exit_status = (int)(ux(0) & 0xff);
		return false;
	case NR_mmap:
		ret = sys_mmap(ux(0), ux(1), ux(2),
			       ux(3), (int64_t)ux(4));
		break;
	case NR_munmap:
		ret = sys_munmap(ux(0), ux(1));
		break;
	case NR_madvise:
		ret = sys_madvise(ux(0), ux(1), ux(2));
		break;
	default:
		ret = -L_ENOSYS;
	}
	set_ux(0, (uint64_t)ret);
	return true;
}

static void kill_process(int sig, const char *why, uint64_t addr, uint64_t esr)
{
	st.signals++;
	fprintf(stderr, "hvf-trap: %s: %s at 0x%llx (pc 0x%llx, ESR_EL1 0x%llx)\n",
		sig == 11 ? "SIGSEGV" : sig == 7 ? "SIGBUS" : sig == 4 ? "SIGILL" : "signal",
		why, addr, u_pc(), esr);
	exit_status = 128 + sig;
}

/* Data or instruction abort from EL0. Returns false when the process has ended. */
static bool handle_abort(uint64_t esr, bool instr)
{
	uint64_t far = u_far();
	unsigned fsc = esr & 0x3f;
	bool write = !instr && (esr & (1 << 6)) && !(esr & (1 << 8)); /* WnR, not CM */
	st.faults++;
	if ((fsc & 0x3c) == 0x04) {	/* translation fault, any level */
		vma *v = vma_find(far);
		if (!v)
			return kill_process(11, "no mapping", far, esr), false;
		if ((write && !(v->prot & V_W)) || (instr && !(v->prot & V_X)) ||
		    !(v->prot & (V_R | V_W | V_X)))
			return kill_process(11, "access not allowed by VMA", far, esr), false;
		if (!map_zero_page(far & ~(PAGE - 1), v->prot))
			return kill_process(7, "out of guest RAM", far, esr), false;
		/* invalid -> valid needs no TLB invalidation: retry the access */
		return true;
	}
	if ((fsc & 0x3c) == 0x0c)
		return kill_process(11, "permission fault", far, esr), false;
	return kill_process(7, "unhandled fault", far, esr), false;
}

/* ------------------------------------------------------------------ */
/* Benchmark bookkeeping                                                */

static struct {
	uint32_t *rt;		/* consecutive getppid exit-to-exit, ticks */
	uint32_t *inrun;	/* time inside hv_vcpu_run, ticks */
	uint64_t n, cap;
	uint64_t t_first, t_last;
} bench;

static mach_timebase_info_data_t tb;
static double ticks_ns(double t) { return t * tb.numer / tb.denom; }

static int cmp_u32(const void *a, const void *b)
{
	uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
	return x < y ? -1 : x > y;
}

static void report_dist(const char *name, uint32_t *v, uint64_t n)
{
	if (n == 0)
		return;
	/* M0's comparable metric: median of 20 batch means */
	double batch[20];
	uint64_t per = n / 20;
	for (int b = 0; b < 20 && per; b++) {
		double s = 0;
		for (uint64_t i = b * per; i < (b + 1) * per; i++)
			s += v[i];
		batch[b] = s / per;
	}
	double sum = 0;
	for (uint64_t i = 0; i < n; i++)
		sum += v[i];
	qsort(v, n, sizeof *v, cmp_u32);
	if (per) {
		for (int i = 1; i < 20; i++)	/* insertion sort of 20 */
			for (int j = i; j > 0 && batch[j] < batch[j - 1]; j--) {
				double t = batch[j]; batch[j] = batch[j - 1]; batch[j - 1] = t;
			}
	}
#define P(q) ticks_ns(v[(uint64_t)((n - 1) * (q))])
	printf("%s: n=%llu\n", name, n);
	printf("  mean %.1f ns | median %.1f | min %.1f p1 %.1f p10 %.1f p90 %.1f "
	       "p99 %.1f p99.9 %.1f max %.1f\n",
	       ticks_ns(sum / n), P(0.5), P(0), P(0.01), P(0.10), P(0.90), P(0.99),
	       P(0.999), P(1.0));
	if (per)
		printf("  median of 20 batch means %.1f ns (min batch %.1f, max %.1f)\n",
		       ticks_ns((batch[9] + batch[10]) / 2), ticks_ns(batch[0]), ticks_ns(batch[19]));
	printf("  histogram (tick = %.2f ns):", ticks_ns(1));
	uint64_t i = 0;
	int shown = 0;
	while (i < n && shown < 12) {
		uint64_t j = i;
		while (j < n && v[j] == v[i])
			j++;
		if ((j - i) * 1000 >= n) {	/* bins holding >= 0.1% */
			printf(" %u:%.1f%%", v[i], 100.0 * (j - i) / n);
			shown++;
		}
		i = j;
	}
	printf("\n");
#undef P
}

/* ------------------------------------------------------------------ */
/* Run loop                                                             */

static void apply_tlb_requests(void)
{
	uint64_t *mb = shim.mailbox;
	if (proc.tlb_all) {
		mb[0] = 1;
		mb[1] = 2, mb[2] = ASID << 48;	/* aside1is */
	} else {
		mb[0] = (uint64_t)proc.ntlb;
		memcpy(&mb[1], proc.tlbq, (size_t)proc.ntlb * 16);
	}
	if (!opt.framed)	/* framed vectors check the mailbox themselves */
		set_reg(HV_REG_PC, SHIM_VA + shim_off_tlbi);
	proc.ntlb = 0;
	proc.tlb_all = false;
	st.tlb_resumes++;
}

static uint64_t pc_after_hvc = 0;

static void run(void)
{
	uint64_t t_prev_ppid = 0;
	for (;;) {
		if (opt.skip_tlbi)
			proc.ntlb = 0, proc.tlb_all = false;
		if (proc.ntlb || proc.tlb_all)
			apply_tlb_requests();
		uint64_t t0 = mach_absolute_time();
		HV(hv_vcpu_run(vcpu));
		uint64_t t1 = mach_absolute_time();
		st.exits++;

		if (vexit->reason != HV_EXIT_REASON_EXCEPTION) {
			if (vexit->reason == HV_EXIT_REASON_CANCELED) {
				st.canceled++;
				continue;
			}
			if (vexit->reason == HV_EXIT_REASON_VTIMER_ACTIVATED) {
				st.vtimer++;
				continue;
			}
			die("unexpected exit reason %u", vexit->reason);
		}
		uint64_t esr2 = vexit->exception.syndrome;
		unsigned ec2 = (esr2 >> 26) & 0x3f, imm = esr2 & 0xffff;
		if (ec2 != 0x16)
			die("guest exit EC 0x%x (ESR_EL2 0x%llx, VA 0x%llx, IPA 0x%llx, pc 0x%llx)",
			    ec2, esr2, vexit->exception.virtual_address,
			    vexit->exception.physical_address, reg(HV_REG_PC));
		if (imm != 2) {
			st.other++;
			die("shim exit hvc #0x%x: vector %u (ESR_EL1 0x%llx, ELR_EL1 0x%llx, FAR_EL1 0x%llx)",
			    imm, imm - 0x10, sysreg(HV_SYS_REG_ESR_EL1),
			    sysreg(HV_SYS_REG_ELR_EL1), sysreg(HV_SYS_REG_FAR_EL1));
		}
		if (!pc_after_hvc)
			pc_after_hvc = reg(HV_REG_PC);

		uint64_t esr = u_esr();
		unsigned ec = (esr >> 26) & 0x3f;
		if (opt.trace)
			fprintf(stderr, "[exit %llu] EC 0x%x ESR_EL1 0x%llx ELR 0x%llx x8 %llu\n",
				st.exits, ec, esr, u_pc(), ux(8));
		bool go;
		switch (ec) {
		case 0x15: { /* SVC from AArch64 */
			if (opt.regs)
				frame_save();
			uint64_t nr = ux(8);
			go = handle_syscall(nr);
			if (opt.regs && go) {
				frame.x[0] = ux(0);
				frame_restore();
			}
			if (opt.bench && nr == NR_getppid) {
				if (t_prev_ppid && bench.n < bench.cap) {
					bench.rt[bench.n] = (uint32_t)(t1 - t_prev_ppid);
					bench.inrun[bench.n] = (uint32_t)(t1 - t0);
					bench.n++;
				}
				if (!bench.t_first)
					bench.t_first = t1;
				bench.t_last = t1;
				t_prev_ppid = t1;
			} else {
				t_prev_ppid = 0;
			}
			break;
		}
		case 0x24: /* data abort from EL0 */
			go = handle_abort(esr, false);
			t_prev_ppid = 0;
			break;
		case 0x20: /* instruction abort from EL0 */
			go = handle_abort(esr, true);
			t_prev_ppid = 0;
			break;
		case 0x00:
			kill_process(4, "undefined instruction", u_pc(), esr);
			go = false;
			break;
		case 0x22: /* PC alignment */
		case 0x26: /* SP alignment */
			kill_process(7, "alignment fault", u_far(), esr);
			go = false;
			break;
		default:
			kill_process(4, "unhandled exception class", u_pc(), esr);
			go = false;
		}
		if (!go)
			return;
	}
}

/* Bare VM exit/entry: EL1 loop of hvc, host does nothing between runs. */
static void floor_bench(uint64_t n)
{
	set_reg(HV_REG_CPSR, 0x3c5);
	set_reg(HV_REG_PC, SHIM_VA + shim_off_floor);
	uint32_t *rt = malloc(n * sizeof *rt), *in = malloc(n * sizeof *in);
	uint64_t prev = 0;
	uint64_t start = mach_absolute_time();
	for (uint64_t i = 0; i <= n; i++) {
		uint64_t t0 = mach_absolute_time();
		HV(hv_vcpu_run(vcpu));
		uint64_t t1 = mach_absolute_time();
		if (i) {
			rt[i - 1] = (uint32_t)(t1 - prev);
			in[i - 1] = (uint32_t)(t1 - t0);
		}
		prev = t1;
	}
	uint64_t total = mach_absolute_time() - start;
	if (vexit->reason != HV_EXIT_REASON_EXCEPTION || (vexit->exception.syndrome & 0xffff) != 0x20)
		die("floor: unexpected exit");
	printf("floor (EL1 hvc loop, no register access): %llu exits, wall mean %.1f ns/exit\n",
	       n, ticks_ns((double)total / (n + 1)));
	report_dist("floor exit-to-exit", rt, n);
	report_dist("floor time inside hv_vcpu_run", in, n);
}

static void native_bench(uint64_t n)
{
	uint32_t *v = malloc(n * sizeof *v);
	uint64_t start = mach_absolute_time(), prev = start;
	for (uint64_t i = 0; i < n; i++) {
		getppid();
		uint64_t t = mach_absolute_time();
		v[i] = (uint32_t)(t - prev);
		prev = t;
	}
	printf("native macOS getppid(): wall mean %.1f ns/call\n",
	       ticks_ns((double)(prev - start) / n));
	report_dist("native macOS getppid", v, n);
}

/*
 * A request passed to a thread on another core and answered, without a VM
 * exit (plan P.6a). The caller writes six arguments and a number, then its
 * sequence number, into one 128-byte line and spins on another line until the
 * answer carries the same number. Position-independent: runs at EL0 in the
 * VM (copied there) and as a function here.
 * x0: request line, x1: answer line, x2: rounds
 */
extern const uint32_t queue_loop[], queue_loop_end[];
__asm__(".text\n.p2align 2\n_queue_loop:\n"
	"	mov	x3, #0\n"
	"1:	add	x3, x3, #1\n"
	"	stp	x3, x3, [x0, #8]\n"
	"	stp	x3, x3, [x0, #24]\n"
	"	stp	x3, x3, [x0, #40]\n"
	"	str	x3, [x0, #56]\n"
	"	stlr	x3, [x0]\n"
	"2:	ldar	x4, [x1]\n"
	"	cmp	x4, x3\n"
	"	b.ne	2b\n"
	"	ldr	x5, [x1, #8]\n"
	"	cmp	x3, x2\n"
	"	b.ne	1b\n"
	"	ret\n"
	"	svc	#0\n"
	"_queue_loop_end:\n");

static struct { uint64_t *line, n; int background; } server;

static void *queue_server(void *unused)
{
	uint64_t *q = server.line, *a = q + 16, sum;

	pthread_set_qos_class_self_np(server.background ? QOS_CLASS_BACKGROUND :
				      QOS_CLASS_USER_INTERACTIVE, 0);
	__atomic_store_n(&q[32], 1, __ATOMIC_RELEASE);	/* ready */
	for (uint64_t i = 1; i <= server.n; i++) {
		while (__atomic_load_n(&q[0], __ATOMIC_ACQUIRE) != i)
			;
		sum = q[1] + q[2] + q[3] + q[4] + q[5] + q[6] + q[7];
		a[1] = sum;
		__atomic_store_n(&a[0], i, __ATOMIC_RELEASE);
	}
	if (a[1] != 7 * server.n)
		die("queue: wrong answer");
	return unused;
}

static void queue_bench(uint64_t n, bool in_vm, int background)
{
	const uint64_t code_va = 0x10000, data_va = 0x20000;
	size_t len = (size_t)((const char *)queue_loop_end - (const char *)queue_loop);
	uint64_t code = 0, data = 0, *line;
	pthread_t th;

	if (in_vm) {
		if (s1pt_init(&proc.pt, &ram_ops, 48) || !(code = page_alloc()) || !(data = page_alloc()) ||
		    s1pt_map(&proc.pt, code_va, code, PAGE, S1_USER_RX) ||
		    s1pt_map(&proc.pt, data_va, data, PAGE, S1_USER_RW))
			die("queue: set-up");
		memcpy(gpa_ptr(code), queue_loop, len);
		sys_icache_invalidate(gpa_ptr(code), len);
		line = gpa_ptr(data);
		set_sysreg(HV_SYS_REG_TTBR0_EL1, proc.pt.root | ASID << 48);
		set_sysreg(HV_SYS_REG_ELR_EL1, code_va);
		set_sysreg(HV_SYS_REG_SPSR_EL1, 0);
		set_reg(HV_REG_CPSR, 0x3c5);
		set_reg(HV_REG_PC, SHIM_VA + shim_off_eret);
		set_reg(HV_REG_X0, data_va);
		set_reg(HV_REG_X1, data_va + 128);
		set_reg(HV_REG_X2, n);
		set_reg(HV_REG_LR, code_va + len - 4);	/* ret to the svc */
	} else {
		line = aligned_alloc(PAGE, PAGE);
		memset(line, 0, PAGE);
	}
	server.line = line;
	server.n = n;
	server.background = background;
	pthread_create(&th, NULL, queue_server, NULL);
	while (!__atomic_load_n(&line[32], __ATOMIC_ACQUIRE))
		;
	uint64_t t0 = mach_absolute_time(), exits = 0;
	if (in_vm) {
		do {	/* other exits: macOS's own interrupts */
			HV(hv_vcpu_run(vcpu));
			exits++;
		} while (vexit->reason != HV_EXIT_REASON_EXCEPTION);
		if (sysreg(HV_SYS_REG_ESR_EL1) >> 26 != 0x15)
			die("queue: ESR_EL1 0x%llx", sysreg(HV_SYS_REG_ESR_EL1));
	} else {
		((void (*)(uint64_t *, uint64_t *, uint64_t))queue_loop)(line, line + 16, n);
	}
	uint64_t t = mach_absolute_time() - t0;
	pthread_join(th, NULL);
	printf("queue %s, %s server: %llu round trips, mean %.1f ns, %llu exits\n",
	       in_vm ? "VM to Mac" : "Mac to Mac", background ? "background" : "interactive",
	       n, ticks_ns((double)t / n), exits);
}

/*
 * A file of the Mac used by the VM from macOS's file cache (plan B.1b): the
 * file is mapped here, and that mapping given to the VM. x0: address, x1:
 * bytes; returns the sum of all 64-bit words in x0.
 */
extern const uint32_t sum_loop[], sum_loop_end[];
__asm__(".text\n.p2align 2\n_sum_loop:\n"
	"	mov	x2, #0\n"
	"1:	ldp	x3, x4, [x0], #16\n"
	"	ldp	x5, x6, [x0], #16\n"
	"	add	x3, x3, x4\n"
	"	add	x5, x5, x6\n"
	"	add	x2, x2, x3\n"
	"	add	x2, x2, x5\n"
	"	subs	x1, x1, #32\n"
	"	b.ne	1b\n"
	"	mov	x0, x2\n"
	"	ret\n"
	"	svc	#0\n"
	"_sum_loop_end:\n");

static double footprint_mb(void)
{
	task_vm_info_data_t i;
	mach_msg_type_number_t n = TASK_VM_INFO_COUNT;

	task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&i, &n);
	return i.phys_footprint / 1048576.;
}

static uint64_t sum_in_vm(uint64_t code_va, size_t len, uint64_t va, uint64_t size, bool *ok)
{
	set_sysreg(HV_SYS_REG_ELR_EL1, code_va);
	set_sysreg(HV_SYS_REG_SPSR_EL1, 0);
	set_reg(HV_REG_CPSR, 0x3c5);
	set_reg(HV_REG_PC, SHIM_VA + shim_off_eret);
	set_reg(HV_REG_X0, va);
	set_reg(HV_REG_X1, size);
	set_reg(HV_REG_LR, code_va + len - 4);
	do
		HV(hv_vcpu_run(vcpu));
	while (vexit->reason != HV_EXIT_REASON_EXCEPTION);
	*ok = vexit->exception.syndrome >> 26 == 0x16 && sysreg(HV_SYS_REG_ESR_EL1) >> 26 == 0x15;
	if (!*ok)
		printf("  the VM stopped: ESR_EL2 0x%llx, address 0x%llx, ESR_EL1 0x%llx\n",
		       vexit->exception.syndrome, vexit->exception.physical_address,
		       sysreg(HV_SYS_REG_ESR_EL1));
	return reg(HV_REG_X0);
}

static void file_test(const char *path, int touch, bool keep)
{
	const uint64_t code_va = 0x10000, va = 0x10000000, ipa = 0x80000000;
	size_t len = (size_t)((const char *)sum_loop_end - (const char *)sum_loop);
	uint64_t code = 0, t, want, got, w;
	int fd = open(path, O_RDWR);
	struct stat st;
	bool ok;

	if (fd < 0 || fstat(fd, &st) || !st.st_size || st.st_size % 16384)
		die("%s: want a file of whole 16 KiB pages", path);
	uint64_t size = (uint64_t)st.st_size;
	const double gb = size / 1e9;
	void *f = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
	if (f == MAP_FAILED)
		die("mmap: %s", strerror(errno));
	hv_return_t r = hv_vm_map(f, ipa, size, HV_MEMORY_READ);
	printf("hv_vm_map of a file's mapping: %s (0x%x)\n", r ? "refused" : "accepted", (unsigned)r);
	if (r)
		return;
	if (s1pt_init(&proc.pt, &ram_ops, 48) || !(code = page_alloc()) ||
	    s1pt_map(&proc.pt, code_va, code, PAGE, S1_USER_RX) ||
	    s1pt_map(&proc.pt, va, ipa, size, S1_USER_RO))
		die("file: set-up");
	memcpy(gpa_ptr(code), sum_loop, len);
	sys_icache_invalidate(gpa_ptr(code), len);
	set_sysreg(HV_SYS_REG_TTBR0_EL1, proc.pt.root | ASID << 48);

	char *buf = malloc(1 << 20);
	uint64_t (*sum)(const void *, uint64_t) = (uint64_t (*)(const void *, uint64_t))sum_loop;
	printf("footprint before: %.0f MB\n", footprint_mb());
	t = mach_absolute_time();
	if (touch == 1)
		madvise(f, size, MADV_WILLNEED);
	for (uint64_t at = 0; touch == 2 && at < size; at += 16384)
		(void)*(volatile char *)((char *)f + at);
	if (touch)
		printf("%s: %.1f ms\n", touch == 1 ? "MADV_WILLNEED" : "each page touched here first",
		       ticks_ns((double)(mach_absolute_time() - t)) / 1e6);
	for (int k = 0; k < 3; k++) {
		t = mach_absolute_time();
		got = sum_in_vm(code_va, len, va, size, &ok);
		printf("the VM reads it, time %d: %.1f GB/s\n", k + 1, gb * 1e9 / ticks_ns((double)(mach_absolute_time() - t)));
	}
	printf("footprint after: %.0f MB\n", footprint_mb());
	for (int k = 0; k < 3; k++) {
		t = mach_absolute_time();
		want = 0;
		for (uint64_t at = 0; at < size; at += 1 << 20) {
			if (pread(fd, buf, 1 << 20, (off_t)at) != 1 << 20)
				die("pread");
			want += sum(buf, 1 << 20);
		}
		printf("read() here and the same sum, time %d: %.1f GB/s\n", k + 1, gb * 1e9 / ticks_ns((double)(mach_absolute_time() - t)));
	}
	printf("contents: %s\n", ok && got == want ? "right" : "WRONG");
	if (keep)
		return;

	pread(fd, &w, 8, 16384);
	uint64_t neww = w + 12345;
	pwrite(fd, &neww, 8, 16384);
	got = sum_in_vm(code_va, len, va, size, &ok);
	printf("a change with write(), seen at once: %s\n", ok && got == want + 12345 ? "yes" : "NO");
	pwrite(fd, &w, 8, 16384);

	fflush(stdout);
	ftruncate(fd, (off_t)size / 2);
	printf("after the file is cut in half:\n");
	fflush(stdout);
	got = sum_in_vm(code_va, len, va, size, &ok);
	printf("  the VM %s\n", ok ? "read on as if nothing happened" : "can be told: no crash of this process");
}

int main(int argc, char **argv)
{
	uint64_t ram_mb = 256, floor_n = 0, native_n = 0, queue_n = 0;
	bool queue_mac = false, queue_bg = false;
	const char *file = NULL;
	int touch = 0;
	bool keep = false;
	int i = 1;
	for (; i < argc && argv[i][0] == '-'; i++) {
		if (!strcmp(argv[i], "--stats"))
			opt.stats = true;
		else if (!strcmp(argv[i], "--bench"))
			opt.bench = opt.stats = true;
		else if (!strcmp(argv[i], "--regs") && i + 1 < argc) {
			i++;
			opt.regs = !strcmp(argv[i], "gpr") ? 1 : !strcmp(argv[i], "all") ? 2 : 0;
			if (!opt.regs)
				die("--regs takes gpr or all");
		} else if (!strcmp(argv[i], "--shim") && i + 1 < argc) {
			i++;
			opt.framed = !strcmp(argv[i], "framed") ? 1 : !strcmp(argv[i], "framed-fp") ? 2 : 0;
			if (!opt.framed && strcmp(argv[i], "plain"))
				die("--shim takes plain, framed or framed-fp");
		} else if (!strcmp(argv[i], "--skip-tlbi"))
			opt.skip_tlbi = true;
		else if (!strcmp(argv[i], "--trace"))
			opt.trace = true;
		else if (!strcmp(argv[i], "--ram") && i + 1 < argc)
			ram_mb = strtoull(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--floor") && i + 1 < argc)
			floor_n = strtoull(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--queue") && i + 1 < argc)
			queue_n = strtoull(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--file") && i + 1 < argc)	/* is changed and cut */
			file = argv[++i];
		else if (!strcmp(argv[i], "--willneed"))
			touch = 1;
		else if (!strcmp(argv[i], "--keep"))	/* do not change the file */
			keep = true;
		else if (!strcmp(argv[i], "--touch"))
			touch = 2;
		else if (!strcmp(argv[i], "--mac"))		/* both threads outside the VM */
			queue_mac = true;
		else if (!strcmp(argv[i], "--background"))	/* the answering thread */
			queue_bg = true;
		else if (!strcmp(argv[i], "--native") && i + 1 < argc)
			native_n = strtoull(argv[++i], NULL, 0);
		else
			die("unknown option %s", argv[i]);
	}
	mach_timebase_info(&tb);
	/* Ask for performance cores: a default-QoS thread may run on E-cores. */
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
	if (native_n) {
		native_bench(native_n);
		return 0;
	}
	if (queue_n && queue_mac) {
		queue_bench(queue_n, false, queue_bg);
		return 0;
	}
	if (!floor_n && !queue_n && !file && i >= argc)
		die("usage: hvf-trap [--stats] [--bench] [--trace] [--ram MiB] prog [args...]\n"
		    "       hvf-trap --floor N | --native N");

	if (opt.framed && opt.regs)
		die("--regs measures the plain shim; it makes no sense with --shim framed");
	vm_create(ram_mb << 20);
	shim_install();
	vcpu_setup_el1();
	if (opt.framed) {
		set_sysreg(HV_SYS_REG_VBAR_EL1, SHIM_VA + shim_off_vectors_framed);
		set_sysreg(HV_SYS_REG_SP_EL1, shim.frame_va);
		FR(F_SAVE_FP) = opt.framed == 2;
	} else {
		set_sysreg(HV_SYS_REG_VBAR_EL1, SHIM_VA);
		set_sysreg(HV_SYS_REG_SP_EL1, SHIM_VA + SHIM_PAGES * PAGE);
	}
	if (file) {
		file_test(file, touch, keep);
		return 0;
	}
	if (queue_n) {
		queue_bench(queue_n, true, queue_bg);
		return 0;
	}
	if (floor_n) {
		floor_bench(floor_n);
		return 0;
	}

	if (s1pt_init(&proc.pt, &ram_ops, 48))
		die("no RAM for page tables");
	proc.mmap_next = MMAP_BASE;
	uint64_t brk;
	uint64_t entry = load_elf(argv[i], &brk);
	uint64_t sp = setup_stack(argc - i, argv + i);

	set_sysreg(HV_SYS_REG_TTBR0_EL1, proc.pt.root | ASID << 48);
	set_sysreg(HV_SYS_REG_SP_EL0, sp);
	set_sysreg(HV_SYS_REG_ELR_EL1, entry);
	set_sysreg(HV_SYS_REG_SPSR_EL1, 0);	/* EL0t, interrupts unmasked */
	set_reg(HV_REG_CPSR, 0x3c5);		/* start at EL1h in the shim... */
	set_reg(HV_REG_PC, SHIM_VA + shim_off_eret); /* ...which erets to the entry */

	if (opt.bench) {
		bench.cap = 1ULL << 26;
		bench.rt = malloc(bench.cap * sizeof *bench.rt);
		bench.inrun = malloc(bench.cap * sizeof *bench.inrun);
	}
	uint64_t t_start = mach_absolute_time();
	run();
	uint64_t t_end = mach_absolute_time();
	fflush(stdout);

	if (opt.stats) {
		fprintf(stderr,
			"hvf-trap: exit status %d; %llu VM exits (hv_vcpu_run returns): "
			"%llu syscalls, %llu page faults, %llu other; %llu resumes via shim TLBI; "
			"%llu canceled, %llu vtimer; wall %.3f ms\n",
			exit_status, st.exits, st.syscalls, st.faults, st.other, st.tlb_resumes,
			st.canceled, st.vtimer, ticks_ns((double)(t_end - t_start)) / 1e6);
		fprintf(stderr, "hvf-trap: syscalls by number:");
		for (int n = 0; n < 512; n++)
			if (st.by_nr[n])
				fprintf(stderr, " %d:%llu", n, st.by_nr[n]);
		fprintf(stderr, "\nhvf-trap: guest RAM pages in use %llu (peak %llu), user page tables %u, "
			"PC after hvc = vector + 0x%llx, ID_AA64MMFR0_EL1 0x%llx (%s-bit ASID)\n",
			ram.in_use, ram.peak, proc.pt.tables, pc_after_hvc - SHIM_VA, cpu.mmfr0,
			cpu.asid16 ? "16" : "8");
	}
	if (opt.bench) {
		printf("trap round trip, getppid (svc -> shim hvc #2 -> host -> eret), "
		       "consecutive exits:\n");
		printf("  wall mean over all getppid exits: %.1f ns\n",
		       ticks_ns((double)(bench.t_last - bench.t_first) / (bench.n ? bench.n : 1)));
		report_dist("round trip (exit-to-exit)", bench.rt, bench.n);
		report_dist("time inside hv_vcpu_run", bench.inrun, bench.n);
	}
	return exit_status < 0 ? 125 : exit_status;
}
