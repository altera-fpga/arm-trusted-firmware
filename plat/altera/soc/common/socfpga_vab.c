/*
 * Copyright (c) 2019, ARM Limited and Contributors. All rights reserved.
 * Copyright (c) 2019-2023, Intel Corporation. All rights reserved.
 * Copyright (c) 2024-2026, Altera Corporation. All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <assert.h>
#include <errno.h>
#include <stdbool.h>

#include "../lib/sha/sha.h"

#include <arch_helpers.h>
#include <common/bl_common.h>
#include <common/debug.h>
#include <common/desc_image_load.h>
#include <common/tbbr/tbbr_img_def.h>
#include <drivers/delay_timer.h>
#include <lib/mmio.h>
#include <lib/utils.h>
#include <plat/common/platform.h>
#include <tools_share/firmware_image_package.h>

#include "mailbox/socfpga_mailbox.h"
#include "socfpga_private.h"
#include "socfpga_vab.h"

/*
 * mailbox_send_cmd() returns -MBOX_RESP_ERR(code). See socfpga_mailbox.c.
 *
 * GET_PROV_DATA (0x7B) Secure State / hash-count live in payload dword 2
 * (Mailbox_Command_and_Response). Fail closed unless that field, a 0x85
 * reject, or a vacant first key slot shows the device is unowned.
 */
static bool is_vab_device_unowned(void)
{
	uint32_t data[FCS_PROV_DATA_WORD_SIZE];
	unsigned int got = FCS_PROV_DATA_WORD_SIZE;
	uint32_t field;
	size_t slot;
	int err;

	zeromem(data, sizeof(data));

	err = mailbox_send_cmd(MBOX_JOB_ID, MBOX_FCS_GET_PROVISION, NULL, 0U,
			       0U, data, &got);
	if (err == -MBOX_RESP_ERR(0x85)) {
		return true;
	}
	if ((err != 0) || (got < 3U)) {
		return false;
	}

	field = data[2];
	switch (field & 0xFFU) {
	case 0U:
		return true;
	case 1U:
		slot = 32U;
		break;
	case 2U:
		slot = FCS_SHA384_BYTE_SIZE;
		break;
	default:
		return false;
	}

	if (((field >> 8) & 0xFFU) == 0xFFU) {
		return true;
	}
	if ((got * sizeof(uint32_t)) < (3U * sizeof(uint32_t) + slot)) {
		return false;
	}

	{
		uint8_t vacant[FCS_SHA384_BYTE_SIZE];

		zeromem(vacant, sizeof(vacant));
		return memcmp(&data[3], vacant, slot) == 0;
	}
}

size_t get_img_size(uint8_t *img_buf, size_t img_buf_sz)
{
	uint32_t cert_sz;
	uint8_t *p;

	/*
	 * Trailer is [certificate | 4-byte length]. Require room for the full
	 * certificate header (through SHA-384) plus the length word before any
	 * dereference. Also reject undersized/overflowing cert_sz so pointer
	 * arithmetic cannot wrap.
	 */
	if (img_buf_sz < (VAB_CERT_HEADER_SIZE + sizeof(uint32_t)))
		return 0;

	cert_sz = get_unaligned_le32(img_buf + img_buf_sz - sizeof(uint32_t));
	if ((cert_sz < VAB_CERT_HEADER_SIZE) ||
	    (cert_sz > (img_buf_sz - sizeof(uint32_t))))
		return 0;

	p = img_buf + img_buf_sz - sizeof(uint32_t) - cert_sz;

	if (get_unaligned_le32(p) == SDM_CERT_MAGIC_NUM)
		return (size_t)(p - img_buf);

	return 0;
}

int socfpga_vab_init(unsigned int image_id)
{
	int ret = 0;
	size_t image_size;
	void *image_base_ptr;
	/*
	 * Get information about the images to load.
	 */
	bl_mem_params_node_t *bl_mem_params = get_bl_mem_params_node(image_id);

	assert(bl_mem_params);

	if (bl_mem_params == NULL) {
		ERROR("SOCFPGA VAB Init failed\n");
		return -EINITREJECTED;
	}

	if ((image_id == BL31_IMAGE_ID) || (image_id == BL33_IMAGE_ID)) {
		image_base_ptr = (void *)bl_mem_params->image_info.image_base;
		image_size = bl_mem_params->image_info.image_size;
		ret = socfpga_vab_authentication(&image_base_ptr, &image_size);
	}

	return ret;
}

