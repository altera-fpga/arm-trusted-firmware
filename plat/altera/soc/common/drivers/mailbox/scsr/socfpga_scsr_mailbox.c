/*
 * Copyright (c) 2024, Intel Corporation. All rights reserved.
 * Copyright (c) 2024-2026, Altera Corporation. All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * SCSR (single-channel shared circular register) SDM mailbox backend.
 *
 * This translation unit is only compiled for platforms that select the SCSR
 * backend (e.g. Agilex3).  It talks to the SDM mailbox FIFO directly through
 * MBOX_OFFSET mmio accesses and exposes the scsr_backend vtable consumed by
 * the common core dispatcher.
 */

#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdbool.h>
#include <lib/mmio.h>
#include <lib/spinlock.h>
#include <common/debug.h>
#include <drivers/delay_timer.h>
#include <platform_def.h>
#include "mailbox/socfpga_mailbox_core.h"
#include "socfpga_scsr_mailbox.h"

static void scsr_mailbox_set_int(uint32_t interrupt);
int scsr_iterate_resp(uint32_t mbox_resp_len, uint32_t *resp_buf,
		      unsigned int *resp_len);

#if SOCFPGA_SIP_SVC_V3
/* Function prototypes */
void scsr_mailbox_init_v3(void);
static int scsr_mailbox_response_handler_fsm(void);
static inline void scsr_mailbox_free_cmd_desc(sdm_command_t *cmd_desc);
static sdm_response_t *scsr_mailbox_get_resp_desc(uint8_t client_id, uint8_t job_id,
						  uint8_t *index);
static sdm_command_t *scsr_mailbox_get_cmd_desc(uint8_t client_id, uint8_t job_id,
						bool ignore_job_id);
static inline void scsr_mailbox_free_resp_desc(uint8_t index);
static sdm_command_t *scsr_mailbox_get_free_cmd_desc(void);

static spinlock_t mbox_write_lock;	/* Hardware mailbox FIFO write lock */
static spinlock_t mbox_db_lock;		/* Mailbox service data base lock */
static spinlock_t mbox_read_lock;	/* Hardware mailbox FIFO read lock */

static mailbox_service_t mbox_svc;	/* Mailbox service data base */
#endif /* SOCFPGA_SIP_SVC_V3 */

static mailbox_payload_t mailbox_resp_payload;
static mailbox_container_t mailbox_resp_ctr = {0, 0, &mailbox_resp_payload};

static bool scsr_mailbox_read_response_queue(uint32_t *job_id, uint32_t *header,
					     uint32_t *response,
					     unsigned int *resp_len,
					     int *status);
static void scsr_mailbox_track_async_job(uint8_t job_id, bool track);
static bool scsr_mailbox_send_cmd_queue(uint32_t job_id, uint32_t cmd,
					uint32_t *args, unsigned int len,
					uint32_t *response,
					unsigned int *resp_len, int *status);

/* -------------------------------------------------------------------------
 * SCSR backend (classic)
 * -------------------------------------------------------------------------
 */
static bool scsr_is_mailbox_cmdbuf_full(uint32_t cin)
{
	uint32_t cout = mmio_read_32(MBOX_OFFSET + MBOX_COUT);

	return (((cin + 1U) % MBOX_CMD_BUFFER_SIZE) == cout);
}

static bool scsr_is_mailbox_cmdbuf_empty(uint32_t cin)
{
	uint32_t cout = mmio_read_32(MBOX_OFFSET + MBOX_COUT);

	return (((cout + 1U) % MBOX_CMD_BUFFER_SIZE) == cin);
}

static int scsr_wait_for_mailbox_cmdbuf_empty(uint32_t cin)
{
	unsigned int timeout = 20000U;

	do {
		if (scsr_is_mailbox_cmdbuf_empty(cin)) {
			break;
		}
		udelay(50U);
	} while (--timeout != 0U);

	if (timeout == 0U) {
		return MBOX_TIMEOUT;
	}

	return MBOX_RET_OK;
}

static int scsr_write_mailbox_cmd_buffer(uint32_t *cin, uint32_t cout,
					 uint32_t data,
					 bool *is_doorbell_triggered)
{
	unsigned int timeout = 20000U;

	VERBOSE("MBOX: 0x%x\n", data);

	do {
		if (scsr_is_mailbox_cmdbuf_full(*cin)) {
			if (!(*is_doorbell_triggered)) {
				mmio_write_32(MBOX_OFFSET +
					      MBOX_DOORBELL_TO_SDM, 1U);
				*is_doorbell_triggered = true;
			}
			udelay(50U);
		} else {
			mmio_write_32(MBOX_ENTRY_TO_ADDR(CMD, (*cin)++), data);
			*cin %= MBOX_CMD_BUFFER_SIZE;
			mmio_write_32(MBOX_OFFSET + MBOX_CIN, *cin);
			break;
		}
	} while (--timeout != 0U);

	if (timeout == 0U) {
		return MBOX_TIMEOUT;
	}

	if (*is_doorbell_triggered) {
		int ret = scsr_wait_for_mailbox_cmdbuf_empty(*cin);
		return ret;
	}

	return MBOX_RET_OK;
}

/*
 * Function description: Write the command header, and its payload one by one
 * into the mailbox command buffer. Along with this, check for mailbox buffer
 * full condition and trigger doorbell to SDM if the command buffer is full.
 */
static int scsr_fill_mailbox_circular_buffer(uint32_t header_cmd, uint32_t *args, unsigned int len)
{
	uint32_t sdm_read_offset, cmd_free_offset;
	unsigned int i;
	int ret;
	bool is_doorbell_triggered = false;

#if SOCFPGA_SIP_SVC_V3
	spin_lock(&mbox_write_lock);
#endif

	cmd_free_offset = mmio_read_32(MBOX_OFFSET + MBOX_CIN);
	sdm_read_offset = mmio_read_32(MBOX_OFFSET + MBOX_COUT);

	/* Write the command header here */
	ret = scsr_write_mailbox_cmd_buffer(&cmd_free_offset, sdm_read_offset,
					    header_cmd, &is_doorbell_triggered);
	if (ret != 0) {
		goto restart_mailbox;
	}

	/* Write the payload here w.r.to args and its len - one by one. */
	for (i = 0U; i < len; i++) {
		is_doorbell_triggered = false;
		ret = scsr_write_mailbox_cmd_buffer(&cmd_free_offset,
						    sdm_read_offset, args[i],
						    &is_doorbell_triggered);
		if (ret != 0) {
			goto restart_mailbox;
		}
	}

	mmio_write_32(MBOX_OFFSET + MBOX_DOORBELL_TO_SDM, 1U);

#if SOCFPGA_SIP_SVC_V3
	spin_unlock(&mbox_write_lock);
#endif
	return MBOX_RET_OK;

restart_mailbox:
	/*
	 * Attempt to restart mailbox if the driver not able to write
	 * into mailbox command buffer
	 */
	if (MBOX_CMD_MASK(header_cmd) != MBOX_CMD_RESTART) {
		INFO("Mailbox timed out: Attempting mailbox reset\n");
		ret = mailbox_core_init(MAILBOX_BACKEND_SCSR);

		if (ret == MBOX_TIMEOUT) {
			INFO("Error: Mailbox fail to restart\n");
		}
	}

#if SOCFPGA_SIP_SVC_V3
	spin_unlock(&mbox_write_lock);
#endif
	return MBOX_TIMEOUT;
}

