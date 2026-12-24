// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: run LiberNT kernel code in a macOS process. Privileged arm64
// instructions raise SIGILL at EL0; ksys emulates them against a table of
// virtual system registers. brk #0xf002 (the NT debug service) prints.
#pragma once
#include <stdint.h>

void ksys_install(void);
/* virtual system register by its MRS/MSR encoding (op0:op1:CRn:CRm:op2, 15 bits) */
uint64_t *ksys_reg(uint32_t enc);
uint64_t *ksys_reg_of(int cpu, uint32_t enc);	/* another processor's */
void ksys_like_first(int cpu);	/* its settings as the first one's, before it starts */
void ksys_stack(void);	/* this thread's stack for signal handlers */
/* the virtual PSTATE.DAIF (bits 9:6) */
uint64_t *ksys_daif(void);
void ksys_caches(void);
#define KSYS_ENC(op0, op1, crn, crm, op2) ((((op0) - 2) << 14) | ((op1) << 11) | ((crn) << 7) | ((crm) << 3) | (op2))
struct ksys_stats { long mrs, msr, msr_imm, sys, wfi, eret, brk_print, brk_other; };
extern struct ksys_stats ksys_stats;
extern int ksys_trace;	/* print each emulated instruction */
/* called when the kernel reaches the brk #0x1234 the host put on KeBugCheckEx */
extern void (*ksys_on_bugcheck)(void *uc);
/* called for a brk the emulator does not know, with its immediate: 1 if handled
 * (the handler sets the context to resume from) */
extern int (*ksys_on_brk)(void *uc, uint32_t imm);
/* the virtual counter (the real one) */
uint64_t ksys_counter(void);
extern void (*ksys_on_wfi)(void);	/* WFI/WFE: wait for an interrupt (kirq.c) */
/* called after each emulated instruction, with the context to resume */
extern void (*ksys_after)(void *uc);
/* the instruction being emulated */
uint64_t ksys_pc(void);
/* called after each MSR to a system register: its encoding and the value */
extern void (*ksys_on_msr)(uint32_t enc, uint64_t old, uint64_t value);
/* called for each TLBI the kernel runs: the instruction and its register */
extern void (*ksys_on_tlbi)(uint32_t insn, uint64_t xt);
extern void (*ksys_on_ic)(void);	/* IC IALLU(IS), with several processors */
/* called for each AT S1E1R/W: returns the PAR_EL1 value (bit 0 set: no translation) */
extern uint64_t (*ksys_on_at)(uint32_t insn, uint64_t va);
#define KSYS_BRK_BUGCHECK 0xD4224680u
#define KSYS_BRK_DEBUGGER 0xD42246A0u	/* brk #0x1235, at KdbPrompt: the kernel debugger would wait for a key for ever */
void ksys_report_insns(void (*show)(uint32_t insn, uint64_t pc, long n));
