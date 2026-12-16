/*
** Copyright 2003, Axel Dörfler, axeld@pinc-software.de. All rights reserved.
** Distributed under the terms of the MIT License.
*/

#include "support/TLS.h"
#include "tls.h"


static int32 gNextSlot = TLS_FIRST_FREE_SLOT;


// PowerPC SysV reserves r2 for the thread pointer.
static inline void**
tls_base(void)
{
	void** base;
	asm volatile("mr %0, 2" : "=r"(base));
	return base;
}


int32
tls_allocate(void)
{
	int32 next = atomic_add(&gNextSlot, 1);
	if (next >= TLS_MAX_KEYS)
		return B_NO_MEMORY;

	return next;
}


void *
tls_get(int32 index)
{
	return tls_base()[index];
}


void **
tls_address(int32 index)
{
	return &tls_base()[index];
}


void
tls_set(int32 index, void *value)
{
	tls_base()[index] = value;
}

