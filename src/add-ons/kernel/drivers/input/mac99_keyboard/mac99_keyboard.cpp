/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

#include <ByteOrder.h>
#include <Drivers.h>
#include <KernelExport.h>
#include <PCI.h>

#include <kernel.h>
#include <platform/openfirmware/openfirmware.h>
#include <smp.h>
#include <util/AutoLock.h>
#include <virtio_defs.h>
#include <virtio_input_driver.h>
#include "virtio_pci.h"

#include <string.h>


// The Mac99 development machine has no native UniNorth PCI bus manager.
// Use the dedicated QEMU input device in slot 16 and the existing VirtIO
// input server add-on. All modern VirtIO fields are little-endian.
static const char* kNode = "/pci@f2000000/pci1af4,1052@10";
static const char* kDevices[] = { "input/virtio/0/raw", NULL };
static const uint16 kSize = 64;

struct EventQueue {
	VirtioDesc descriptors[kSize];
	uint16 availableFlags;
	uint16 availableIndex;
	uint16 available[kSize];
	uint16 usedFlags;
	uint16 usedIndex;
	VirtioUsedItem used[kSize];
	VirtioInputPacket packets[kSize];
};

static_assert(sizeof(EventQueue) <= B_PAGE_SIZE, "Input queue must fit one page");

static area_id sIndexArea = -1;
static area_id sDataArea = -1;
static area_id sRegisterArea = -1;
static area_id sQueueArea = -1;
static volatile uint32* sIndex;
static volatile uint8* sData;
static volatile virtio_pci_common_cfg* sConfig;
static volatile uint16* sNotify;
static volatile EventQueue* sQueue;
static uint16 sCommand;
static bool sEnabled;
static uint16 sConsumed;
static int32 sOpen;
static int32 sClosed;
static int32 sReading;


static void
sync_io()
{
	asm volatile("sync" : : : "memory");
}


static area_id
map_registers(phys_addr_t base, size_t size, void** address)
{
	return map_physical_memory("Mac99 keyboard registers", base, size,
		B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA
			| B_UNCACHED_MEMORY, address);
}


static status_t
set_bus_master(bool enable)
{
	// UniNorth type 0 transactions select the slot with a one-hot bit.
	// Serialize with Open Firmware, which also uses the configuration port.
	InterruptsLocker locker;
	uint32 previous = *sIndex;
	*sIndex = B_HOST_TO_LENDIAN_INT32(1 << 16);
	sync_io();
	status_t status = B_DEVICE_NOT_FOUND;
	if (B_LENDIAN_TO_HOST_INT32(*(volatile uint32*)sData) == 0x10521af4) {
		volatile uint16* command = (volatile uint16*)(sData + PCI_command);
		if (enable)
			sCommand = B_LENDIAN_TO_HOST_INT16(*command);
		*command = B_HOST_TO_LENDIAN_INT16(enable
			? sCommand | PCI_command_master | PCI_command_memory : sCommand);
		sync_io();
		sEnabled = enable;
		status = B_OK;
	}
	*sIndex = previous;
	sync_io();
	return status;
}


