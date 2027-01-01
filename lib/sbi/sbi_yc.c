/*
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Capabilities Limited
 *
 * This software/hardware was developed in part by Capabilities Limited,
 * lowRISC CIC, Sigil Logic Inc., and Cherified Systems LLC under Advanced
 * Research and Invention Agency (ARIA) Contract PR-SGAI-00358, "AI Verified
 * Hardware for AI (AIVHAI)".
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#include <sbi/sbi_string.h>
#include <sbi/sbi_console.h>
#include <sbi/sbi_error.h>
#include <sbi/sbi_yc.h>
#include <sbi/sbi_yc_offsets.h>
#include <sbi/sbi_timer.h>
#include <sbi/riscv_cheri.h>

/*
 * Permissions of the shared buffer slot, from which both buffer capabilities
 * are derived: data only, without execute and without the capability
 * permission, so that no valid capability crosses the buffers in either
 * direction.
 */
#define YC_BUFFER_PERMS (CHERI_PERM_DATA & ~CHERI_PERM_CAP)

/*
 * Permissions of a compartment's PCC: no access to system registers, and no
 * write, so that its image is read-only and cannot carry state from one ENTER
 * to the next.  Its writable memory is its data region.
 */
#define YC_PCC_PERMS (~(CHERI_PERM_SYSTEM_REGS | CHERI_PERM_WRITE))

/*
 * Permissions of a compartment's data region: data, including capabilities
 * (a purecap stack holds them), without execute or access to system registers.
 */
#define YC_DATA_PERMS (CHERI_PERM_DATA & ~CHERI_PERM_SYSTEM_REGS)

compartment_t compartments[YC_MAX_COMPARTMENTS] = {
	[0] = { .hartid = -1 },
	[1] = { .hartid = -1 },
};

/*
 * How each owned compartment last exited, which the hartid owner word alone
 * does not record: a timeout leaves it suspended and resumable, a fault leaves
 * it faulted.  Written only by the hart that owns the compartment.
 */
enum yc_state { YC_STATE_IDLE = 0, YC_STATE_SUSPENDED, YC_STATE_FAULTED };
static enum yc_state yc_state[YC_MAX_COMPARTMENTS];

/* Record how a compartment exited; a clean return releases it. */
static void yc_exited(unsigned long id, long ret)
{
	if (ret == SBI_OK) {
		yc_state[id] = YC_STATE_IDLE;
		__atomic_store_n(&compartments[id].hartid, -1, __ATOMIC_RELEASE);
	} else if (ret == SBI_ETIMEDOUT) {
		yc_state[id] = YC_STATE_SUSPENDED;
	} else {
		yc_state[id] = YC_STATE_FAULTED;
	}
}

/*
 * Fallbacks for firmware that links this file but not fw_compartment.S (where
 * the real definitions live: compartment_enter/return/trap, and the incbin'd
 * compartment0/1_enter).  Defined weak here, once, rather than in the header.
 */
unsigned long __attribute__((weak))
compartment_enter(compartment_t *compartment)
{
	return SBI_ENOTSUPP;
}

/* Empty data regions for firmware without fw_compartment.S. */
char __attribute__((weak)) compartment0_data[0];
char __attribute__((weak)) compartment1_data[0];

/*
 * Zero a compartment's data region and give it the region: a2 holds a
 * capability for the whole region at its base, and sp the same capability at
 * its top, for a downward-growing stack.  The region's size is the bounds of
 * its symbol, which fw_compartment.S sets with .size.
 */
/*
 * Whether a buffer [pa, pa + size) can have exact capability bounds: its
 * length must be representable, and its base aligned to the alignment that
 * length requires.  Otherwise the bounds would round outwards, and the
 * compartment could reach bytes next to the requested range.
 */
static bool yc_buffer_exact(unsigned long pa, unsigned long size)
{
	return __builtin_cheri_round_representable_length(size) == size &&
	       (pa & ~__builtin_cheri_representable_alignment_mask(size)) == 0;
}

/*
 * Whether a buffer [pa, pa + size) lies inside compartment id's shared
 * buffer slot.  A buffer outside it would be derived as an untagged
 * capability, which the compartment would fault on.
 */
static bool yc_buffer_in_slot(unsigned long id, unsigned long pa,
			      unsigned long size)
{
	unsigned long base = id == 0 ? CONFIG_YC_BUFFER0_ADDRESS :
					 CONFIG_YC_BUFFER1_ADDRESS;
	unsigned long len = id == 0 ? CONFIG_YC_BUFFER0_SIZE :
				      CONFIG_YC_BUFFER1_SIZE;

	return size <= len && pa >= base && pa - base <= len - size;
}