int scsr_mailbox_read_response(uint32_t *job_id, uint32_t *response,
			       unsigned int *resp_len)
{
	uint32_t rin;
	uint32_t rout;
	uint32_t resp_data;
	unsigned int ret_resp_len;
	int status;

	if (scsr_mailbox_read_response_queue(job_id, NULL, response, resp_len,
					     &status)) {
		return status;
	}

	if (mmio_read_32(MBOX_OFFSET + MBOX_DOORBELL_FROM_SDM) == 1U) {
		mmio_write_32(MBOX_OFFSET + MBOX_DOORBELL_FROM_SDM, 0U);
	}

	rin = mmio_read_32(MBOX_OFFSET + MBOX_RIN);
	rout = mmio_read_32(MBOX_OFFSET + MBOX_ROUT);

	if (rout != rin) {
		resp_data = mmio_read_32(MBOX_ENTRY_TO_ADDR(RESP, (rout)++));

		rout %= MBOX_RESP_BUFFER_SIZE;
		mmio_write_32(MBOX_OFFSET + MBOX_ROUT, rout);

		if (MBOX_RESP_CLIENT_ID(resp_data) != MBOX_ATF_CLIENT_ID) {
			return MBOX_WRONG_ID;
		}

		*job_id = MBOX_RESP_JOB_ID(resp_data);

		ret_resp_len = MBOX_RESP_LEN(resp_data);

		if (scsr_iterate_resp(ret_resp_len, response, resp_len)
			!= MBOX_RET_OK) {
			return MBOX_TIMEOUT;
		}

		if (MBOX_RESP_ERR(resp_data) > 0U) {
			INFO("SDM response: Return Code: 0x%x\n", MBOX_RESP_ERR(resp_data));
			return -MBOX_RESP_ERR(resp_data);
		}

		return MBOX_RET_OK;
	}

	return MBOX_NO_RESPONSE;
}

int scsr_mailbox_read_response_async(uint32_t *job_id, uint32_t *header,
				     uint32_t *response, unsigned int *resp_len,
				     uint8_t ignore_client_id)
{
	uint32_t rin;
	uint32_t rout;
	uint32_t resp_data;
	uint32_t ret_resp_len = 0;
	uint8_t is_done = 0;
	uint32_t resp_len_check = 0;
	int status;

	if (scsr_mailbox_read_response_queue(job_id, header, response, resp_len,
					     &status)) {
		return status;
	}

	if ((mailbox_resp_ctr.flag & MBOX_PAYLOAD_FLAG_BUSY) != 0) {
		ret_resp_len = MBOX_RESP_LEN(mailbox_resp_ctr.payload->header) -
			       mailbox_resp_ctr.index;
	}

	if (mmio_read_32(MBOX_OFFSET + MBOX_DOORBELL_FROM_SDM) == 1U) {
		mmio_write_32(MBOX_OFFSET + MBOX_DOORBELL_FROM_SDM, 0U);
	}

	rin = mmio_read_32(MBOX_OFFSET + MBOX_RIN);
	rout = mmio_read_32(MBOX_OFFSET + MBOX_ROUT);

	while (rout != rin && !is_done) {

		resp_data = mmio_read_32(MBOX_ENTRY_TO_ADDR(RESP, (rout)++));

		rout %= MBOX_RESP_BUFFER_SIZE;
		mmio_write_32(MBOX_OFFSET + MBOX_ROUT, rout);
		rin = mmio_read_32(MBOX_OFFSET + MBOX_RIN);

		if ((mailbox_resp_ctr.flag & MBOX_PAYLOAD_FLAG_BUSY) != 0) {
			mailbox_resp_ctr.payload->data[mailbox_resp_ctr.index] = resp_data;
			mailbox_resp_ctr.index++;
			ret_resp_len--;
		} else {
			if (!ignore_client_id) {
				if (MBOX_RESP_CLIENT_ID(resp_data) != MBOX_ATF_CLIENT_ID) {
					*resp_len = 0;
					return MBOX_WRONG_ID;
				}
			}
			*job_id = MBOX_RESP_JOB_ID(resp_data);
			ret_resp_len = MBOX_RESP_LEN(resp_data);
			mailbox_resp_ctr.payload->header = resp_data;
			mailbox_resp_ctr.flag |= MBOX_PAYLOAD_FLAG_BUSY;
		}

		if (ret_resp_len == 0) {
			is_done = 1;
		}
	}

	if (is_done != 0) {

		/* copy header data to input address if applicable */
		if (header != 0) {
			*header = mailbox_resp_ctr.payload->header;
		}

		/* copy response data to input buffer if applicable */
		ret_resp_len = MBOX_RESP_LEN(mailbox_resp_ctr.payload->header);
		if ((ret_resp_len > 0) && (response != NULL) && (resp_len != NULL)) {
			if (*resp_len > ret_resp_len) {
				*resp_len = ret_resp_len;
			}

			resp_len_check = (uint32_t)*resp_len;

			if (resp_len_check > MBOX_DATA_MAX_LEN) {
				return MBOX_RET_ERROR;
			}

			memcpy_s((uint8_t *)response, *resp_len * MBOX_WORD_BYTE,
				 (uint8_t *)mailbox_resp_ctr.payload->data,
				 *resp_len * MBOX_WORD_BYTE);
		}

		/* reset async response param */
		mailbox_resp_ctr.index = 0;
		mailbox_resp_ctr.flag = 0;

		if (MBOX_RESP_ERR(mailbox_resp_ctr.payload->header) > 0U) {
			INFO("Error in async response: %x\n",
			     mailbox_resp_ctr.payload->header);
			return -MBOX_RESP_ERR(mailbox_resp_ctr.payload->header);
		}

		return MBOX_RET_OK;
	}

	*resp_len = 0;
	return (mailbox_resp_ctr.flag & MBOX_PAYLOAD_FLAG_BUSY) ? MBOX_BUSY : MBOX_NO_RESPONSE;
}

