/*
 * Copyright 2003-2011, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 * 		Axel Dörfler <axeld@pinc-software.de>
 * 		Ingo Weinhold <bonefish@cs.tu-berlin.de>
 *
 * Copyright 2001, Travis Geiselbrecht. All rights reserved.
 * Distributed under the terms of the NewOS License.
 */


#include <arch/cpu.h>
#include <arch/thread.h>
#include <arch_int.h>
#include <commpage.h>
#include <smp.h>
#include <boot/stage2.h>
#include <kernel.h>
#include <thread.h>
#include <vm/vm_types.h>
#include <vm/VMAddressSpace.h>
//#include <arch/vm_translation_map.h>

#include <string.h>

// Valid initial arch_thread state. We just memcpy() it when initializing
// a new thread structure.
static struct arch_thread sInitialState;

// Helper function for thread creation, defined in arch_asm.S.
extern "C" void ppc_kernel_thread_root();
extern "C" void ppc_enter_userspace(iframe* frame) __attribute__((noreturn));


void
ppc_push_iframe(struct iframe_stack *stack, struct iframe *frame)
{
	ASSERT(stack->index < IFRAME_TRACE_DEPTH);
	stack->frames[stack->index++] = frame;
}


void
ppc_pop_iframe(struct iframe_stack *stack)
{
	ASSERT(stack->index > 0);
	stack->index--;
}


/**	Returns the current iframe structure of the running thread.
 *	This function must only be called in a context where it's actually
 *	sure that such iframe exists; ie. from syscalls, but usually not
 *	from standard kernel threads.
 */
static struct iframe *
ppc_get_current_iframe(void)
{
	Thread *thread = thread_get_current_thread();

	ASSERT(thread->arch_info.iframes.index >= 0);
	return thread->arch_info.iframes.frames[thread->arch_info.iframes.index - 1];
}


/** \brief Returns the current thread's topmost (i.e. most recent)
 *  userland->kernel transition iframe (usually the first one, save for
 *  interrupts in signal handlers).
 *  \return The iframe, or \c NULL, if there is no such iframe (e.g. when
 *          the thread is a kernel thread).
 */
struct iframe *
ppc_get_user_iframe(void)
{
	Thread *thread = thread_get_current_thread();
	int i;

	for (i = thread->arch_info.iframes.index - 1; i >= 0; i--) {
		struct iframe *frame = thread->arch_info.iframes.frames[i];
		if (frame->srr1 & MSR_PRIVILEGE_LEVEL)
			return frame;
	}

	return NULL;
}


// #pragma mark -


status_t
arch_thread_init(struct kernel_args *args)
{
	// Initialize the static initial arch_thread state (sInitialState).
	// Currently nothing to do, i.e. zero initialized is just fine.

	return B_OK;
}


status_t
arch_team_init_team_struct(Team *team, bool kernel)
{
	// Nothing to do. The structure is empty.
	return B_OK;
}


status_t
arch_thread_init_thread_struct(Thread *thread)
{
	// set up an initial state (stack & fpu)
	memcpy(&thread->arch_info, &sInitialState, sizeof(struct arch_thread));

	return B_OK;
}


void
arch_thread_init_kthread_stack(Thread* thread, void* _stack, void* _stackTop,
	void (*function)(void*), const void* data)
{
	// Leave an aligned, terminating linkage frame below the cloned data.
	addr_t* stack = (addr_t*)ROUNDDOWN((addr_t)_stackTop, 16) - 4;

	// Match ppc_context_switch(): LR, CR, r2, r13-r31, f13-f31.
	const size_t registerCount = 22 + 2 * 19;
	stack -= registerCount;
	memset(stack, 0, (registerCount + 4) * sizeof(addr_t));
	stack[0] = (addr_t)&ppc_kernel_thread_root;
	stack[3] = (addr_t)function;
	stack[4] = (addr_t)data;
	thread->arch_info.sp = stack;
}