static status_t
start_keyboard()
{
	physical_entry page;
	status_t status = get_memory_map((void*)sQueue, B_PAGE_SIZE, &page, 1);
	if (status != B_OK)
		return status;
	memset((void*)sQueue, 0, B_PAGE_SIZE);
	sConsumed = 0;
	for (uint16 i = 0; i < kSize; i++) {
		volatile VirtioDesc& desc = sQueue->descriptors[i];
		desc.addr = B_HOST_TO_LENDIAN_INT64(page.address
			+ offsetof(EventQueue, packets) + i * sizeof(VirtioInputPacket));
		desc.len = B_HOST_TO_LENDIAN_INT32(sizeof(VirtioInputPacket));
		desc.flags = B_HOST_TO_LENDIAN_INT16(kVringDescFlagsWrite);
		sQueue->available[i] = B_HOST_TO_LENDIAN_INT16(i);
	}
	sQueue->availableFlags = B_HOST_TO_LENDIAN_INT16(1); // poll, no interrupts
	sQueue->availableIndex = B_HOST_TO_LENDIAN_INT16(kSize);

	status = set_bus_master(true);
	if (status != B_OK)
		return status;
	sConfig->device_status = 0;
	sync_io();
	if (sConfig->device_status != 0)
		return B_DEV_NOT_READY;
	sConfig->device_status = kVirtioConfigSAcknowledge;
	sync_io();
	uint8 state = kVirtioConfigSAcknowledge | kVirtioConfigSDriver;
	sConfig->device_status = state;
	sync_io();

	// Negotiate VIRTIO_F_VERSION_1 only, using the split ring format.
	sConfig->device_feature_select = B_HOST_TO_LENDIAN_INT32(1);
	sync_io();
	if ((B_LENDIAN_TO_HOST_INT32(sConfig->device_feature) & 1) == 0)
		return B_NOT_SUPPORTED;
	sConfig->driver_feature_select = 0;
	sync_io();
	sConfig->driver_feature = 0;
	sync_io();
	sConfig->driver_feature_select = B_HOST_TO_LENDIAN_INT32(1);
	sync_io();
	sConfig->driver_feature = B_HOST_TO_LENDIAN_INT32(1);
	sync_io();
	state |= kVirtioConfigSFeaturesOk;
	sConfig->device_status = state;
	sync_io();
	if (sConfig->device_status != state)
		return B_NOT_SUPPORTED;

	// Queue zero is the event queue. Mac99's QEMU BAR4 has common
	// configuration at 0 and the notification page at 0x3000.
	sConfig->queue_select = 0;
	sync_io();
	if (B_LENDIAN_TO_HOST_INT16(sConfig->queue_size) < kSize
		|| sConfig->queue_notify_off != 0) {
		return B_NOT_SUPPORTED;
	}
	sConfig->queue_size = B_HOST_TO_LENDIAN_INT16(kSize);
	sConfig->queue_desc = B_HOST_TO_LENDIAN_INT64(page.address);
	sConfig->queue_avail = B_HOST_TO_LENDIAN_INT64(page.address
		+ offsetof(EventQueue, availableFlags));
	sConfig->queue_used = B_HOST_TO_LENDIAN_INT64(page.address
		+ offsetof(EventQueue, usedFlags));
	sync_io();
	sConfig->queue_enable = B_HOST_TO_LENDIAN_INT16(1);
	sync_io();
	sConfig->device_status = state | kVirtioConfigSDriverOk;
	sync_io();
	*sNotify = 0;
	sync_io();
	return B_OK;
}


static status_t
read_packet(VirtioInputPacket& packet)
{
	while (sConsumed == B_LENDIAN_TO_HOST_INT16(sQueue->usedIndex)) {
		if (atomic_get(&sClosed) != 0)
			return B_CANCELED;
		status_t result = snooze_etc(5000, B_SYSTEM_TIMEBASE,
			B_RELATIVE_TIMEOUT | B_CAN_INTERRUPT);
		if (result != B_OK)
			return result;
	}
	sync_io();
	const volatile VirtioUsedItem& item = sQueue->used[sConsumed % kSize];
	uint32 id = B_LENDIAN_TO_HOST_INT32(item.id);
	if (id >= kSize || B_LENDIAN_TO_HOST_INT32(item.len) != sizeof(packet))
		return B_BAD_DATA;

	const volatile VirtioInputPacket& event = sQueue->packets[id];
	packet.type = B_LENDIAN_TO_HOST_INT16(event.type);
	packet.code = B_LENDIAN_TO_HOST_INT16(event.code);
	packet.value = B_LENDIAN_TO_HOST_INT32(event.value);
	sQueue->available[sConsumed % kSize] = B_HOST_TO_LENDIAN_INT16(id);
	sConsumed++;
	sync_io();
	sQueue->availableIndex = B_HOST_TO_LENDIAN_INT16(sConsumed + kSize);
	sync_io();
	*sNotify = 0;
	sync_io();
	return B_OK;
}