int scsr_mailbox_poll_response(uint32_t job_id, uint32_t urgent, uint32_t *response,
			       unsigned int *resp_len)
{
	unsigned int timeout = 40U;
	unsigned int sdm_loop = 255U;
	unsigned int ret_resp_len;
	uint32_t rin;
	uint32_t rout;
	uint32_t resp_data;

	while (sdm_loop != 0U) {
		do {
			if (mmio_read_32(MBOX_OFFSET + MBOX_DOORBELL_FROM_SDM)
				== 1U) {
				break;
			}
			mdelay(10U);
		} while (--timeout != 0U);

		if (timeout == 0U) {
			break;
		}

		mmio_write_32(MBOX_OFFSET + MBOX_DOORBELL_FROM_SDM, 0U);

		if ((urgent & 1U) != 0U) {
			mdelay(5U);
			if ((mmio_read_32(MBOX_OFFSET + MBOX_STATUS) &
				MBOX_STATUS_UA_MASK) ^
				(urgent & MBOX_STATUS_UA_MASK)) {
				mmio_write_32(MBOX_OFFSET + MBOX_URG, 0U);
				return MBOX_RET_OK;
			}

			mmio_write_32(MBOX_OFFSET + MBOX_URG, 0U);
			ERROR("MBOX: Mailbox did not get UA");
			return MBOX_RET_ERROR;
		}

		rin = mmio_read_32(MBOX_OFFSET + MBOX_RIN);
		rout = mmio_read_32(MBOX_OFFSET + MBOX_ROUT);

		while (rout != rin) {
			resp_data = mmio_read_32(MBOX_ENTRY_TO_ADDR(RESP,
								    (rout)++));

			rout %= MBOX_RESP_BUFFER_SIZE;
			mmio_write_32(MBOX_OFFSET + MBOX_ROUT, rout);

			if ((MBOX_RESP_CLIENT_ID(resp_data) != MBOX_ATF_CLIENT_ID) ||
			    (MBOX_RESP_JOB_ID(resp_data) != job_id)) {
				continue;
			}

			/* Get the return response len from the response header. */
			ret_resp_len = MBOX_RESP_LEN(resp_data);

			/* Print the response header. */
			VERBOSE("MBOX: RespHdr: cid %d, jid %d, len %d, err_code 0x%x\n",
				MBOX_RESP_CLIENT_ID(resp_data),
				MBOX_RESP_JOB_ID(resp_data),
				MBOX_RESP_LEN(resp_data),
				MBOX_RESP_ERR(resp_data));

			if (scsr_iterate_resp(ret_resp_len, response, resp_len)
				!= MBOX_RET_OK) {
				return MBOX_TIMEOUT;
			}

			if (MBOX_RESP_ERR(resp_data) > 0U) {
				INFO("SDM response: Return Code: 0x%x\n", MBOX_RESP_ERR(resp_data));
				return -MBOX_RESP_ERR(resp_data);
			}

			return MBOX_RET_OK;
		}

	sdm_loop--;
	}

	INFO("Timed out waiting for SDM\n");
	return MBOX_TIMEOUT;
}

int scsr_iterate_resp(uint32_t mbox_resp_len, uint32_t *resp_buf,
		      unsigned int *resp_len)
{
	unsigned int timeout, total_resp_len = 0U;
	uint32_t resp_data;
	uint32_t rin = mmio_read_32(MBOX_OFFSET + MBOX_RIN);
	uint32_t rout = mmio_read_32(MBOX_OFFSET + MBOX_ROUT);

	while (mbox_resp_len > 0U) {
		timeout = 100U;
		mbox_resp_len--;
		resp_data = mmio_read_32(MBOX_ENTRY_TO_ADDR(RESP, (rout)++));

		if ((resp_buf != NULL) && (resp_len != NULL) &&
		    (*resp_len != 0U)) {
			*(resp_buf + total_resp_len) = resp_data;
			*resp_len = *resp_len - 1;
			total_resp_len++;
		}
		rout %= MBOX_RESP_BUFFER_SIZE;
		mmio_write_32(MBOX_OFFSET + MBOX_ROUT, rout);

		do {
			rin = mmio_read_32(MBOX_OFFSET + MBOX_RIN);
			if (rout == rin) {
				mdelay(10U);
			} else {
				break;
			}
			timeout--;
		} while ((mbox_resp_len > 0U) && (timeout != 0U));

		if (timeout == 0U) {
			INFO("Timed out waiting for SDM\n");
			return MBOX_TIMEOUT;
		}
	}

	if (resp_len)
		*resp_len = total_resp_len;

	return MBOX_RET_OK;
}

int scsr_mailbox_send_cmd_async_ext(uint32_t header_cmd, uint32_t *args,
				    unsigned int len)
{
	return scsr_fill_mailbox_circular_buffer(header_cmd, args, len);
}

int scsr_mailbox_send_cmd_async(uint32_t *job_id, uint32_t cmd, uint32_t *args,
				unsigned int len, unsigned int indirect)
{
	int status;

	scsr_mailbox_track_async_job((uint8_t)*job_id, true);

	status = scsr_fill_mailbox_circular_buffer(MBOX_CLIENT_ID_CMD(MBOX_ATF_CLIENT_ID) |
						   MBOX_JOB_ID_CMD(*job_id) |
						   MBOX_CMD_LEN_CMD(len) |
						   MBOX_INDIRECT(indirect) |
						   cmd, args, len);
	if (status < 0) {
		scsr_mailbox_track_async_job((uint8_t)*job_id, false);
		return status;
	}

	*job_id = (*job_id + 1U) % MBOX_MAX_IND_JOB_ID;

	return MBOX_RET_OK;
}

int scsr_mailbox_send_cmd(uint32_t job_id, uint32_t cmd, uint32_t *args,
			  unsigned int len, uint32_t urgent, uint32_t *response,
			  unsigned int *resp_len)
{
	int status = 0;

	if ((urgent == 0U) &&
	    scsr_mailbox_send_cmd_queue(job_id, cmd, args, len, response,
					resp_len, &status)) {
		return status;
	}

	if (urgent != 0U) {
		urgent |= mmio_read_32(MBOX_OFFSET + MBOX_STATUS) &
					MBOX_STATUS_UA_MASK;
		mmio_write_32(MBOX_OFFSET + MBOX_URG, cmd);
		mmio_write_32(MBOX_OFFSET + MBOX_DOORBELL_TO_SDM, 1U);
	} else {
		status = scsr_fill_mailbox_circular_buffer(MBOX_CLIENT_ID_CMD(MBOX_ATF_CLIENT_ID) |
							   MBOX_JOB_ID_CMD(job_id) |
							   MBOX_CMD_LEN_CMD(len) |
							   cmd, args, len);
	}

	if (status != 0) {
		return status;
	}

	status = scsr_mailbox_poll_response(job_id, urgent, response, resp_len);

	return status;
}