status_t
arch_thread_init_tls(Thread *thread)
{
	thread->user_local_storage = thread->user_stack_base + thread->user_stack_size;
	return B_OK;
}


void
arch_thread_context_switch(Thread *t_from, Thread *t_to)
{
	ppc_get_cpu_exception_context(smp_get_current_cpu())->kernel_stack
		= (void*)t_to->kernel_stack_top;

	if (t_to->team->address_space != NULL) {
		// the target thread has is user space
		if (t_from->team != t_to->team) {
			// switching to a new address space
			ppc_translation_map_change_asid(
				t_to->team->address_space->TranslationMap());
		}
	}

	ppc_context_switch(&t_from->arch_info.sp, t_to->arch_info.sp);
}


void
arch_thread_dump_info(void *info)
{
	struct arch_thread *at = (struct arch_thread *)info;

	dprintf("\tsp: %p\n", at->sp);
}


status_t
arch_thread_enter_userspace(Thread *thread, addr_t entry, void *arg1, void *arg2)
{
	if (!IS_USER_ADDRESS(entry) || (entry & 3) != 0)
		return B_BAD_ADDRESS;

	addr_t commpage = (addr_t)thread->team->commpage_address;
	iframe frame = {};
	frame.srr0 = entry;
	frame.srr1 = MSR_PRIVILEGE_LEVEL | MSR_EXCEPTIONS_ENABLED | MSR_FP_AVAILABLE
		| MSR_MACHINE_CHECK_ENABLED | MSR_INST_ADDRESS_TRANSLATION
		| MSR_DATA_ADDRESS_TRANSLATION;
	frame.r1 = ROUNDDOWN(thread->user_local_storage, 16) - 16;
	frame.r2 = thread->user_local_storage;
	frame.r3 = (addr_t)arg1;
	frame.r4 = (addr_t)arg2;
	frame.lr = commpage + ((addr_t*)commpage)[COMMPAGE_ENTRY_PPC_THREAD_EXIT];

	disable_interrupts();
	thread_at_kernel_exit_no_signals();
	ppc_enter_userspace(&frame);
}


bool
arch_on_signal_stack(Thread* thread)
{
	iframe* frame = ppc_get_user_iframe();
	return frame != NULL && frame->r1 >= thread->signal_stack_base
		&& frame->r1 - thread->signal_stack_base < thread->signal_stack_size;
}