int socfpga_vab_authentication(void **p_image, size_t *p_size)
{
	int retry_count = 20;
	uint8_t hash384[FCS_SHA384_BYTE_SIZE];
	uint64_t img_addr, mbox_data_addr;
	size_t img_sz, mbox_data_sz;
	uint8_t *cert_hash_ptr;
	uint32_t *mbox_relocate_data_addr;
	uint32_t resp = 0, resp_len = 1;
	int ret = 0;
	/*
	 * socfpga_memcpy_s() and the mailbox operate on 32-bit words, so size the
	 * relocation buffer in words to match the maximum mailbox payload
	 * (MBOX_DATA_MAX_LEN words).
	 */
	uint32_t u8_buf_static[MBOX_DATA_MAX_LEN];

	mbox_relocate_data_addr = u8_buf_static;

	img_addr = (uintptr_t)*p_image;
	img_sz = get_img_size((uint8_t *)img_addr, *p_size);

	if (img_sz == 0) {
		ERROR("VAB certificate not found in image!\n");
		return -ENOVABCERT;
	}

	if (!IS_BYTE_ALIGNED(img_sz, sizeof(uint32_t))) {
		ERROR("Image size (%zu bytes) not aliged to 4 bytes!\n", img_sz);
		return -EIMGERR;
	}

	/* Generate HASH384 from the image */
	sha384_start((uint8_t *)img_addr, img_sz, hash384, CHUNKSZ_PER_WD_RESET);
	cert_hash_ptr = (uint8_t *)(img_addr + img_sz + VAB_CERT_MAGIC_OFFSET +
								VAB_CERT_FIT_SHA384_OFFSET);

	/*
	 * Compare the SHA384 found in certificate against the SHA384
	 * calculated from image
	 */
	if (memcmp(hash384, cert_hash_ptr, FCS_SHA384_BYTE_SIZE)) {
		ERROR("SHA384 does not match!\n");
		return -EKEYREJECTED;
	}

	mbox_data_addr = img_addr + img_sz - sizeof(uint32_t);

	/* Validate the payload size before subtracting to avoid underflow */
	if (*p_size < img_sz) {
		ERROR("Invalid VAB payload size\n");
		return -EINVAL;
	}

	/* Size in word (32bits) */
	size_t payload = *p_size - img_sz;

	mbox_data_sz = BYTE_ALIGN(payload, sizeof(uint32_t)) >> 2;

	/*
	 * mbox_data_sz is a 32-bit word count. Reject payloads larger than the
	 * relocation buffer / maximum mailbox payload (MBOX_DATA_MAX_LEN words)
	 * to prevent an EL3 stack overflow in socfpga_memcpy_s().
	 */
	if (mbox_data_sz > MBOX_DATA_MAX_LEN) {
		ERROR("VAB payload size (%zu words) exceeds max (%d words)\n",
		      mbox_data_sz, MBOX_DATA_MAX_LEN);
		return -EINVAL;
	}

	VERBOSE("mbox_data_addr = %lx    mbox_data_sz = %zu\n", mbox_data_addr, mbox_data_sz);

	/*
	 * dsize is the true buffer capacity in words; ssize is the actual word
	 * count. socfpga_memcpy_s() copies word-wise and rejects ssize > dsize.
	 */
	ret = memcpy_s(mbox_relocate_data_addr, MBOX_DATA_MAX_LEN,
		       (void *)mbox_data_addr, mbox_data_sz);
	if (ret != 0) {
		ERROR("Failed to relocate VAB certificate (ret %d)\n", ret);
		return -EAUTH;
	}

	mbox_relocate_data_addr[0] = 0U;

	do {
		/* Invoke SMC call to ATF to send the VAB certificate to SDM */
		ret  = mailbox_send_cmd(MBOX_JOB_ID, MBOX_CMD_VAB_SRC_CERT,
(uint32_t *)mbox_relocate_data_addr, mbox_data_sz, 0, &resp, &resp_len);

		/* If SDM is not available, just delay 50ms and retry again */
		/* 0x1FF = The device is busy */
		if (ret == MBOX_RESP_ERR(0x1FF)) {
			mdelay(50);
		} else {
			break;
		}
	} while (--retry_count);

	/* Free the relocate certificate memory space */
	zeromem((void *)&mbox_relocate_data_addr, sizeof(uint32_t));

	/* Exclude the size of the VAB certificate from image size */
	*p_size = img_sz;

	if (ret != 0) {
		/*
		 * 0x85 is a generic SDM security denial, not proof the
		 * device is unowned. Skip SDM VAB only after GET_PROVISION
		 * confirms an unowned device. Fail closed otherwise.
		 */
		if (ret == -MBOX_RESP_ERR(0x85)) {
			if (is_vab_device_unowned()) {
				ERROR("SDM VAB skipped (unowned) at 0x%lx (%zu bytes)\n",
				      img_addr, img_sz);
				return 0;
			}
			ERROR("VAB not allowed under security settings\n");
			return -EAUTH;
		}
		ERROR("VAB certificate authentication failed in SDM\n");
		/* 0x1FF = The device is busy */
		if (ret == MBOX_RESP_ERR(0x1FF)) {
			ERROR("Operation timed out\n");
			return -ETIMEOUT;
		} else if (ret == MBOX_WRONG_ID) {
			ERROR("No such process\n");
			return -EPROCESS;
		}
		return -EAUTH;
	} else {
		/* If Certificate Process Status has error */
		if (resp != 0) {
			ERROR("VAB certificate execution format error\n");
			return -EIMGERR;
		}
	}

	NOTICE("Image Authentication passed at address 0x%lx (%zu bytes)\n",
	       img_addr, img_sz);
	return ret;
}

uint32_t get_unaligned_le32(const void *p)
{
	return le32_to_cpue((uint32_t *)p);
}