void scsr_mailbox_clear_response(void)
{
	mmio_write_32(MBOX_OFFSET + MBOX_ROUT,
		      mmio_read_32(MBOX_OFFSET + MBOX_RIN));
}

static void scsr_mailbox_set_int(uint32_t interrupt)
{
	mmio_write_32(MBOX_OFFSET + MBOX_INT,
		      MBOX_COE_BIT(interrupt) |
		      MBOX_RIE_BIT(interrupt) |
		      MBOX_UAE_BIT(interrupt));
}

#if SOCFPGA_SIP_SVC_V3
/* Returns the command descriptor based on the client and job ID. */
static sdm_command_t *scsr_mailbox_get_cmd_desc(uint8_t client_id, uint8_t job_id,
						bool ignore_job_id)
{
	spin_lock(&mbox_db_lock);
	for (uint32_t count = 0; count < MBOX_SVC_CMD_QUEUE_SIZE; count++) {
		if ((mbox_svc.cmd_queue[count].client_id == client_id) &&
		    (mbox_svc.cmd_queue[count].job_id == job_id) &&
		    (mbox_svc.cmd_queue[count].flags & MBOX_SVC_CMD_IS_USED)) {
			spin_unlock(&mbox_db_lock);
			return &(mbox_svc.cmd_queue[count]);
		}
	}

	spin_unlock(&mbox_db_lock);
	VERBOSE("MBOX: Command descriptor not found for cid %d, jid %d\n",
		client_id, job_id);

	return NULL;
}
/* Returns the response descriptor based on the client and job ID. */
static sdm_response_t *scsr_mailbox_get_resp_desc(uint8_t client_id, uint8_t job_id, uint8_t *index)
{
	spin_lock(&mbox_db_lock);
	/*
	 * Let's first check whether we have a response bitmap set for the given
	 * client ID and job ID.
	 */
	uint8_t transaction_id = MBOX_GET_TRANS_ID(client_id, job_id);

	if ((mbox_svc.received_bitmap[transaction_id / MBOX_TID_BITMAP_SIZE] &
		(1ULL << (transaction_id % MBOX_TID_BITMAP_SIZE))) == 0) {
		spin_unlock(&mbox_db_lock);
		VERBOSE("MBOX: Response bitmap not set for cid %d, jid %d, bitmap 0x%16lx\n",
			client_id, job_id, mbox_svc.received_bitmap[transaction_id / 64]);
		return NULL;
	}

	for (uint32_t count = 0; count < MBOX_SVC_RESP_QUEUE_SIZE; count++) {
		if (mbox_svc.resp_queue[count].flags & FLAG_SDM_RESPONSE_IS_VALID) {
			if ((mbox_svc.resp_queue[count].client_id == client_id) &&
			    (mbox_svc.resp_queue[count].job_id == job_id)) {
				*index = count;
				mbox_svc.received_bitmap[transaction_id / MBOX_TID_BITMAP_SIZE] &=
					~(1ULL << (transaction_id % MBOX_TID_BITMAP_SIZE));
				mbox_svc.interrupt_bitmap[transaction_id / MBOX_TID_BITMAP_SIZE] &=
					~(1ULL << (transaction_id % MBOX_TID_BITMAP_SIZE));
				spin_unlock(&mbox_db_lock);
				return &(mbox_svc.resp_queue[count]);
			}
		}
	}

	spin_unlock(&mbox_db_lock);
	VERBOSE("MBOX: Response descriptor not found for cid %d, jid %d\n",
		client_id, job_id);

	return NULL;
}

static int32_t scsr_mailbox_get_free_resp_desc(void)
{
	spin_lock(&mbox_db_lock);
	static uint32_t free_index = MBOX_SVC_RESP_QUEUE_SIZE - 1;
	uint32_t count = 0U, try = 0U;

	for (try = 0; try < MBOX_SVC_RESP_QUEUE_SIZE; try++) {
		free_index = (free_index + 1) % MBOX_SVC_RESP_QUEUE_SIZE;
		if (!(mbox_svc.resp_queue[free_index].flags &
			FLAG_SDM_RESPONSE_IS_USED)) {
			count = free_index;
			spin_unlock(&mbox_db_lock);
			return count;
		}
	}

	/* No free descriptors are available */
	spin_unlock(&mbox_db_lock);
	VERBOSE("MBOX: No free response descriptors are available\n");

	return MBOX_BUFFER_FULL;
}

static sdm_command_t *scsr_mailbox_get_free_cmd_desc(void)
{
	spin_lock(&mbox_db_lock);
	static uint32_t free_index;

	/* Rollover the command queue free index */
	if (free_index == (MBOX_SVC_CMD_QUEUE_SIZE - 1)) {
		free_index = 0U;
	}

	for (; free_index < MBOX_SVC_CMD_QUEUE_SIZE; free_index++) {
		if (!(mbox_svc.cmd_queue[free_index].flags &
			MBOX_SVC_CMD_IS_USED)) {
			mbox_svc.cmd_queue[free_index].flags |= MBOX_SVC_CMD_IS_USED;
			spin_unlock(&mbox_db_lock);
			return &(mbox_svc.cmd_queue[free_index]);
		}
	}

	/* No free command descriptors are available */
	spin_unlock(&mbox_db_lock);
	VERBOSE("MBOX: No free command descriptors available\n");

	return NULL;
}

static inline void scsr_mailbox_free_cmd_desc(sdm_command_t *cmd_desc)
{
	if (cmd_desc == NULL) {
		return;
	}

	spin_lock(&mbox_db_lock);
	memset((void *)cmd_desc, 0, sizeof(sdm_command_t));
	spin_unlock(&mbox_db_lock);
}

