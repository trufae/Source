/*
 * Copyright 2007, Travis Geiselbrecht. All rights reserved.
 * Distributed under the terms of the MIT License.
 */

#include <commpage.h>

#include <string.h>

#include <KernelExport.h>

#include <cpu.h>
#include <smp.h>


extern "C" uint8 ppc_user_thread_exit[];
extern "C" uint8 ppc_user_thread_exit_end[];
extern "C" uint8 ppc_signal_return[];
extern "C" uint8 ppc_signal_return_end[];


status_t
arch_commpage_init(void)
{
	fill_commpage_entry(COMMPAGE_ENTRY_PPC_THREAD_EXIT, ppc_user_thread_exit,
		ppc_user_thread_exit_end - ppc_user_thread_exit);
	fill_commpage_entry(COMMPAGE_ENTRY_PPC_SIGNAL_RETURN, ppc_signal_return,
		ppc_signal_return_end - ppc_signal_return);
	return B_OK;
}


status_t
arch_commpage_init_post_cpus(void)
{
	return B_OK;
}
