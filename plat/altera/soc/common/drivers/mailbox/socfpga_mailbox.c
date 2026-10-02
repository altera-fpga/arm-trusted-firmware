/*
 * Copyright (c) 2020-2023, Intel Corporation. All rights reserved.
 * Copyright (c) 2024-2025, Altera Corporation. All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * This file is a thin wrapper layer.  Every public mailbox API function
 * dispatches to the active backend selected by mailbox_core_init():
 *
 *   Agilex72  -> MAILBOX_BACKEND_MCSR  (mcsr_backend)
 *   Agilex3   -> MAILBOX_BACKEND_SCSR  (scsr_backend)
 *
 * No direct hardware (MBOX_OFFSET) accesses are made here.
 */

#include <common/debug.h>
#include <lib/spinlock.h>
#include <platform_def.h>

#include "mailbox/socfpga_mailbox_core.h"
#include "socfpga_plat_def.h"
#include "socfpga_sip_svc.h"

/* Assembly buffer for one CHUNK_SEND command (chunk header + chunk payload) */
static uint32_t mbox_chunk_args[MBOX_CHUNK_MAX_PAYLOAD_WORD + 2U];
static spinlock_t mbox_chunk_lock;

/* -------------------------------------------------------------------------
 * Public wrappers -- all dispatch through the mailbox vtable pointer
 * set by mailbox_core_init(). Guard against NULL ops so backends may leave
 * unsupported slots unset (e.g. V3 when SOCFPGA_SIP_SVC_V3=0).
 * -------------------------------------------------------------------------
 */

int mailbox_read_response(uint32_t *job_id, uint32_t *response,
			  unsigned int *resp_len)
{
	if ((mailbox == NULL) || (mailbox->read_response == NULL)) {
		return MBOX_RET_ERROR;
	}

	return mailbox->read_response(job_id, response, resp_len);
}

int mailbox_read_response_async(uint32_t *job_id, uint32_t *header,
				uint32_t *response, unsigned int *resp_len,
				uint8_t ignore_client_id)
{
	if ((mailbox == NULL) || (mailbox->read_response_async == NULL)) {
		return MBOX_RET_ERROR;
	}

	return mailbox->read_response_async(job_id, header, response, resp_len,
						ignore_client_id);
}

int iterate_resp(uint32_t mbox_resp_len, uint32_t *resp_buf,
		 unsigned int *resp_len)
{
	if ((mailbox == NULL) || (mailbox->iterate_resp == NULL)) {
		return MBOX_RET_ERROR;
	}

	return mailbox->iterate_resp(mbox_resp_len, resp_buf, resp_len);
}

int mailbox_send_cmd_async_ext(uint32_t header_cmd, uint32_t *args,
			       unsigned int len)
{
	if ((mailbox == NULL) || (mailbox->send_async_ext == NULL)) {
		return MBOX_RET_ERROR;
	}

	return mailbox->send_async_ext(header_cmd, args, len);
}

int mailbox_send_cmd_async(uint32_t *job_id, uint32_t cmd, uint32_t *args,
			   unsigned int len, unsigned int indirect)
{
	if ((mailbox == NULL) || (mailbox->send_async == NULL)) {
		return MBOX_RET_ERROR;
	}

	return mailbox->send_async(job_id, cmd, args, len, indirect);
}

int mailbox_send_cmd(uint32_t job_id, uint32_t cmd, uint32_t *args,
		     unsigned int len, uint32_t urgent, uint32_t *response,
		     unsigned int *resp_len)
{
	if ((mailbox == NULL) || (mailbox->send == NULL)) {
		return MBOX_RET_ERROR;
	}

	return mailbox->send(job_id, cmd, args, len, urgent, response, resp_len);
}

/*
 * Send a large mailbox command (e.g. CERTIFICATE_EX or
 * USER_AES_ROOT_KEY_PROVISION_EX) to the SDM using the SM PQC CHUNK_SEND
 * transport (SDM 1.5 PQC Spec sections 5.5.2 and 5.5.3).
 *
 * The encapsulated command is built as the logical stream:
 *   [command header (LENGTH = all-1s) | EXTENDED LENGTH | payload...]
 * where EXTENDED LENGTH carries the certificate (payload) size in words. The
 * payload is the full command body exactly as the caller provides it, the same
 * contract as the legacy non-EX command: any command-specific leading word
 * (e.g. the certificate T/reserved word or the provision Configuration word) is
 * part of the caller buffer and is not synthesized here.
 *
 * The stream is fragmented into in-order CHUNK_SEND commands, each acknowledged
 * by a CHUNK_SEND_ACK before the next is sent (the protocol has no retry). The
 * final ACK carries the encapsulated command response.
 *
 * Only backends that expose the low-level circular-buffer and poll primitives
 * (scsr / Agilex3) support this transport; others return MBOX_RET_ERROR.
 *
 * ATF owns the session and polls for its own responses, so the commands carry
 * the ATF client ID; only the caller job ID is passed through.
 */