static inline void scsr_mailbox_free_resp_desc(uint8_t index)
{
	if (index >= MBOX_SVC_RESP_QUEUE_SIZE) {
		return;
	}

	spin_lock(&mbox_db_lock);
	memset((void *)&mbox_svc.resp_queue[index], 0, sizeof(sdm_response_t));
	spin_unlock(&mbox_db_lock);
}
int scsr_mailbox_send_cmd_async_v3(uint8_t client_id, uint8_t job_id, uint32_t cmd,
				   uint32_t *args, uint32_t args_len, uint8_t cmd_flag,
				   sdm_command_callback cb, uint32_t *cb_args,
				   uint32_t cb_args_len)
{
	int status = 0;
	sdm_command_t *cmd_desc = NULL;

	VERBOSE("MBOX: cid: %d, jid: %d, cmd: %d, cmd_flag: %d\n",
		client_id, job_id, cmd, cmd_flag);

	if (IS_CMD_SET(cmd_flag, URGENT)) {
		mmio_write_32(MBOX_OFFSET + MBOX_URG, cmd);
		mmio_write_32(MBOX_OFFSET + MBOX_DOORBELL_TO_SDM, 1U);
	} else {
		/* Get a free command descriptor */
		cmd_desc = scsr_mailbox_get_free_cmd_desc();
		if (cmd_desc == NULL) {
			return MBOX_BUFFER_FULL;
		}

		/* Record all the given values for the command. */
		cmd_desc->client_id = client_id;
		cmd_desc->job_id = job_id;
		cmd_desc->cb = cb;
		cmd_desc->cb_args = cb_args;
		cmd_desc->cb_args_len = cb_args_len;

		/* Push the command to mailbox FIFO */
		uint32_t header = MBOX_FRAME_CMD_HEADER(client_id, job_id, args_len,
							IS_CMD_SET(cmd_flag, INDIRECT), cmd);

		status = scsr_fill_mailbox_circular_buffer(header, args, args_len);

		if (status != MBOX_RET_OK) {
			INFO("MBOX: Failed to push the command to mailbox FIFO\n");
			/* Free the command descriptor. */
			scsr_mailbox_free_cmd_desc(cmd_desc);
		}
	}

	INFO("MBOX: %s: status: %d\n", __func__, status);

	return status;
}

/* SDM response parser handler state machine. */
static void scsr_mailbox_response_parser(void)
{
	int di = -1;		/* Descriptor index */
	uint32_t rin;
	uint32_t rout;

	switch (mbox_svc.next_resp_state) {
	case SRS_WAIT_FOR_RESP:
	{
		mbox_svc.resp_state = SRS_WAIT_FOR_RESP;

		rin = mmio_read_32(MBOX_OFFSET + MBOX_RIN);
		rout = mmio_read_32(MBOX_OFFSET + MBOX_ROUT);
		if (rin != rout) {
			mbox_svc.next_resp_state = SRS_WAIT_FOR_HEADER;
		}

		break;
	}

	case SRS_WAIT_FOR_HEADER:
	{
		mbox_svc.resp_state = SRS_WAIT_FOR_HEADER;
		uint32_t resp_hdr;
		uint8_t trans_id = 0U;

		rin = mmio_read_32(MBOX_OFFSET + MBOX_RIN);
		rout = mmio_read_32(MBOX_OFFSET + MBOX_ROUT);
		if (rin != rout) {
			/* Read the header and dequeue from the queue. */
			resp_hdr = mmio_read_32(MBOX_ENTRY_TO_ADDR(RESP, (rout)++));
			rout %= MBOX_RESP_BUFFER_SIZE;
			mmio_write_32(MBOX_OFFSET + MBOX_ROUT, rout);

			/* Allocate a new response descriptor */
			di = scsr_mailbox_get_free_resp_desc();
			if (di != -1) {
				mbox_svc.curr_di = di;
				mbox_svc.resp_queue[di].header = resp_hdr;
				mbox_svc.resp_queue[di].client_id = MBOX_RESP_CLIENT_ID(resp_hdr);
				mbox_svc.resp_queue[di].job_id = MBOX_RESP_JOB_ID(resp_hdr);
				mbox_svc.resp_queue[di].resp_len = MBOX_RESP_LEN(resp_hdr);
				mbox_svc.resp_queue[di].flags |= (FLAG_SDM_RESPONSE_IS_USED |
								  FLAG_SDM_RESPONSE_IS_IN_PROGRESS);
				mbox_svc.resp_queue[di].err_code = MBOX_RESP_ERR(resp_hdr);
				trans_id = MBOX_RESP_TRANSACTION_ID(resp_hdr);

				VERBOSE("MBOX: Resp Hdr: cid %d, jid %d, len %d, err_code 0x%x\n",
					mbox_svc.resp_queue[di].client_id,
					mbox_svc.resp_queue[di].job_id,
					mbox_svc.resp_queue[di].resp_len,
					mbox_svc.resp_queue[di].err_code);

				/* Check if the response is an argument response */
				if (mbox_svc.resp_queue[di].resp_len > 0) {
					mbox_svc.next_resp_state = SRS_WAIT_FOR_ARGUMENTS;
				} else {
					VERBOSE("MBOX: Received complete response with no args\n");
					/* Non argument response, done */
					mbox_svc.resp_queue[mbox_svc.curr_di].flags |=
									FLAG_SDM_RESPONSE_IS_VALID;

					/* Go back to waiting for new response */
					mbox_svc.next_resp_state = SRS_WAIT_FOR_RESP;
					mbox_svc.curr_di = -1;

					/* Mark the transaction ID as received */
					spin_lock(&mbox_db_lock);
					mbox_svc.received_bitmap[trans_id / MBOX_TID_BITMAP_SIZE] |=
							(1ULL << (trans_id % MBOX_TID_BITMAP_SIZE));
					spin_unlock(&mbox_db_lock);
				}
			} else {
				mbox_svc.next_resp_state = SRS_SYNC_ERROR;
			}
		}
		break;
	}

	case SRS_WAIT_FOR_ARGUMENTS:
	{
		mbox_svc.resp_state = SRS_WAIT_FOR_ARGUMENTS;
		uint16_t mbox_resp_len = mbox_svc.resp_queue[mbox_svc.curr_di].resp_len;
		uint32_t *read_buff = NULL;
		uint16_t read_len = 0U;
		uint16_t read_max_len = 0U;
		uint32_t timeout = 0U;

		/* Determine where to copy the buffer. */
		sdm_command_t *cmd_desc =
			scsr_mailbox_get_cmd_desc(mbox_svc.resp_queue[mbox_svc.curr_di].client_id,
						  mbox_svc.resp_queue[mbox_svc.curr_di].job_id,
						  NULL);
		if (cmd_desc != NULL && cmd_desc->cb_args != NULL) {
			read_buff = cmd_desc->cb_args;
			mbox_svc.resp_queue[mbox_svc.curr_di].flags |=
						FLAG_SDM_RESPONSE_IN_CB_ARGS;
			/*
			 * Bound the copy length by the caller-declared cb_args_len
			 * (in words) to prevent out-of-bounds writes into the
			 * caller's buffer.  cb_args_len == 0 is treated as
			 * "no caller-declared bound" and falls back to mbox_resp_len
			 * for legacy paths that did not propagate a length.
			 */
			if (cmd_desc->cb_args_len > 0U) {
				if (cmd_desc->cb_args_len < (uint32_t)mbox_resp_len) {
					read_max_len = (uint16_t)cmd_desc->cb_args_len;
				} else {
					read_max_len = mbox_resp_len;
				}
			} else {
				read_max_len = mbox_resp_len;
			}
		} else {
			read_buff = (uint32_t *)mbox_svc.resp_queue[mbox_svc.curr_di].resp_data;
			read_max_len = MBOX_SVC_MAX_RESP_DATA_SIZE;
		}

		rout = mmio_read_32(MBOX_OFFSET + MBOX_ROUT);

		/*
		 * Drain every word of the response so the FIFO stays framed.
		 * Words beyond the destination buffer are read and dropped.
		 */
		while (read_len < mbox_resp_len) {
			uint32_t resp_data;

			/* 16-word FIFO: ring the SDM and wait while it is empty. */
			timeout = 10000U;
			rin = mmio_read_32(MBOX_OFFSET + MBOX_RIN);
			while ((rin == rout) && (timeout != 0U)) {
				mmio_write_32(MBOX_OFFSET + MBOX_DOORBELL_TO_SDM, 1U);
				udelay(100);
				rin = mmio_read_32(MBOX_OFFSET + MBOX_RIN);
				timeout--;
			}

			if (timeout == 0U) {
				INFO("MBOX: Timeout waiting for response data\n");
				mbox_svc.next_resp_state = SRS_SYNC_ERROR;
				break;
			}

			resp_data = mmio_read_32(MBOX_ENTRY_TO_ADDR(RESP, (rout)++));
			rout %= MBOX_RESP_BUFFER_SIZE;
			mmio_write_32(MBOX_OFFSET + MBOX_ROUT, rout);

			VERBOSE("MBOX: 0x%x\n", resp_data);

			if (read_len < read_max_len) {
				read_buff[read_len] = resp_data;
			}
			read_len++;
		}

		/* Check if we have received all the arguments */
		mbox_svc.resp_queue[mbox_svc.curr_di].rcvd_resp_len =
						MIN(read_len, read_max_len);
		if (mbox_resp_len == read_len) {
			uint8_t transaction_id =
					((mbox_svc.resp_queue[mbox_svc.curr_di].client_id << 4) |
					 (mbox_svc.resp_queue[mbox_svc.curr_di].job_id));
			VERBOSE("MBOX: Received all the response data len %d, transaction_id %d\n",
				read_len, transaction_id);

			spin_lock(&mbox_db_lock);
			mbox_svc.received_bitmap[transaction_id / MBOX_TID_BITMAP_SIZE] |=
						(1ULL << (transaction_id % MBOX_TID_BITMAP_SIZE));
			spin_unlock(&mbox_db_lock);

			mbox_svc.resp_queue[mbox_svc.curr_di].flags |= FLAG_SDM_RESPONSE_IS_VALID;
			mbox_svc.next_resp_state = SRS_WAIT_FOR_RESP;
			mbox_svc.curr_di = -1;
		} else {
			mbox_svc.next_resp_state = SRS_SYNC_ERROR;
			VERBOSE("MBOX: Received partial response data len %d, max len %d\n",
				read_len, read_max_len);
		}
		break;
	}

	case SRS_SYNC_ERROR:
	{
		mbox_svc.resp_state = SRS_SYNC_ERROR;
		INFO("MBOX: Error in response handling\n");

		/* Framing is lost: drop the partial response and resync. */
		if (mbox_svc.curr_di != -1) {
			scsr_mailbox_free_resp_desc((uint8_t)mbox_svc.curr_di);
			mbox_svc.curr_di = -1;
		}
		scsr_mailbox_clear_response();
		mbox_svc.next_resp_state = SRS_WAIT_FOR_RESP;
		break;
	}

	default:
		break;
	} /* switch */
}

