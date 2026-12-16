/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * Apple UniNorth GMAC, single-CPU Open Firmware boot. The two GEM DMA
 * rings are polled until the platform can route PCI interrupts.
 */

#include <ByteOrder.h>
#include <KernelExport.h>
#include <PCI.h>
#include <ether_driver.h>
#include <net/if_media.h>
#include <string.h>

#include <kernel.h>
#include <platform/openfirmware/openfirmware.h>
#include <smp.h>
#include <util/AutoLock.h>


enum {
	kMask = 0x10,
	kReset = 0x1010,
	kTxKick = 0x2000, kTxConfig = 0x2004, kTxBase = 0x2008, kTxDone = 0x2100,
	kRxConfig = 0x4000, kRxBase = 0x4004, kRxKick = 0x4100, kRxDone = 0x4104,
	kMacTx = 0x6030, kMacRx = 0x6034, kInterface = 0x603c,
	kMaxFrame = 0x6054, kAddress = 0x6080, kMii = 0x620c, kMiiConfig = 0x6210
};

static const uint32 kCount = 32;
static const uint32 kBufferSize = 2048;
static const uint32 kFrameSize = 1514;
static const uint32 kOwned = 1U << 31;

struct Descriptor {
	uint64 flags;
	uint64 address;
};

struct Rings {
	Descriptor rx[kCount];
	alignas(2048) Descriptor tx[kCount];
	alignas(2048) uint8 receive[kCount][kBufferSize];
	uint8 transmit[kCount][kBufferSize];
};


static const char* kDevices[] = { "net/gmac/0", NULL };
static area_id sAreas[4] = { -1, -1, -1, -1 };
static volatile uint32* sIndex;
static volatile uint8* sData;
static volatile uint32* sRegisters;
static Rings* sRings;
static uint32 sSelect;
static uint32 sDevice;
static uint16 sCommand;
static bool sEnabled;
static uint8 sAddress[6];
static uint32 sPhy;
static uint32 sRx;
static uint32 sTx;
static int32 sOpen;
static int32 sClosed;
static mutex sRxLock = MUTEX_INITIALIZER("GMAC receive");
static mutex sTxLock = MUTEX_INITIALIZER("GMAC transmit");
static mutex sPhyLock = MUTEX_INITIALIZER("GMAC PHY");


static inline void
sync_io()
{
	asm volatile("sync" : : : "memory");
}


static uint32
read_reg(uint32 reg)
{
	uint32 value = B_LENDIAN_TO_HOST_INT32(sRegisters[reg / 4]);
	sync_io();
	return value;
}


static void
write_reg(uint32 reg, uint32 value)
{
	sRegisters[reg / 4] = B_HOST_TO_LENDIAN_INT32(value);
	sync_io();
}


static status_t
enable_dma(bool enable)
{
	// UniNorth type 0 PCI configuration. Serialize access with OF and
	// restore the previous address before reenabling interrupts.
	InterruptsLocker locker;
	uint32 saved = *sIndex;
	*sIndex = B_HOST_TO_LENDIAN_INT32(sSelect);
	sync_io();
	status_t status = B_DEVICE_NOT_FOUND;
	if (B_LENDIAN_TO_HOST_INT32(*(volatile uint32*)sData) == sDevice) {
		volatile uint16* command = (volatile uint16*)(sData + PCI_command);
		if (enable)
			sCommand = B_LENDIAN_TO_HOST_INT16(*command);
		*command = B_HOST_TO_LENDIAN_INT16(enable
			? sCommand | PCI_command_memory | PCI_command_master : sCommand);
		sync_io();
		sEnabled = enable;
		status = B_OK;
	}
	*sIndex = saved;
	sync_io();
	return status;
}


static uint16
read_phy(uint32 reg)
{
	write_reg(kMii, 0x60020000 | (sPhy << 23) | (reg << 18));
	for (int i = 0; i < 100; i++) {
		uint32 value = read_reg(kMii);
		if ((value & 0x10000) != 0)
			return value & 0xffff;
		spin(10);
	}
	return 0xffff;
}


static status_t
reset_gmac()
{
	write_reg(kMask, 0xffffffff);
	write_reg(kReset, 3);
	for (int i = 0; i < 100; i++) {
		if ((read_reg(kReset) & 3) == 0)
			return B_OK;
		spin(100);
	}
	return B_TIMED_OUT;
}