int mailbox_send_cmd_chunked(uint8_t job_id, uint32_t enc_cmd,
			     uint32_t *payload, uint32_t payload_len,
			     uint32_t *response, unsigned int *resp_len)
{
	int status = MBOX_RET_OK;
	uint32_t enc_hdr, ext_len, large_msg_byte;
	uint32_t total_word, sent_word = 0U;
	uint32_t seq = 0U;

	if ((mailbox == NULL) || (mailbox->send == NULL) ||
	    (mailbox->fill_circular_buffer == NULL) ||
	    (mailbox->poll_response == NULL)) {
		return MBOX_RET_ERROR;
	}

	if ((payload == NULL) || (payload_len == 0U) ||
	    (payload_len > MBOX_CMD_EXT_LEN_MAX_WORD)) {
		return MBOX_RET_ERROR;
	}

	/* EXTENDED LENGTH = certificate (payload) size in words */
	ext_len = payload_len;
	enc_hdr = MBOX_CLIENT_ID_CMD(MBOX_ATF_CLIENT_ID) |
		  MBOX_JOB_ID_CMD(job_id) |
		  MBOX_CMD_LEN_CMD(MBOX_CMD_LEN_EXT_FLAG) |
		  enc_cmd;

	/* Logical stream = command header + EXTENDED LENGTH + payload */
	total_word = payload_len + 2U;
	large_msg_byte = total_word * MBOX_WORD_BYTE;

	spin_lock(&mbox_chunk_lock);

	while (sent_word < total_word) {
		uint32_t this_word = total_word - sent_word;
		uint32_t i;
		bool last_chunk;

		if (this_word > MBOX_CHUNK_MAX_PAYLOAD_WORD) {
			this_word = MBOX_CHUNK_MAX_PAYLOAD_WORD;
		}
		last_chunk = ((sent_word + this_word) >= total_word);

		mbox_chunk_args[0] = MBOX_CHUNK_HDR0(this_word * MBOX_WORD_BYTE, seq);
		mbox_chunk_args[1] = (seq == 0U) ? large_msg_byte : 0U;

		for (i = 0U; i < this_word; i++) {
			uint32_t idx;
			uint32_t slot;

			if ((sent_word > (UINT32_MAX - i)) ||
			    (i > (UINT32_MAX - 2U))) {
				status = MBOX_RET_ERROR;
				break;
			}

			idx = sent_word + i;
			slot = i + 2U;
			if (idx == 0U) {
				mbox_chunk_args[slot] = enc_hdr;
			} else if (idx == 1U) {
				mbox_chunk_args[slot] = ext_len;
			} else if (idx >= 2U) {
				mbox_chunk_args[slot] = payload[idx - 2U];
			}
		}
		if (status < 0) {
			break;
		}

		/* V3 sync commands are served from the response queue. */
		status = mailbox->send(job_id, MBOX_CMD_CHUNK_SEND,
					mbox_chunk_args, this_word + 2U, 0U,
					last_chunk ? response : NULL,
					last_chunk ? resp_len : NULL);
		if (status < 0) {
			break;
		}

		sent_word += this_word;
		seq++;
	}

	spin_unlock(&mbox_chunk_lock);

	return status;
}

void mailbox_clear_response(void)
{
	if ((mailbox == NULL) || (mailbox->clear_response == NULL)) {
		return;
	}

	mailbox->clear_response();
}

void mailbox_set_int(uint32_t interrupt)
{
	if ((mailbox == NULL) || (mailbox->set_int == NULL)) {
		return;
	}

	mailbox->set_int(interrupt);
}

int mailbox_send_cmd_async_v3(uint8_t client_id, uint8_t job_id, uint32_t cmd,
			      uint32_t *args, uint32_t args_len, uint8_t cmd_flag,
			      sdm_command_callback cb, uint32_t *cb_args,
			      uint32_t cb_args_len)
{
	if ((mailbox == NULL) || (mailbox->send_async_v3 == NULL)) {
		return MBOX_RET_ERROR;
	}

	return mailbox->send_async_v3(client_id, job_id, cmd, args, args_len,
				  cmd_flag, cb, cb_args, cb_args_len);
}

int mailbox_response_poll_on_intr_v3(uint8_t *client_id, uint8_t *job_id,
				     uint64_t *bitmap)
{
	if ((mailbox == NULL) || (mailbox->response_poll_on_intr_v3 == NULL)) {
		return MBOX_RET_ERROR;
	}

	return mailbox->response_poll_on_intr_v3(client_id, job_id, bitmap);
}

int mailbox_response_poll_v3(uint8_t client_id, uint8_t job_id,
			     uint64_t *ret_args, uint32_t *ret_args_len)
{
	if ((mailbox == NULL) || (mailbox->response_poll_v3 == NULL)) {
		return MBOX_RET_ERROR;
	}

	return mailbox->response_poll_v3(client_id, job_id, ret_args, ret_args_len);
}
