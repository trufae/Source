/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

#include <AutoDeleter.h>
#include <Drivers.h>
#include <KernelExport.h>

#include <platform/openfirmware/openfirmware.h>
#include <smp.h>
#include <util/AutoLock.h>

#include <stdlib.h>
#include <string.h>


// Read-only access to the Open Firmware CD while the native MacIO ATA
// controller is unavailable. Only used on uniprocessor PowerPC systems.
static const char* kDevices[] = { "disk/openfirmware/cd/raw", NULL };
static const size_t kSectorSize = 2048;
static intptr_t sHandle = OF_FAILED;
static uint32 sSectors;


static status_t
read_sectors(off_t offset, void* buffer, size_t size)
{
	// Firmware uses a shared seek position and is not reentrant. No
	// pageable client buffers may be touched while interrupts are disabled.
	InterruptsLocker locker;
	if (of_seek(sHandle, offset) != 0
		|| of_read(sHandle, buffer, size) != (intptr_t)size) {
		return B_IO_ERROR;
	}
	return B_OK;
}


static status_t
cd_open(const char* name, uint32 flags, void** cookie)
{
	*cookie = NULL;
	return B_OK;
}


static status_t
cd_close(void* cookie)
{
	return B_OK;
}


static status_t
cd_free(void* cookie)
{
	return B_OK;
}


static status_t
cd_read(void* cookie, off_t position, void* buffer, size_t* length)
{
	size_t requested = *length;
	*length = 0;
	if (position < 0)
		return B_BAD_VALUE;

	// Batch adjacent sectors, keeping each request's firmware buffer
	// separate even when two readers share a file descriptor.
	off_t size = (off_t)sSectors * kSectorSize;
	if (position >= size || requested == 0)
		return B_OK;
	size_t capacity = min_c(requested, 16 * kSectorSize);
	capacity = ROUNDUP(capacity, kSectorSize);
	uint8* sector = (uint8*)malloc(capacity);
	if (sector == NULL)
		return B_NO_MEMORY;
	MemoryDeleter deleter(sector);
	while (*length < requested && position < size) {
		size_t offset = position % kSectorSize;
		size_t count = min_c(requested - *length, capacity - offset);
		if ((off_t)count > size - position)
			count = size - position;
		status_t status = read_sectors(position - offset, sector,
			ROUNDUP(offset + count, kSectorSize));
		if (status != B_OK)
			return status;
		status = user_memcpy((uint8*)buffer + *length, sector + offset, count);
		if (status != B_OK)
			return status;
		position += count;
		*length += count;
	}
	return B_OK;
}


static status_t
cd_write(void* cookie, off_t position, const void* buffer, size_t* length)
{
	*length = 0;
	return B_READ_ONLY_DEVICE;
}


static status_t
cd_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	switch (op) {
		case B_GET_GEOMETRY:
		case B_GET_BIOS_GEOMETRY:
		{
			if (length != sizeof(device_geometry))
				return B_BAD_VALUE;
			device_geometry geometry = {};
			geometry.bytes_per_sector = kSectorSize;
			geometry.bytes_per_physical_sector = kSectorSize;
			geometry.sectors_per_track = geometry.head_count = 1;
			geometry.cylinder_count = sSectors;
			geometry.device_type = B_CD;
			geometry.removable = geometry.read_only = true;
			return user_memcpy(buffer, &geometry, sizeof(geometry));
		}
		case B_GET_MEDIA_STATUS:
		{
			status_t status = B_OK;
			if (length != sizeof(status))
				return B_BAD_VALUE;
			return user_memcpy(buffer, &status, sizeof(status));
		}
	}
	return B_DEV_INVALID_IOCTL;
}


static device_hooks sHooks = {
	cd_open,
	cd_close,
	cd_free,
	cd_control,
	cd_read,
	cd_write
};


int32 api_version = B_CUR_DRIVER_API_VERSION;


status_t
init_hardware()
{
	if (smp_get_num_cpus() != 1)
		return B_NOT_SUPPORTED;
	InterruptsLocker locker;
	return of_finddevice("cd") != OF_FAILED ? B_OK : B_DEVICE_NOT_FOUND;
}


status_t
init_driver()
{
	// OpenBIOS does not implement #blocks on the CD instance. Use the
	// ISO9660 primary volume descriptor's big-endian size fields.
	uint8* sector = (uint8*)malloc(kSectorSize);
	if (sector == NULL)
		return B_NO_MEMORY;
	{
		InterruptsLocker locker;
		sHandle = of_open("cd");
	}
	status_t status = B_DEVICE_NOT_FOUND;
	if (sHandle != OF_FAILED) {
		status = read_sectors(16 * kSectorSize, sector, kSectorSize);
		if (status == B_OK) {
			memcpy(&sSectors, sector + 84, sizeof(sSectors));
			if (memcmp(sector, "\x01" "CD001\x01", 7) != 0 || sSectors <= 16
				|| sector[130] != 8 || sector[131] != 0) {
				status = B_BAD_DATA;
			}
		}
		if (status != B_OK)
			uninit_driver();
	}
	free(sector);
	return status;
}


void
uninit_driver()
{
	InterruptsLocker locker;
	of_close(sHandle);
	sHandle = OF_FAILED;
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
