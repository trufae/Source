/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

#include <Drivers.h>
#include <KernelExport.h>
#include <keyboard_mouse_driver.h>

#include <kernel.h>
#include <platform/openfirmware/openfirmware.h>
#include <smp.h>
#include <util/AutoLock.h>

#include <string.h>


// The Mac99 development CD connects a Microsoft serial mouse to a
// dedicated QEMU 16550. Leave both on-board SCC channels to firmware.
static const char* kDevices[] = { "input/mouse/mac99/0", NULL };
static const char* kSerialNode = "/pci@f2000000/pci1b36,2@f";
static area_id sArea;
static volatile uint8* sUART;
static int32 sOpen;
static int32 sClosed;
static int32 sReading;
static bigtime_t sClickSpeed;
static bigtime_t sLastClick;
static uint32 sButtons;
static uint32 sLastButton;
static int32 sClicks;


static void
write_register(int reg, uint8 value)
{
	sUART[reg] = value;
	asm volatile("eieio" : : : "memory");
}


static status_t
mouse_open(const char* name, uint32 flags, void** cookie)
{
	if (atomic_test_and_set(&sOpen, 1, 0) != 0)
		return B_BUSY;

	*cookie = NULL;
	sClickSpeed = 500000;
	sLastClick = 0;
	sButtons = sLastButton = sClicks = 0;
	atomic_set(&sClosed, 0);
	write_register(3, 0x80);	// enable divisor latch
	write_register(0, 96);		// 1200 baud
	write_register(1, 0);
	write_register(3, 2);		// 7 data bits, no parity, 1 stop bit
	write_register(1, 0);		// poll with interrupts off
	write_register(2, 7);		// enable and clear FIFOs
	write_register(4, 3);		// assert DTR and RTS

	// QEMU sends "M3" followed by a serial Plug and Play identifier.
	// Its ASCII characters can look like motion and button packets.
	const bigtime_t deadline = system_time() + 500000;
	bool inID = false;
	while (system_time() < deadline) {
		if ((sUART[5] & 1) == 0) {
			snooze(1000);
			continue;
		}
		uint8 byte = sUART[0];
		if (byte == 0x08)
			inID = true;
		else if (inID && byte == 0x09)
			return B_OK;
	}
	write_register(4, 0);
	atomic_set(&sOpen, 0);
	return B_DEVICE_NOT_FOUND;
}


static status_t
mouse_close(void* cookie)
{
	atomic_set(&sClosed, 1);
	return B_OK;
}


static status_t
mouse_free(void* cookie)
{
	write_register(4, 0);
	atomic_set(&sOpen, 0);
	return B_OK;
}


static status_t
read_movement(mouse_movement& movement)
{
	uint8 packet[3];
	size_t count = 0;
	while (atomic_get(&sClosed) == 0) {
		if ((sUART[5] & 1) == 0) {
			status_t status = snooze_etc(5000, B_SYSTEM_TIMEBASE,
				B_RELATIVE_TIMEOUT | B_CAN_INTERRUPT);
			if (status != B_OK)
				return status;
			continue;
		}

		// Bit 6 marks the first byte. Resynchronize after a dropped byte.
		uint8 byte = sUART[0];
		if ((byte & 0x40) != 0)
			count = 0;
		else if (count == 0)
			continue;
		packet[count++] = byte;
		if (count < sizeof(packet))
			continue;

		uint8 header = packet[0];
		movement.timestamp = system_time();
		movement.xdelta = (int8)(((header & 3) << 6) | (packet[1] & 63));
		movement.ydelta = -(int8)(((header & 12) << 4) | (packet[2] & 63));
		movement.buttons = ((header & 0x20) >> 5) | ((header & 0x10) >> 3);
		uint32 pressed = movement.buttons & ~sButtons;
		if (pressed != 0) {
			if (pressed == sLastButton
				&& movement.timestamp - sLastClick < atomic_get64(&sClickSpeed)) {
				sClicks++;
			} else
				sClicks = 1;
			sLastClick = movement.timestamp;
			sLastButton = pressed;
		}
		sButtons = movement.buttons;
		movement.clicks = sClicks;
		return B_OK;
	}
	return B_DEV_NOT_READY;
}


static status_t
mouse_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	if (op == MS_SET_CLICKSPEED) {
		bigtime_t speed;
		if (!is_user_address_range(buffer, sizeof(speed))
			|| user_memcpy(&speed, buffer, sizeof(speed)) != B_OK) {
			return B_BAD_ADDRESS;
		}
		atomic_set64(&sClickSpeed, speed);
		return B_OK;
	}
	if (op != MS_READ)
		return B_DEV_INVALID_IOCTL;
	if (length != sizeof(mouse_movement))
		return B_BAD_VALUE;
	if (!is_user_address_range(buffer, length))
		return B_BAD_ADDRESS;
	if (atomic_test_and_set(&sReading, 1, 0) != 0)
		return B_BUSY;
	mouse_movement movement = {};
	status_t status = read_movement(movement);
	atomic_set(&sReading, 0);
	if (status != B_OK)
		return status;
	return user_memcpy(buffer, &movement, sizeof(movement));
}


static device_hooks sHooks = {
	mouse_open,
	mouse_close,
	mouse_free,
	mouse_control
};


int32 api_version = B_CUR_DRIVER_API_VERSION;


status_t
init_hardware()
{
	if (smp_get_num_cpus() != 1)
		return B_NOT_SUPPORTED;
	InterruptsLocker locker;
	return of_finddevice(kSerialNode) != OF_FAILED ? B_OK : B_DEVICE_NOT_FOUND;
}


status_t
init_driver()
{
	// Use BAR0 in UniNorth's PCI I/O window. The runner reserves slot F
	// specifically for the mouse, so unrelated serial ports are untouched.
	uint32 bar[5];
	{
		InterruptsLocker locker;
		intptr_t node = of_finddevice(kSerialNode);
		if (node == OF_FAILED
			|| of_getprop(node, "assigned-addresses", bar, sizeof(bar))
				!= sizeof(bar)
			|| (bar[0] & 0x030000ff) != 0x01000010 || bar[1] != 0
			|| bar[2] > 0x800000 - 8 || bar[2] % 8 != 0
			|| bar[3] != 0 || bar[4] != 8) {
			return B_DEVICE_NOT_FOUND;
		}
	}

	void* address;
	sArea = map_physical_memory("Mac99 mouse UART",
		0xf2000000 + ROUNDDOWN(bar[2], B_PAGE_SIZE), B_PAGE_SIZE,
		B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA
			| B_UNCACHED_MEMORY, &address);
	if (sArea < 0)
		return sArea;
	sUART = (volatile uint8*)address + bar[2] % B_PAGE_SIZE;
	dprintf("mac99_mouse: serial mouse at port %#" B_PRIx32 "\n", bar[2]);
	return B_OK;
}


void
uninit_driver()
{
	delete_area(sArea);
}


const char**
publish_devices()
{
	return kDevices;
}


device_hooks*
find_device(const char* name)
{
	return strcmp(name, kDevices[0]) == 0 ? &sHooks : NULL;
}