status_t
arch_setup_signal_frame(Thread* thread, struct sigaction* action,
	signal_frame_data* data)
{
	iframe* frame = ppc_get_user_iframe();
	if (frame == NULL)
		return B_BAD_VALUE;

	// Nonvolatile registers are preserved by the handler's PPC ABI.
	// The interrupt frame stores register groups in descending order.
	vregs& regs = data->context.uc_mcontext;
	regs = {};
	regs.pc = frame->srr0;
	regs.lr = frame->lr;
	regs.cr = frame->cr;
	regs.xer = frame->xer;
	regs.ctr = frame->ctr;
	regs.msr = frame->srr1;
	regs.fpscr = frame->fpscr;
	regs.r0 = frame->r0;
	regs.r1 = frame->r1;
	regs.r2 = frame->r2;
	regs.r3 = frame->r3;
	regs.r4 = frame->r4;
	regs.r5 = frame->r5;
	regs.r6 = frame->r6;
	regs.r7 = frame->r7;
	regs.r8 = frame->r8;
	regs.r9 = frame->r9;
	regs.r10 = frame->r10;
	regs.r11 = frame->r11;
	regs.r12 = frame->r12;
	regs.f0 = frame->f0;
	regs.f1 = frame->f1;
	regs.f2 = frame->f2;
	regs.f3 = frame->f3;
	regs.f4 = frame->f4;
	regs.f5 = frame->f5;
	regs.f6 = frame->f6;
	regs.f7 = frame->f7;
	regs.f8 = frame->f8;
	regs.f9 = frame->f9;
	regs.f10 = frame->f10;
	regs.f11 = frame->f11;
	regs.f12 = frame->f12;
	regs.f13 = frame->f13;
	signal_get_user_stack(frame->r1, &data->context.uc_stack);
	data->syscall_restart_return_value = thread->arch_info.syscallArgs;

	addr_t top = frame->r1;
	if (thread->signal_stack_enabled && (action->sa_flags & SA_ONSTACK) != 0
		&& !arch_on_signal_stack(thread)) {
		top = thread->signal_stack_base + thread->signal_stack_size;
	}
	addr_t stack = ROUNDDOWN(top - sizeof(*data), 16) - 16;
	if (!is_user_address_range((void*)stack, sizeof(*data) + 16))
		return B_BAD_ADDRESS;
	signal_frame_data* userData = (signal_frame_data*)(stack + 16);
	if (user_memcpy(userData, data, sizeof(*data)) != B_OK
		|| user_memcpy((void*)stack, &frame->r1, sizeof(frame->r1)) != B_OK) {
		return B_BAD_ADDRESS;
	}

	addr_t commpage = (addr_t)thread->team->commpage_address;
	frame->lr = commpage + ((addr_t*)commpage)[COMMPAGE_ENTRY_PPC_SIGNAL_RETURN];
	frame->srr0 = (addr_t)data->handler;
	frame->r1 = stack;
	frame->r3 = data->info.si_signo;
	if (data->siginfo_handler) {
		frame->r4 = (addr_t)&userData->info;
		frame->r5 = (addr_t)&userData->context;
		frame->r6 = (addr_t)data->user_data;
	} else {
		frame->r4 = (addr_t)data->user_data;
		frame->r5 = (addr_t)&userData->context.uc_mcontext;
	}
	return B_OK;
}


int64
arch_restore_signal_frame(signal_frame_data* data)
{
	iframe* frame = ppc_get_user_iframe();
	const vregs& regs = data->context.uc_mcontext;
	thread_get_current_thread()->arch_info.syscallArgs
		= data->syscall_restart_return_value;
	// Keep the kernel-supplied user MSR in the syscall frame.
	frame->srr0 = regs.pc;
	frame->lr = regs.lr;
	frame->cr = regs.cr;
	frame->xer = regs.xer;
	frame->ctr = regs.ctr;
	frame->fpscr = regs.fpscr;
	frame->r0 = regs.r0;
	frame->r1 = regs.r1;
	frame->r2 = regs.r2;
	frame->r5 = regs.r5;
	frame->r6 = regs.r6;
	frame->r7 = regs.r7;
	frame->r8 = regs.r8;
	frame->r9 = regs.r9;
	frame->r10 = regs.r10;
	frame->r11 = regs.r11;
	frame->r12 = regs.r12;
	frame->f0 = regs.f0;
	frame->f1 = regs.f1;
	frame->f2 = regs.f2;
	frame->f3 = regs.f3;
	frame->f4 = regs.f4;
	frame->f5 = regs.f5;
	frame->f6 = regs.f6;
	frame->f7 = regs.f7;
	frame->f8 = regs.f8;
	frame->f9 = regs.f9;
	frame->f10 = regs.f10;
	frame->f11 = regs.f11;
	frame->f12 = regs.f12;
	frame->f13 = regs.f13;
	// The dispatcher writes the 64-bit return value to r3:r4.
	return ((uint64)regs.r3 << 32) | regs.r4;
}


void
arch_store_fork_frame(arch_fork_arg* arg)
{
	arg->frame = *ppc_get_user_iframe();
	arg->frame.r3 = 0;
}


void
arch_restore_fork_frame(arch_fork_arg* arg)
{
	disable_interrupts();
	thread_at_kernel_exit_no_signals();
	ppc_enter_userspace(&arg->frame);
}