static status_t
start_gmac()
{
	physical_entry entry;
	status_t status = get_memory_map(sRings, sizeof(Rings), &entry, 1);
	if (status != B_OK)
		return status;
	status = enable_dma(true);
	if (status != B_OK)
		return status;
	status = reset_gmac();
	if (status != B_OK)
		return status;

	write_reg(kMiiConfig, 0);
	for (sPhy = 0; sPhy < 32; sPhy++) {
		uint16 id = read_phy(2);
		if (id != 0xffff && id != 0)
			break;
	}
	if (sPhy == 32)
		return B_DEVICE_NOT_FOUND;

	memset(sRings, 0, sizeof(Rings));
	for (uint32 i = 0; i < kCount; i++) {
		sRings->rx[i].flags = B_HOST_TO_LENDIAN_INT64(kOwned | (kBufferSize << 16));
		sRings->rx[i].address = B_HOST_TO_LENDIAN_INT64(entry.address
			+ offsetof(Rings, receive) + i * kBufferSize);
		sRings->tx[i].address = B_HOST_TO_LENDIAN_INT64(entry.address
			+ offsetof(Rings, transmit) + i * kBufferSize);
	}
	sRx = sTx = 0;
	sync_io();
	write_reg(kRxBase + 4, 0);
	write_reg(kRxBase, entry.address);
	write_reg(kTxBase + 4, 0);
	write_reg(kTxBase, entry.address + offsetof(Rings, tx));
	for (int i = 0; i < 3; i++) {
		int offset = 4 - 2 * i;
		write_reg(kAddress + i * 4, sAddress[offset] << 8 | sAddress[offset + 1]);
	}
	write_reg(kMaxFrame, kFrameSize + 4);
	write_reg(kInterface, 1);	// MII output
	write_reg(kTxConfig, 1);	// 32 descriptors per ring
	write_reg(kRxConfig, 1);
	write_reg(kRxKick, kCount - 4);
	write_reg(kMacTx, 7);		// full duplex
	write_reg(kMacRx, 0x15);	// strip FCS and accept multicast
	return B_OK;
}


static status_t
gmac_open(const char*, uint32, void** cookie)
{
	if (atomic_test_and_set(&sOpen, 1, 0) != 0)
		return B_BUSY;
	atomic_set(&sClosed, 0);
	*cookie = sRings;
	return B_OK;
}


static status_t
gmac_close(void*)
{
	atomic_set(&sClosed, 1);
	return B_OK;
}


static status_t
gmac_free(void*)
{
	atomic_set(&sOpen, 0);
	return B_OK;
}


static status_t
gmac_read(void*, off_t, void* buffer, size_t* length)
{
	MutexLocker locker(&sRxLock);
	size_t capacity = *length;
	*length = 0;
	while (atomic_get(&sClosed) == 0) {
		if (read_reg(kRxDone) == sRx) {
			status_t status = snooze_etc(2000, B_SYSTEM_TIMEBASE,
				B_RELATIVE_TIMEOUT | B_CAN_INTERRUPT);
			if (status != B_OK)
				return status;
			continue;
		}
		uint64 flags = B_LENDIAN_TO_HOST_INT64(sRings->rx[sRx].flags);
		uint32 size = (flags >> 16) & 0x7fff;
		status_t status = B_BAD_DATA;
		if ((flags & (kOwned | (1ULL << 62))) == 0 && size >= 14
			&& size <= kFrameSize && size <= capacity) {
			status = user_memcpy(buffer, sRings->receive[sRx], size);
		}
		sRings->rx[sRx].flags = B_HOST_TO_LENDIAN_INT64(kOwned | (kBufferSize << 16));
		sync_io();
		sRx = (sRx + 1) % kCount;
		// Hardware fetches descriptors in groups of four.
		if (sRx % 4 == 0)
			write_reg(kRxKick, (sRx + kCount - 4) % kCount);
		if (status == B_OK)
			*length = size;
		return status;
	}
	return B_CANCELED;
}


static status_t
gmac_write(void*, off_t, const void* buffer, size_t* length)
{
	MutexLocker locker(&sTxLock);
	size_t size = *length;
	*length = 0;
	if (size < 14 || size > kFrameSize)
		return B_BAD_VALUE;
	uint32 next = (sTx + 1) % kCount;
	if (next == read_reg(kTxDone))
		return B_WOULD_BLOCK;
	uint8* packet = sRings->transmit[sTx];
	status_t status = user_memcpy(packet, buffer, size);
	if (status != B_OK)
		return status;
	*length = size;
	if (size < 60) {
		memset(packet + size, 0, 60 - size);
		size = 60;
	}
	// Start and end of frame in a single descriptor.
	sRings->tx[sTx].flags = B_HOST_TO_LENDIAN_INT64(0xc0000000U | size);
	sync_io();
	sTx = next;
	write_reg(kTxKick, sTx);
	return B_OK;
}


