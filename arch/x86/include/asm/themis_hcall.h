/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Themis capability hypervisor — guest-side hypercall wrappers.
 *
 * Themis hypercalls use the System V argument convention:
 *   RAX = opcode, RDI/RSI/RDX/RCX/R8 = args, RAX = return.
 *
 * Only opcodes that a confidential guest needs to issue itself live here.
 * The full ABI is defined in themis-abi (themis/crates/themis-abi/src/lib.rs).
 */
#ifndef _ASM_X86_THEMIS_HCALL_H
#define _ASM_X86_THEMIS_HCALL_H

#include <linux/types.h>
#include <linux/themis_abi.h>

static __always_inline long themis_yield(void)
{
	u64 arg0 = 0, arg1 = 0, arg2 = 0;
	long ret;

	asm volatile("vmcall"
		     : "=a"(ret), "+D"(arg0), "+S"(arg1), "+d"(arg2)
		     : "a"(THEMIS_OP_SWITCH)
		     : "r9", "r10", "r11", "memory");
	return ret;
}

static __always_inline long themis_notify(u64 handle, u64 value)
{
	u64 arg2 = 0;
	long ret;

	asm volatile("vmcall"
		     : "=a"(ret), "+D"(handle), "+S"(value), "+d"(arg2)
		     : "a"(THEMIS_OP_NOTIFY)
		     : "r9", "r10", "r11", "memory");
	return ret;
}

static __always_inline long themis_attest_self(u64 offset, u64 *total, u64 *wrote)
{
	u64 arg0 = 0, arg2 = 0;
	long ret;

	asm volatile("vmcall"
		     : "=a"(ret), "+D"(arg0), "+S"(offset), "+d"(arg2)
		     : "a"(THEMIS_OP_ATTEST_SELF)
		     : "r9", "r10", "r11", "memory");
	*total = arg0;
	*wrote = offset;
	return ret;
}

#endif /* _ASM_X86_THEMIS_HCALL_H */