static int scsr_mailbox_response_handler_fsm(void)
{
	int status = MBOX_RET_OK;

	spin_lock(&mbox_read_lock);
	/* Mailbox peripheral response parser */
	do {
		/* Iterate till the state machine transition ends */
		scsr_mailbox_response_parser();

		/* Note down if there is any error in the response parsing */
		if (mbox_svc.next_resp_state == SRS_SYNC_ERROR) {
			status = MBOX_RET_ERROR;
		}

	} while (mbox_svc.resp_state != mbox_svc.next_resp_state);
	spin_unlock(&mbox_read_lock);

	return status;
}

int scsr_mailbox_response_poll_on_intr_v3(uint8_t *client_id, uint8_t *job_id,
					  uint64_t *bitmap)
{
	uint32_t i = 0U;
	int status = MBOX_RET_OK;

	/* Clear the SDM doorbell interrupt immediately */
	if (mmio_read_32(MBOX_OFFSET + MBOX_DOORBELL_FROM_SDM) == 1U) {
		mmio_write_32(MBOX_OFFSET + MBOX_DOORBELL_FROM_SDM, 0U);
	}

	/* Check mailbox FIFO for any pending responses available to read. */
	status = scsr_mailbox_response_handler_fsm();
	if (status != MBOX_RET_OK) {
		return status;
	}

	/*
	 * Once we read the complete mailbox FIFO, let's mark up the bitmap for
	 * available responses with respect to each transcation IDs.
	 */
	status = MBOX_NO_RESPONSE;
	spin_lock(&mbox_db_lock);
	for (i = 0; i < MBOX_MAX_TIDS_BITMAP; i++) {
		bitmap[i] = mbox_svc.interrupt_bitmap[i] ^ mbox_svc.received_bitmap[i];
		if (bitmap[i] != 0 && status == MBOX_NO_RESPONSE) {
			status = MBOX_RET_OK;
		}

		mbox_svc.interrupt_bitmap[i] = mbox_svc.received_bitmap[i];
	}
	spin_unlock(&mbox_db_lock);

	return status;
}

int scsr_mailbox_response_poll_v3(uint8_t client_id, uint8_t job_id,
				  uint64_t *ret_args, uint32_t *ret_args_len)
{
	sdm_command_t *cmd_desc = NULL;
	sdm_response_t *resp_desc = NULL;
	uint8_t di = 0U;
	int status = MBOX_RET_OK;

	/*
	 * Let's first check the local response queue with the given
	 * client ID and job ID
	 */
	resp_desc = scsr_mailbox_get_resp_desc(client_id, job_id, &di);
	if (resp_desc == NULL) {
		/* Not available in the local queue, let's read mailbox FIFO */
		status = scsr_mailbox_response_handler_fsm();
		if (status != MBOX_RET_OK) {
			return status;
		}

		resp_desc = scsr_mailbox_get_resp_desc(client_id, job_id, &di);
	}
	cmd_desc = scsr_mailbox_get_cmd_desc(client_id, job_id, NULL);

	if (cmd_desc != NULL && resp_desc != NULL) {
		VERBOSE("MBOX: Resp found for cid %d, jid %d\n", client_id, job_id);

		/* Command callback function */
		*ret_args_len = cmd_desc->cb(resp_desc, cmd_desc, ret_args);

		/* Free the command and response descriptors. */
		scsr_mailbox_free_cmd_desc(cmd_desc);
		scsr_mailbox_free_resp_desc(di);

		return MBOX_RET_OK;
	}

	INFO("MBOX: No resp found for cid: %d, jid: %d\n", client_id, job_id);

	return MBOX_NO_RESPONSE;
}