static status_t
gmac_control(void*, uint32 op, void* data, size_t length)
{
	switch (op) {
		case ETHER_INIT:
		case ETHER_ADDMULTI:
		case ETHER_REMMULTI:
			return B_OK;

		case ETHER_GETADDR:
			if (length != sizeof(sAddress))
				return B_BAD_VALUE;
			return user_memcpy(data, sAddress, length);

		case ETHER_GETFRAMESIZE:
			if (length != sizeof(kFrameSize))
				return B_BAD_VALUE;
			return user_memcpy(data, &kFrameSize, length);

		case ETHER_GET_LINK_STATE:
		{
			if (length != sizeof(ether_link_state_t))
				return B_BAD_VALUE;
			MutexLocker locker(&sPhyLock);
			ether_link_state_t link = {};
			link.media = IFM_ETHER;
			read_phy(1); // Clear latched link loss before sampling again.
			uint16 state = read_phy(1);
			if (state != 0xffff && (state & 4) != 0) {
				uint16 modes = read_phy(4) & read_phy(5);
				bool fast = (modes & 0x180) != 0;
				bool full = (modes & (fast ? 0x100 : 0x40)) != 0;
				link.media |= IFM_ACTIVE | (fast ? IFM_100_TX : IFM_10_T)
					| (full ? IFM_FULL_DUPLEX : IFM_HALF_DUPLEX);
				link.quality = 1000;
				link.speed = fast ? 100000000 : 10000000;
				if (read_reg(kMacTx) != (full ? 7U : 1U))
					write_reg(kMacTx, full ? 7 : 1);
			}
			return user_memcpy(data, &link, length);
		}
	}
	return B_DEV_INVALID_IOCTL;
}


static device_hooks sHooks = {
	gmac_open, gmac_close, gmac_free, gmac_control, gmac_read, gmac_write
};


int32 api_version = B_CUR_DRIVER_API_VERSION;


static status_t
find_gmac(uint32& host, uint32& base)
{
	InterruptsLocker locker;
	intptr_t node = of_finddevice("enet");
	if (node == OF_FAILED)
		node = of_finddevice("/pci@f4000000/ethernet@f");
	if (node == OF_FAILED)
		node = of_finddevice("/pci@f2000000/ethernet@11");
	uint32 vendor, id, bar[5], bridge[2];
	if (node == OF_FAILED
		|| of_getprop(node, "vendor-id", &vendor, 4) != 4 || vendor != 0x106b
		|| of_getprop(node, "device-id", &id, 4) != 4
		|| (id != 0x21 && id != 0x24 && id != 0x32)
		|| of_getprop(node, "assigned-addresses", bar, sizeof(bar)) != sizeof(bar)
		|| (bar[0] & 0x030007ff) != 0x02000010 || bar[1] != 0 || bar[3] != 0
		|| bar[2] < 0x80000000 || bar[2] % B_PAGE_SIZE != 0 || bar[4] != 0x200000
		|| of_getprop(node, "local-mac-address", sAddress, 6) != 6
		|| of_getprop(of_parent(node), "reg", bridge, sizeof(bridge)) < 4
		|| (bridge[0] != 0xf2000000 && bridge[0] != 0xf4000000)) {
		return B_DEVICE_NOT_FOUND;
	}
	sDevice = (id << 16) | vendor;
	sSelect = 1U << ((bar[0] >> 11) & 31);
	host = bridge[0];
	base = bar[2];
	return B_OK;
}


status_t
init_hardware()
{
	if (smp_get_num_cpus() != 1)
		return B_NOT_SUPPORTED;
	uint32 host, base;
	return find_gmac(host, base);
}


status_t
init_driver()
{
	uint32 host, base;
	status_t status = find_gmac(host, base);
	if (status != B_OK)
		return status;

	phys_addr_t addresses[] = { host + 0x800000, host + 0xc00000, base };
	void* address[4];
	for (int i = 0; i < 3; i++) {
		sAreas[i] = map_physical_memory("GMAC registers", addresses[i],
			i == 2 ? 0x7000 : B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS,
			B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA | B_UNCACHED_MEMORY, &address[i]);
		if (sAreas[i] < 0) {
			status = sAreas[i];
			uninit_driver();
			return status;
		}
	}
	sIndex = (volatile uint32*)address[0];
	sData = (volatile uint8*)address[1];
	sRegisters = (volatile uint32*)address[2];
	sAreas[3] = create_area("GMAC DMA", &address[3], B_ANY_KERNEL_ADDRESS,
		sizeof(Rings), B_CONTIGUOUS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	status = sAreas[3];
	if (status >= 0) {
		sRings = (Rings*)address[3];
		status = start_gmac();
	}
	if (status != B_OK) {
		dprintf("gmac: initialization failed: %s\n", strerror(status));
		uninit_driver();
	} else
		dprintf("gmac: UniNorth Ethernet ready, PHY %" B_PRIu32 "\n", sPhy);
	return status;
}


void
uninit_driver()
{
	if (sEnabled) {
		reset_gmac();
		enable_dma(false);
	}
	for (int i = 3; i >= 0; i--) {
		if (sAreas[i] >= 0)
			delete_area(sAreas[i]);
		sAreas[i] = -1;
	}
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
