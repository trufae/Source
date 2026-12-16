/*
 * Copyright 2005, Axel Dörfler, axeld@pinc-software.de.
 * Distributed under the terms of the MIT License.
 */

/**	This file contains the final part of the ".init" and ".fini" sections in
 *	the ELF executable. It is tightly connected to crti.S.
 *	Have a look at crti.S to find a description of what happens here.
 */

.section .init
	lwz		%r0, 20(%r1)
	addi	%r1, %r1, 16
	mtlr	%r0
	blr

.section .fini
	lwz		%r0, 20(%r1)
	addi	%r1, %r1, 16
	mtlr	%r0
	blr