/* Reuse or allocate the ATF descriptor for job_id and point it at buf. */
static sdm_command_t *scsr_mailbox_set_cmd_desc(uint8_t job_id, uint32_t *buf,
						unsigned int len)
{
	sdm_command_t *cmd_desc = scsr_mailbox_get_cmd_desc(MBOX_ATF_CLIENT_ID,
							    job_id, false);

	if (cmd_desc == NULL) {
		cmd_desc = scsr_mailbox_get_free_cmd_desc();
	}
	if (cmd_desc != NULL) {
		cmd_desc->client_id = MBOX_ATF_CLIENT_ID;
		cmd_desc->job_id = job_id;
		cmd_desc->cb = NULL;
		cmd_desc->cb_args = buf;
		cmd_desc->cb_args_len = len;
	}

	return cmd_desc;
}

/* Hand one queued ATF response to a V1 caller, then free it. */
static int scsr_mailbox_queue_consume(sdm_response_t *resp_desc, uint8_t di,
				      uint32_t *response,
				      unsigned int *resp_len,
				      uint32_t *header)
{
	uint32_t err = MBOX_RESP_ERR(resp_desc->header);
	unsigned int len = 0U;

	if ((response != NULL) && (resp_len != NULL)) {
		len = MIN(*resp_len, (unsigned int)resp_desc->rcvd_resp_len);
		if ((resp_desc->flags & FLAG_SDM_RESPONSE_IN_CB_ARGS) == 0U) {
			memcpy_s((uint8_t *)response, len * MBOX_WORD_BYTE,
				 (uint8_t *)resp_desc->resp_data,
				 len * MBOX_WORD_BYTE);
		}
	}
	if (resp_len != NULL) {
		*resp_len = len;
	}
	if (header != NULL) {
		*header = resp_desc->header;
	}
	if (err > 0U) {
		INFO("SDM response: Return Code: 0x%x\n", err);
	}
	scsr_mailbox_free_resp_desc(di);

	return -(int)err;
}

/*
 * The V3 FSM owns the response FIFO (it also runs from the NS mailbox IRQ
 * path), so V1 reads take ATF responses from the V3 queue instead.
 */
static bool scsr_mailbox_read_response_queue(uint32_t *job_id, uint32_t *header,
					     uint32_t *response,
					     unsigned int *resp_len,
					     int *status)
{
	sdm_response_t *resp_desc = NULL;
	sdm_command_t *cmd_desc = NULL;
	uint8_t di = 0U;
	uint8_t jid;

	if (mmio_read_32(MBOX_OFFSET + MBOX_DOORBELL_FROM_SDM) == 1U) {
		mmio_write_32(MBOX_OFFSET + MBOX_DOORBELL_FROM_SDM, 0U);
	}

	/* Lend the caller buffer to one pending job, for large payloads. */
	if ((response != NULL) && (resp_len != NULL) && (*resp_len > 0U)) {
		for (jid = 0U; (jid < MBOX_JOB_ID) && (cmd_desc == NULL); jid++) {
			cmd_desc = scsr_mailbox_get_cmd_desc(MBOX_ATF_CLIENT_ID,
							     jid, false);
		}
		if (cmd_desc != NULL) {
			cmd_desc->cb_args = response;
			cmd_desc->cb_args_len = *resp_len;
		}
	}

	(void)scsr_mailbox_response_handler_fsm();

	if (cmd_desc != NULL) {
		cmd_desc->cb_args = NULL;
		cmd_desc->cb_args_len = 0U;
		resp_desc = scsr_mailbox_get_resp_desc(MBOX_ATF_CLIENT_ID,
						       cmd_desc->job_id, &di);
	}

	/* MBOX_JOB_ID is used by sync commands only. */
	for (jid = 0U; (jid < MBOX_JOB_ID) && (resp_desc == NULL); jid++) {
		resp_desc = scsr_mailbox_get_resp_desc(MBOX_ATF_CLIENT_ID, jid,
						       &di);
	}

	if (resp_desc == NULL) {
		if (resp_len != NULL) {
			*resp_len = 0U;
		}
		*status = MBOX_NO_RESPONSE;
		return true;
	}

	*job_id = resp_desc->job_id;
	scsr_mailbox_track_async_job(resp_desc->job_id, false);
	*status = scsr_mailbox_queue_consume(resp_desc, di, response, resp_len,
					     header);

	return true;
}

/* Keep one command descriptor per outstanding V1 async job. */
static void scsr_mailbox_track_async_job(uint8_t job_id, bool track)
{
	sdm_command_t *cmd_desc;

	if (track) {
		(void)scsr_mailbox_set_cmd_desc(job_id, NULL, 0U);
		return;
	}

	cmd_desc = scsr_mailbox_get_cmd_desc(MBOX_ATF_CLIENT_ID, job_id, false);
	scsr_mailbox_free_cmd_desc(cmd_desc);
}

/*
 * Sync commands also wait on the V3 queue, because the V3 FSM may drain the
 * response FIFO from the NS mailbox IRQ path while ATF is polling.
 */
static bool scsr_mailbox_send_cmd_queue(uint32_t job_id, uint32_t cmd,
					uint32_t *args, unsigned int len,
					uint32_t *response,
					unsigned int *resp_len, int *status)
{
	sdm_response_t *resp_desc = NULL;
	sdm_command_t *cmd_desc = NULL;
	unsigned int timeout;
	uint32_t header_cmd;
	uint8_t di = 0U;

	/* Register the caller buffer before the SDM can respond. */
	if ((response != NULL) && (resp_len != NULL) && (*resp_len > 0U)) {
		cmd_desc = scsr_mailbox_set_cmd_desc((uint8_t)job_id, response,
						     *resp_len);
		if (cmd_desc == NULL) {
			return false;
		}
	}

	/* Drop a stale response left by an earlier timed-out command. */
	if (scsr_mailbox_get_resp_desc(MBOX_ATF_CLIENT_ID, (uint8_t)job_id,
				       &di) != NULL) {
		scsr_mailbox_free_resp_desc(di);
	}

	header_cmd = MBOX_CLIENT_ID_CMD(MBOX_ATF_CLIENT_ID) |
		     MBOX_JOB_ID_CMD(job_id) | MBOX_CMD_LEN_CMD(len) | cmd;
	*status = scsr_fill_mailbox_circular_buffer(header_cmd, args, len);

	for (timeout = 40U; (*status == 0) && (timeout != 0U); timeout--) {
		if (mmio_read_32(MBOX_OFFSET + MBOX_DOORBELL_FROM_SDM) == 1U) {
			mmio_write_32(MBOX_OFFSET + MBOX_DOORBELL_FROM_SDM, 0U);
		}

		(void)scsr_mailbox_response_handler_fsm();

		resp_desc = scsr_mailbox_get_resp_desc(MBOX_ATF_CLIENT_ID,
						       (uint8_t)job_id, &di);
		if (resp_desc != NULL) {
			break;
		}
		mdelay(10U);
	}

	if (resp_desc != NULL) {
		*status = scsr_mailbox_queue_consume(resp_desc, di, response,
						     resp_len, NULL);
	} else {
		if (*status == 0) {
			INFO("Timed out waiting for SDM\n");
			*status = MBOX_TIMEOUT;
		}
		if (resp_len != NULL) {
			*resp_len = 0U;
		}
	}
	scsr_mailbox_free_cmd_desc(cmd_desc);

	return true;
}