static status_t
keyboard_open(const char* name, uint32 flags, void** cookie)
{
	if (atomic_test_and_set(&sOpen, 1, 0) != 0)
		return B_BUSY;
	atomic_set(&sClosed, 0);
	*cookie = NULL;
	return B_OK;
}


static status_t
keyboard_close(void* cookie)
{
	atomic_set(&sClosed, 1);
	return B_OK;
}


static status_t
keyboard_free(void* cookie)
{
	atomic_set(&sOpen, 0);
	return B_OK;
}


static status_t
keyboard_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	if (op == virtioInputGetType) {
		VirtioInputType type = kVirtioInputKeyboard;
		if (length != sizeof(type) || !is_user_address_range(buffer, length))
			return B_BAD_VALUE;
		return user_memcpy(buffer, &type, sizeof(type));
	}
	if (op != virtioInputRead)
		return B_DEV_INVALID_IOCTL;
	VirtioInputPacket packet;
	if (length != sizeof(packet) || !is_user_address_range(buffer, length))
		return B_BAD_VALUE;
	if (atomic_test_and_set(&sReading, 1, 0) != 0)
		return B_BUSY;
	status_t status = read_packet(packet);
	atomic_set(&sReading, 0);
	if (status != B_OK)
		return status;
	return user_memcpy(buffer, &packet, sizeof(packet));
}


static device_hooks sHooks = {
	keyboard_open,
	keyboard_close,
	keyboard_free,
	keyboard_control
};


int32 api_version = B_CUR_DRIVER_API_VERSION;


status_t
init_hardware()
{
	if (smp_get_num_cpus() != 1)
		return B_NOT_SUPPORTED;
	InterruptsLocker locker;
	return of_finddevice(kNode) != OF_FAILED ? B_OK : B_DEVICE_NOT_FOUND;
}


status_t
init_driver()
{
	uint32 bar[5];
	{
		InterruptsLocker locker;
		intptr_t node = of_finddevice(kNode);
		if (node == OF_FAILED
			|| of_getprop(node, "assigned-addresses", bar, sizeof(bar)) != sizeof(bar)
			|| (bar[0] & 0x0300ffff) != 0x03008020 || bar[1] != 0
			|| bar[2] < 0x80000000 || bar[2] > 0x8fffc000
			|| bar[2] % B_PAGE_SIZE != 0 || bar[3] != 0 || bar[4] != 0x4000) {
			return B_DEVICE_NOT_FOUND;
		}
	}
	void* address;
	status_t status = sIndexArea = map_registers(0xf2800000, B_PAGE_SIZE, &address);
	if (status < 0)
		return status;
	sIndex = (volatile uint32*)address;
	status = sDataArea = map_registers(0xf2c00000, B_PAGE_SIZE, &address);
	if (status >= 0) {
		sData = (volatile uint8*)address;
		status = sRegisterArea = map_registers(bar[2], bar[4], &address);
	}
	if (status >= 0) {
		sConfig = (volatile virtio_pci_common_cfg*)address;
		sNotify = (volatile uint16*)((uint8*)address + 0x3000);
		status = sQueueArea = create_area("Mac99 keyboard queue", &address,
			B_ANY_KERNEL_ADDRESS, B_PAGE_SIZE, B_CONTIGUOUS,
			B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	}
	if (status >= 0) {
		sQueue = (volatile EventQueue*)address;
		status = start_keyboard();
	}
	if (status != B_OK) {
		dprintf("mac99_keyboard: initialization failed: %s\n", strerror(status));
		uninit_driver();
	} else
		dprintf("mac99_keyboard: VirtIO keyboard ready\n");
	return status;
}


void
uninit_driver()
{
	if (sEnabled) {
		sConfig->device_status = 0;
		sync_io();
		set_bus_master(false);
	}
	if (sQueueArea >= 0)
		delete_area(sQueueArea);
	if (sRegisterArea >= 0)
		delete_area(sRegisterArea);
	if (sDataArea >= 0)
		delete_area(sDataArea);
	if (sIndexArea >= 0)
		delete_area(sIndexArea);
	sQueueArea = sRegisterArea = sDataArea = sIndexArea = -1;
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
