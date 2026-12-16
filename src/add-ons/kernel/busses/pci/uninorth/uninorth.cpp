/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

#include <ByteOrder.h>
#include <KernelExport.h>
#include <bus/PCI.h>
#include <kernel.h>
#include <platform/openfirmware/openfirmware.h>
#include <smp.h>
#include <string.h>
#include <util/AutoLock.h>


#define UNINORTH_MODULE "busses/pci/uninorth/driver_v1"


static device_manager_info* sManager;
static area_id sAddressArea = -1;
static area_id sDataArea = -1;
static volatile uint32* sAddress;
static volatile uint8* sData;
static uint32 sSlots;


static float
supports_device(device_node* parent)
{
	const char* bus;
	if (sManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false) != B_OK
		|| strcmp(bus, "root") != 0 || smp_get_num_cpus() != 1) {
		return 0;
	}
	InterruptsLocker locker;
	return of_finddevice("/pci@f2000000") != OF_FAILED ? 1 : 0;
}


static status_t
register_device(device_node* parent)
{
	device_attr attributes[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE, { .string = "UniNorth PCI" } },
		{ B_DEVICE_FIXED_CHILD, B_STRING_TYPE,
			{ .string = "bus_managers/pci/root/driver_v1" } },
		{}
	};
	return sManager->register_node(parent, UNINORTH_MODULE, attributes, NULL, NULL);
}


static void
uninit_driver(void*)
{
	if (sDataArea >= 0)
		delete_area(sDataArea);
	if (sAddressArea >= 0)
		delete_area(sAddressArea);
	sDataArea = sAddressArea = -1;
}


static status_t
init_driver(device_node*, void** cookie)
{
	// Only expose firmware-enumerated OHCI slots. Probing BARs of devices
	// still owned by Open Firmware (notably MacIO) disrupts CD access.
	sSlots = 0;
	{
		InterruptsLocker locker;
		intptr_t bridge = of_finddevice("/pci@f2000000");
		if (bridge == OF_FAILED)
			return B_DEVICE_NOT_FOUND;
		for (intptr_t node = of_child(bridge); node != OF_FAILED && node != 0;
			node = of_peer(node)) {
			uint32 type, reg[5];
			if (of_getprop(node, "class-code", &type, 4) == 4 && type == 0x0c0310
				&& of_getprop(node, "reg", reg, sizeof(reg)) >= 4) {
				uint32 slot = (reg[0] >> 11) & 31;
				if (slot >= 11)
					sSlots |= 1U << slot;
			}
		}
	}
	if (sSlots == 0)
		return B_DEVICE_NOT_FOUND;

	void* address;
	uint32 flags = B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA | B_UNCACHED_MEMORY;
	sAddressArea = map_physical_memory("UniNorth PCI address", 0xf2800000,
		B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS, flags, &address);
	if (sAddressArea < 0)
		return sAddressArea;
	sAddress = (volatile uint32*)address;
	sDataArea = map_physical_memory("UniNorth PCI data", 0xf2c00000,
		B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS, flags, &address);
	if (sDataArea < 0) {
		status_t status = sDataArea;
		uninit_driver(NULL);
		return status;
	}
	sData = (volatile uint8*)address;
	*cookie = &sSlots;
	dprintf("uninorth: OHCI PCI slots %#" B_PRIx32 "\n", sSlots);
	return B_OK;
}


static status_t
access_config(uint8 bus, uint8 device, uint8 function, uint16 offset,
	uint8 size, uint32& value, bool write)
{
	if (bus != 0 || device > 31
		|| function >= 8 || offset >= 256 || (size != 1 && size != 2 && size != 4)
		|| offset % size != 0) {
		return B_BAD_VALUE;
	}

	if ((sSlots & (1U << device)) == 0)
		return write ? B_DEVICE_NOT_FOUND : B_OK;

	InterruptsLocker locker;
	uint32 saved = *sAddress;
	*sAddress = B_HOST_TO_LENDIAN_INT32((1U << device) | (function << 8)
		| (offset & 0xfc));
	asm volatile("sync" : : : "memory");
	volatile uint8* data = sData + (offset & 7);
	if (write) {
		if (size == 4)
			*(volatile uint32*)data = B_HOST_TO_LENDIAN_INT32(value);
		else if (size == 2)
			*(volatile uint16*)data = B_HOST_TO_LENDIAN_INT16(value);
		else
			*data = value;
	} else {
		if (size == 4)
			value = B_LENDIAN_TO_HOST_INT32(*(volatile uint32*)data);
		else if (size == 2)
			value = B_LENDIAN_TO_HOST_INT16(*(volatile uint16*)data);
		else
			value = *data;
	}
	asm volatile("sync" : : : "memory");
	*sAddress = saved;
	asm volatile("sync" : : : "memory");
	return B_OK;
}


static pci_controller_module_info sController = {
	.info = {
		.info = { .name = UNINORTH_MODULE },
		.supports_device = supports_device,
		.register_device = register_device,
		.init_driver = init_driver,
		.uninit_driver = uninit_driver
	},
	.read_pci_config = [](void*, uint8 bus, uint8 dev, uint8 fn, uint16 offset,
		uint8 size, uint32* value) {
		*value = 0xffffffff;
		return access_config(bus, dev, fn, offset, size, *value, false);
	},
	.write_pci_config = [](void*, uint8 bus, uint8 dev, uint8 fn, uint16 offset,
		uint8 size, uint32 value) {
		return access_config(bus, dev, fn, offset, size, value, true);
	},
	.get_max_bus_devices = [](void*, int32* count) -> status_t {
		*count = 32;
		return B_OK;
	},
	.read_pci_irq = [](void*, uint8, uint8, uint8, uint8, uint8*) -> status_t {
		return B_UNSUPPORTED;
	},
	.write_pci_irq = [](void*, uint8, uint8, uint8, uint8, uint8) -> status_t {
		return B_UNSUPPORTED;
	},
	.get_range = [](void*, uint32, pci_resource_range*) -> status_t {
		return B_BAD_INDEX;
	}
};


_EXPORT module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&sManager },
	{}
};


_EXPORT module_info* modules[] = {
	(module_info*)&sController, NULL
};
