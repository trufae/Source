/*
 * Copyright 2003-2006, Axel Dörfler, axeld@pinc-software.de. All rights reserved.
 * Distributed under the terms of the MIT License.
 */

#include "runtime_loader_private.h"

#include <runtime_loader.h>

#include <string.h>


static bool
mapped_range(image_t* image, addr_t start, size_t length)
{
	// The loader may split one segment into file-backed and anonymous
	// regions, including in the middle of a legacy PLT.
	if (start + length < start)
		return false;
	for (uint32 i = 0; i < image->num_regions; i++) {
		const elf_region_t& region = image->regions[i];
		if (start < region.vmstart || start - region.vmstart >= region.vmsize)
			continue;

		size_t available = region.vmsize - (start - region.vmstart);
		if (available >= length)
			return true;
		start += available;
		length -= available;
	}
	return false;
}


static void
sync_instruction(uint32* address)
{
	asm volatile("dcbst 0,%0; sync; icbi 0,%0; isync" : : "r"(address) : "memory");
}


static status_t
relocate_rela(image_t* rootImage, image_t* image, const Elf32_Rela* rel,
	size_t length, SymbolLookupCache* cache, uint32* oldPLT)
{
	if (length % sizeof(*rel) != 0)
		return B_BAD_DATA;

	const size_t count = length / sizeof(*rel);
	const addr_t base = image->regions[0].delta;
	uint32* targets = NULL;
	if (oldPLT != NULL) {
		// The original PPC32 ABI reserves 18 words of glue followed by
		// two instructions per slot and a word per resolved address.
		// Entries past 8192 use a different, four-instruction form.
		if (count > 8192 || !mapped_range(image, (addr_t)oldPLT,
				(18 + 3 * count) * sizeof(uint32))) {
			return B_NOT_SUPPORTED;
		}
		targets = oldPLT + 18 + 2 * count;
		addr_t address = (addr_t)targets;
		oldPLT[0] = 0x3d6b0000 | ((address + 0x8000) >> 16); // addis r11,r11,ha
		oldPLT[1] = 0x816b0000 | (address & 0xffff); // lwz r11,lo(r11)
		oldPLT[2] = 0x7d6903a6; // mtctr r11
		oldPLT[3] = 0x4e800420; // bctr
		sync_instruction(oldPLT);
		sync_instruction(oldPLT + 3);
	}

	for (size_t i = 0; i < count; i++) {
		int type = ELF32_R_TYPE(rel[i].r_info);
		if (type == R_PPC_NONE)
			continue;

		addr_t address = base + rel[i].r_offset;
		if ((address & 3) != 0 || !mapped_range(image, address, sizeof(uint32)))
			return B_BAD_DATA;
		uint32* slot = (uint32*)address;
		addr_t symbol = 0;
		uint32 index = ELF32_R_SYM(rel[i].r_info);
		if (index != 0) {
			status_t status = resolve_symbol(rootImage, image,
				SYMBOL(image, index), cache, &symbol);
			if (status != B_OK)
				return status;
		}

		uint32 value = symbol + rel[i].r_addend;
		switch (type) {
			case R_PPC_RELATIVE:
				*slot = base + rel[i].r_addend;
				break;
			case R_PPC_ADDR32:
			case R_PPC_GLOB_DAT:
				*slot = value;
				break;
			case R_PPC_JMP_SLOT:
				if (oldPLT == NULL) {
					*slot = value;
					break;
				}
				if (slot != oldPLT + 18 + 2 * i)
					return B_BAD_DATA;
				targets[i] = value;
				slot[0] = 0x39600000 | (i * 4); // li r11,offset
				slot[1] = 0x48000000 | (((addr_t)oldPLT - address - 4)
					& 0x03fffffc); // b glue
				sync_instruction(slot);
				sync_instruction(slot + 1);
				break;
			case R_PPC_REL24:
			{
				int32 offset = value - address;
				if ((offset & 3) != 0 || offset < -0x2000000
					|| offset >= 0x2000000) {
					return B_BAD_DATA;
				}
				*slot = (*slot & 0xfc000003) | (offset & 0x03fffffc);
				sync_instruction(slot);
				break;
			}
			default:
				return B_NOT_SUPPORTED;
		}
	}
	return B_OK;
}


status_t
arch_relocate_image(image_t* rootImage, image_t* image, SymbolLookupCache* cache)
{
	if (image->rel != NULL)
		return B_NOT_SUPPORTED;

	status_t status = relocate_rela(rootImage, image, image->rela,
		image->rela_len, cache, NULL);
	if (status != B_OK || image->pltrel == NULL)
		return status;

	bool securePLT = false;
	uint32* plt = NULL;
	for (elf_dyn* entry = (elf_dyn*)image->dynamic_ptr;
			entry->d_tag != DT_NULL; entry++) {
		if (entry->d_tag == DT_LOPROC + DT_PPC_GOT)
			securePLT = true;
		if (entry->d_tag == DT_PLTGOT)
			plt = (uint32*)(entry->d_un.d_ptr + image->regions[0].delta);
		if (entry->d_tag == DT_PLTREL && entry->d_un.d_val != DT_RELA)
			return B_NOT_SUPPORTED;
	}
	if (!securePLT && plt == NULL)
		return B_BAD_DATA;

	return relocate_rela(rootImage, image, (Elf32_Rela*)image->pltrel,
		image->pltrel_len, cache, securePLT ? NULL : plt);
}