void scsr_mailbox_init_v3(void)
{
	uint32_t count;

	memset((void *)&mbox_svc, 0, sizeof(mbox_svc));

	mbox_svc.next_resp_state = SRS_WAIT_FOR_RESP;
	mbox_svc.resp_state = SRS_WAIT_FOR_RESP;

	/* Free all entries from the response queue. */
	for (count = 0; count < MBOX_SVC_RESP_QUEUE_SIZE; count++) {
		mbox_svc.resp_queue[count].flags = 0;
	}

	/* Free all entries from the command queue. */
	for (count = 0; count < MBOX_SVC_CMD_QUEUE_SIZE; count++) {
		mbox_svc.cmd_queue[count].flags = 0;
	}

	mbox_svc.curr_di = -1;
}

#else /* !SOCFPGA_SIP_SVC_V3 */
static bool scsr_mailbox_read_response_queue(uint32_t *job_id, uint32_t *header,
					     uint32_t *response,
					     unsigned int *resp_len,
					     int *status)
{
	(void)job_id; (void)header; (void)response; (void)resp_len;
	(void)status;
	return false;
}

static void scsr_mailbox_track_async_job(uint8_t job_id, bool track)
{
	(void)job_id; (void)track;
}

static bool scsr_mailbox_send_cmd_queue(uint32_t job_id, uint32_t cmd,
					uint32_t *args, unsigned int len,
					uint32_t *response,
					unsigned int *resp_len, int *status)
{
	(void)job_id; (void)cmd; (void)args; (void)len; (void)response;
	(void)resp_len; (void)status;
	return false;
}
#endif /* SOCFPGA_SIP_SVC_V3 */

int scsr_mailbox_init(void)
{
	int status;

	scsr_mailbox_set_int(MBOX_INT_FLAG_COE | MBOX_INT_FLAG_RIE |
			MBOX_INT_FLAG_UAE);

	mmio_write_32(MBOX_OFFSET + MBOX_URG, 0U);
	mmio_write_32(MBOX_OFFSET + MBOX_DOORBELL_FROM_SDM, 0U);

	status = scsr_mailbox_send_cmd(0U, MBOX_CMD_RESTART, NULL, 0U,
				       CMD_URGENT, NULL, NULL);

	if (status != 0) {
		return status;
	}

#if SOCFPGA_SIP_SVC_V3
	/* Initialize the mailbox version3 implementation, and in V3 we
	 * are interested in only RIE interrupt
	 */
	scsr_mailbox_init_v3();
	scsr_mailbox_set_int(MBOX_INT_FLAG_RIE);
#else
	scsr_mailbox_set_int(MBOX_INT_FLAG_COE | MBOX_INT_FLAG_RIE |
			MBOX_INT_FLAG_UAE);
#endif

	return MBOX_RET_OK;
}

/* -------------------------------------------------------------------------
 * SCSR backend vtable
 *
 * V3 slots are left NULL when SOCFPGA_SIP_SVC_V3=0. Public wrappers in
 * socfpga_mailbox.c check for NULL before dispatch.
 * -------------------------------------------------------------------------
 */
struct mailbox_backend scsr_backend = {
	.init = scsr_mailbox_init,
	.if_cmdbuf_full = scsr_is_mailbox_cmdbuf_full,
	.if_cmdbuf_empty = scsr_is_mailbox_cmdbuf_empty,
	.wait_cmdbuf_empty = scsr_wait_for_mailbox_cmdbuf_empty,
	.write_cmd_buffer = scsr_write_mailbox_cmd_buffer,
	.fill_circular_buffer = scsr_fill_mailbox_circular_buffer,
	.read_response = scsr_mailbox_read_response,
	.read_response_async = scsr_mailbox_read_response_async,
	.poll_response = scsr_mailbox_poll_response,
	.iterate_resp = scsr_iterate_resp,
	.send_async_ext = scsr_mailbox_send_cmd_async_ext,
	.send_cmd_async = scsr_mailbox_send_cmd_async,
	.send_async = scsr_mailbox_send_cmd_async,
	.send = scsr_mailbox_send_cmd,
	.clear_response = scsr_mailbox_clear_response,
	.set_int = scsr_mailbox_set_int,
#if SOCFPGA_SIP_SVC_V3
	.get_cmd_desc = scsr_mailbox_get_cmd_desc,
	.get_resp_desc = scsr_mailbox_get_resp_desc,
	.get_free_resp_desc = scsr_mailbox_get_free_resp_desc,
	.get_free_cmd_desc = scsr_mailbox_get_free_cmd_desc,
	.free_cmd_desc = scsr_mailbox_free_cmd_desc,
	.free_resp_desc = scsr_mailbox_free_resp_desc,
	.send_async_v3 = scsr_mailbox_send_cmd_async_v3,
	.send_cmd_async_v3 = scsr_mailbox_send_cmd_async_v3,
	.response_parser = scsr_mailbox_response_parser,
	.response_handler_fsm = scsr_mailbox_response_handler_fsm,
	.response_poll_on_intr_v3 = scsr_mailbox_response_poll_on_intr_v3,
	.response_poll_v3 = scsr_mailbox_response_poll_v3,
	.init_v3 = scsr_mailbox_init_v3,
#endif /* SOCFPGA_SIP_SVC_V3 */
};

/* Expose the SCSR backend to the common core dispatcher. */
struct mailbox_backend *mailbox_backend_get(enum mailbox_backend_type type)
{
	assert(type == MAILBOX_BACKEND_SCSR);
	(void)type;

	return &scsr_backend;
}
