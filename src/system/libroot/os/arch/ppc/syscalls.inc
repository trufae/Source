/*
** Copyright 2001, Travis Geiselbrecht. All rights reserved.
** Distributed under the terms of the NewOS License.
*/

#include <asm_defs.h>

#define PPC_SYSCALL(name, n) \
	.align 2; \
	FUNCTION(name): \
		li	%r0, n; \
		sc; \
		blr; \
	FUNCTION_END(name)

#define SYSCALL0(name, n) PPC_SYSCALL(name, n)
#define SYSCALL1(name, n) PPC_SYSCALL(name, n)
#define SYSCALL2(name, n) PPC_SYSCALL(name, n)
#define SYSCALL3(name, n) PPC_SYSCALL(name, n)
#define SYSCALL4(name, n) PPC_SYSCALL(name, n)
#define SYSCALL5(name, n) PPC_SYSCALL(name, n)
#define SYSCALL6(name, n) PPC_SYSCALL(name, n)
#define SYSCALL7(name, n) PPC_SYSCALL(name, n)
#define SYSCALL8(name, n) PPC_SYSCALL(name, n)
#define SYSCALL9(name, n) PPC_SYSCALL(name, n)
#define SYSCALL10(name, n) PPC_SYSCALL(name, n)
#define SYSCALL11(name, n) PPC_SYSCALL(name, n)
#define SYSCALL12(name, n) PPC_SYSCALL(name, n)
#define SYSCALL13(name, n) PPC_SYSCALL(name, n)
#define SYSCALL14(name, n) PPC_SYSCALL(name, n)
#define SYSCALL15(name, n) PPC_SYSCALL(name, n)
#define SYSCALL16(name, n) PPC_SYSCALL(name, n)