static void yc_give_data_region(unsigned long id, char *region)
{
	unsigned long base = (unsigned long)region;
	unsigned long len = __builtin_cheri_length_get(region);
	uintptr_t cap = (uintptr_t)cheri_infinite_cap;

	sbi_memset(region, 0, len);

	cap = __builtin_cheri_address_set(cap, base);
	cap = __builtin_cheri_bounds_set_exact(cap, len);
	cap = __builtin_cheri_perms_and(cap, YC_DATA_PERMS);
	cap = __builtin_cheri_flags_set(cap, 0);
	compartments[id].gprs[12] = cap;
	compartments[id].gprs[2] = __builtin_cheri_address_set(cap, base + len);
}

unsigned long __attribute__((weak)) compartment_trap(void)
{
	return SBI_ENOTSUPP;
}

unsigned long __attribute__((weak)) compartment_return(void)
{
	return SBI_ENOTSUPP;
}

unsigned long __attribute__((weak)) compartment0_enter(uintptr_t input_buffer,
						       uintptr_t output_buffer)
{
	return SBI_ENOTSUPP;
}

unsigned long __attribute__((weak)) compartment1_enter(uintptr_t input_buffer,
						       uintptr_t output_buffer)
{
	return SBI_ENOTSUPP;
}

unsigned long sbi_yc_enter(unsigned long id, unsigned long timeout,
			   unsigned long pa0, unsigned long size0,
			   unsigned long pa1, unsigned long size1)
{
	unsigned long ret = 0;
	unsigned long eid = (id >> 8) & 0xff;
	bool reset = id & SBI_EXT_YC_ENTER_RESET;
	long expected_hart_init = -1;
	id &= 0xff;

	if (id >= YC_MAX_COMPARTMENTS || eid >= YC_MAX_PER_COMPARTMENT_ENTRIES)
		return SBI_EINVAL;

	/*
	 * Refuse, before claiming the id, a buffer outside the compartment's
	 * slot or one that cannot be bounded exactly.
	 */
	if (!yc_buffer_in_slot(id, pa0, size0) ||
	    !yc_buffer_in_slot(id, pa1, size1) ||
	    !yc_buffer_exact(pa0, size0) || !yc_buffer_exact(pa1, size1))
		return SBI_EINVAL;

	if (!__atomic_compare_exchange_n(&compartments[id].hartid,
					 &expected_hart_init,
					 current_hartindex(), false,
					 __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
		/*
		 * The compartment is owned: expected_hart_init now holds the
		 * owner.  Only its owner may reset it, and only on request; the
		 * owner cannot be running it while it is in this call.
		 */
		if (!reset || expected_hart_init != (long)current_hartindex())
			return SBI_EALREADY_STARTED;
	}

	sbi_memset(&compartments[id], 0, sizeof(compartments[id]));

	/* Pin this compartment to the current HART until it returns */
	compartments[id].hartid = current_hartindex();

	if (id == 0) {
		/* Build PCC */
		compartments[id].pcc = (uintptr_t)cheri_infinite_cap;
		compartments[id].pcc = __builtin_cheri_address_set(
			compartments[id].pcc,
			(unsigned long)compartment0_enter);
		compartments[id].pcc = __builtin_cheri_bounds_set(
			compartments[id].pcc,
			__builtin_cheri_length_get(compartment0_enter));
		compartments[id].pcc = __builtin_cheri_perms_and(
			compartments[id].pcc, YC_PCC_PERMS);
		compartments[id].pcc =
			__builtin_cheri_flags_set(compartments[id].pcc, 0);
		compartments[id].pcc =
			__builtin_cheri_seal_entry(compartments[id].pcc);
		compartments[id].entries[eid] =
			(compartment_entry)compartments[id].pcc;

		/* Build shared buffer capability */
		compartments[id].buf = (uintptr_t)cheri_infinite_cap;
		compartments[id].buf = __builtin_cheri_address_set(
			compartments[id].buf, CONFIG_YC_BUFFER0_ADDRESS);
		compartments[id].buf = __builtin_cheri_bounds_set(
			compartments[id].buf, CONFIG_YC_BUFFER0_SIZE);
		compartments[id].buf = __builtin_cheri_perms_and(
			compartments[id].buf, YC_BUFFER_PERMS);
		compartments[id].buf =
			__builtin_cheri_flags_set(compartments[id].buf, 0);
	} else if (id == 1) {
		/* Build PCC */
		compartments[id].pcc = (uintptr_t)cheri_infinite_cap;
		compartments[id].pcc = __builtin_cheri_address_set(
			compartments[id].pcc,
			(unsigned long)compartment1_enter);
		compartments[id].pcc = __builtin_cheri_bounds_set(
			compartments[id].pcc,
			__builtin_cheri_length_get(compartment1_enter));
		compartments[id].pcc = __builtin_cheri_perms_and(
			compartments[id].pcc, YC_PCC_PERMS);
		compartments[id].pcc =
			__builtin_cheri_flags_set(compartments[id].pcc, 0);
		compartments[id].pcc =
			__builtin_cheri_seal_entry(compartments[id].pcc);
		compartments[id].entries[eid] =
			(compartment_entry)compartments[id].pcc;

		/* Build shared buffer capability */
		compartments[id].buf = (uintptr_t)cheri_infinite_cap;
		compartments[id].buf = __builtin_cheri_address_set(
			compartments[id].buf, CONFIG_YC_BUFFER1_ADDRESS);
		compartments[id].buf = __builtin_cheri_bounds_set(
			compartments[id].buf, CONFIG_YC_BUFFER1_SIZE);
		compartments[id].buf = __builtin_cheri_perms_and(
			compartments[id].buf, YC_BUFFER_PERMS);
		compartments[id].buf =
			__builtin_cheri_flags_set(compartments[id].buf, 0);
	} else {
		return SBI_EINVAL;
	}

	compartments[id].mtvec = (uintptr_t)cheri_infinite_cap;
	compartments[id].mtvec = __builtin_cheri_address_set(
		compartments[id].mtvec, (unsigned long)compartment_trap);
	compartments[id].mtvec =
		__builtin_cheri_flags_set(compartments[id].mtvec, 0);

	compartments[id].gprs[1] = (uintptr_t)cheri_infinite_cap;
	compartments[id].gprs[1] = __builtin_cheri_address_set(
		compartments[id].gprs[1], (unsigned long)compartment_return);
	compartments[id].gprs[1] =
		__builtin_cheri_flags_set(compartments[id].gprs[1], 0);
	compartments[id].gprs[1] =
		__builtin_cheri_seal_entry(compartments[id].gprs[1]);
	compartments[id].gprs[10] =
		__builtin_cheri_address_set(compartments[id].buf, pa0);
	compartments[id].gprs[10] =
		__builtin_cheri_bounds_set_exact(compartments[id].gprs[10], size0);
	/* Read-only input buffer */
	compartments[id].gprs[10] = __builtin_cheri_perms_and(
		compartments[id].gprs[10], CHERI_PERM_R_DATA);
	compartments[id].gprs[11] =
		__builtin_cheri_address_set(compartments[id].buf, pa1);
	compartments[id].gprs[11] =
		__builtin_cheri_bounds_set_exact(compartments[id].gprs[11], size1);
	/* Write-only output buffer */
	compartments[id].gprs[11] = __builtin_cheri_perms_and(
		compartments[id].gprs[11], ~CHERI_PERM_READ);

	yc_give_data_region(id, id == 0 ? compartment0_data : compartment1_data);

	asm volatile("csrr %0, mstatus" : "=r"(compartments[id].mstatus)::);
	compartments[id].mstatus |= MSTATUS_MPP;
	compartments[id].mstatus &= ~(MSTATUS_MIE | MSTATUS_MPIE);
#if defined(CONFIG_SBI_YC_SUPPORT_FPU)
	compartments[id].mstatus |= MSTATUS_FS;
#endif /* CONFIG_SBI_YC_SUPPORT_FPU */
#if defined(CONFIG_SBI_YC_SUPPORT_RVV)
	compartments[id].mstatus |= MSTATUS_VS;
#endif /* CONFIG_SBI_YC_SUPPORT_RVV */

	if (timeout) {
		sbi_timer_mevent_start(sbi_timer_value() + timeout);
		compartments[id].mstatus |= MSTATUS_MPIE;
	}

	ret = compartment_enter(&compartments[id]);
	if (timeout)
		sbi_timer_mevent_stop();
	yc_exited(id, (long)ret);

	return ret;
}

unsigned long sbi_yc_resume(unsigned long id, unsigned long timeout)
{
	unsigned long ret;
	unsigned long eid = (id >> 8) & 0xff;
	id &= 0xff;

	if (id >= YC_MAX_COMPARTMENTS || eid >= YC_MAX_PER_COMPARTMENT_ENTRIES)
		return SBI_EINVAL;

	/*
	 * Only allow resuming on the same core a compartment entered, and only
	 * a compartment a timeout suspended: a faulted one is not continued.
	 */
	if (__atomic_load_n(&compartments[id].hartid, __ATOMIC_ACQUIRE) != current_hartindex() ||
	    yc_state[id] != YC_STATE_SUSPENDED)
		return SBI_EALREADY_STARTED;

	compartments[id].mstatus |= MSTATUS_MPP;
	compartments[id].mstatus &= ~(MSTATUS_MIE | MSTATUS_MPIE);

	if (timeout) {
		sbi_timer_mevent_start(sbi_timer_value() + timeout);
		compartments[id].mstatus |= MSTATUS_MPIE;
	}

	ret = compartment_enter(&compartments[id]);
	if (timeout)
		sbi_timer_mevent_stop();
	yc_exited(id, (long)ret);
	return ret;
}
