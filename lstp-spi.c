// SPDX-License-Identifier: GPL-2.0-only
/*
 * SPI driver for LSTP USB interface.
 *
 * Copyright (c) 2026, NVIDIA CORPORATION & AFFILIATES.  All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms and conditions of the GNU General Public License,
 * version 2, as published by the Free Software Foundation.
 *
 * This program is distributed in the hope it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 */

#include <linux/spi/spi.h>
#include <linux/bitfield.h>
#include <linux/err.h>
#include <linux/overflow.h>
#include <linux/slab.h>
#include <linux/stddef.h>

#include "lstp-main.h"

/*******************************************************************************
 * SPI command definitions
 ******************************************************************************/

/* Sub-operation opcodes embedded in MULTI_XFER payloads (spec section 4.2.2). */
enum lstp_multi_xfer_op {
	LSTP_SPI_OP_READ = 0x01,
	LSTP_SPI_OP_WRITE = 0x02,
	LSTP_SPI_OP_WRITE_READ = 0x03,
};

/* MULTI_XFER operation bytes repurpose the response bit as the CS-select MSB. */
#define LSTP_SPI_MULTI_XFER_OP_MASK GENMASK(3, 0)
#define LSTP_SPI_MULTI_XFER_CS_STATE_MASK GENMASK(5, 4)
#define LSTP_SPI_MULTI_XFER_CS_MASK GENMASK(7, 6)
#define LSTP_SPI_MULTI_XFER_NUM_CS (FIELD_MAX(LSTP_SPI_MULTI_XFER_CS_MASK) + 1)

enum lstp_spi_multi_xfer_cs_state {
	LSTP_SPI_MULTI_XFER_CS_DEASSERT = BIT(4),
	LSTP_SPI_MULTI_XFER_CS_ASSERT = BIT(5),
};

enum lstp_spi_cmd {
	LSTP_SPI_CMD_READ = 0x01,
	LSTP_SPI_CMD_WRITE = 0x02,
	LSTP_SPI_CMD_WRITE_READ = 0x03,
	LSTP_SPI_CMD_POSTED_WRITE = 0x04,
	LSTP_SPI_CMD_MULTI_XFER = 0x05
};

/* clang-format off */
enum lstp_spi_cmd_cs_toggle {
	LSTP_SPI_CMD_CS_ASSERT = 0x20,
	LSTP_SPI_CMD_CS_DEASSERT = 0x10
}; /* clang-format on */

/* clang-format off */
enum lstp_spi_cmd_cs_sel {
	LSTP_SPI_CMD_CS0 = 0x00,
	LSTP_SPI_CMD_CS1 = 0x40
}; /* clang-format on */
/* clang-format off */
static const u8 lstp_spi_legacy_cs_map[] = {
	LSTP_SPI_CMD_CS0,
	LSTP_SPI_CMD_CS1
}; /* clang-format on */

struct lstp_spi_read_req {
	__le32 len;
} __packed;

struct lstp_spi_multi_xfer_req {
	u8 num_ops;
	u8 ops[];
} __packed;

struct lstp_spi_multi_xfer_op {
	u8 opcode;
	__le32 len;
	__le32 delay_ns;
	__le32 cs_change_delay_ns;
} __packed;

/* Per-operation response in LSTP wire order: status, RX length, then RX data. */
struct lstp_spi_multi_xfer_op_resp {
	u8 status;
	__le32 data_len;
	u8 data[];
} __packed;

struct lstp_spi_config {
	u8 num_devices;
	__le32 speed_hz;
} __packed;

/* Private data for SPI controller */
struct lstp_spi_priv {
	struct spi_controller *ctrl;
	u32 current_speed_hz;
	bool multi_xfer_supported;
	bool first_xfer;
};

/* Defaults used when firmware does not provide SPI channel configuration. */
#define LSTP_SPI_DEFAULT_NUM_DEVICES 2
#define LSTP_SPI_DEFAULT_SPEED_HZ 18750000 /* 18.75 MHz */
#define LSTP_SPI_DEFAULT_CS_CHANGE_DELAY_NS (10 * NSEC_PER_USEC)

/*******************************************************************************
 * SPI controller callbacks
 ******************************************************************************/

/**
 * lstp_spi_do_transfer() - Execute a single SPI transfer with CS flags.
 * @ch:       LSTP channel to transfer on
 * @xfer:     SPI transfer descriptor containing tx/rx buffers and length
 * @cs_bits:  Chip select selection bits (LSTP_SPI_CMD_CS0..CS1)
 * @cs_flags: Chip select toggle flags (LSTP_SPI_CMD_CS_ASSERT/DEASSERT)
 *
 * Core transfer routine shared by lstp_spi_transfer_one_message(). Supports
 * three modes based on which buffers are provided:
 * - Write-Read (full duplex): Both tx_buf and rx_buf set
 * - Write only: Only tx_buf set
 * - Read only: Only rx_buf set
 *
 * Caller serialization: provided by spi_controller->io_mutex
 * (transfer_one_message is the only entry point).
 *
 * Return: 0 on success, negative errno on failure.
 */
static int lstp_spi_do_transfer(struct lstp_channel *ch, struct spi_transfer *xfer, u8 cs_bits,
				u8 cs_flags)
{
	if (xfer->word_delay.value)
		dev_warn_once(ch->dev, "%s: ch_%d: word_delay not supported, ignoring\n", __func__,
			      ch->ch_id);

	xfer->error = SPI_TRANS_FAIL_NO_START;

	struct lstp_spi_priv *priv = ch->priv;

	xfer->effective_speed_hz = priv->current_speed_hz;

	if (xfer->tx_buf && xfer->len > ch->max_tx_payload) {
		dev_err(ch->dev, "%s: ch_%d: TX transfer length %u exceeds capacity %zu\n",
			__func__, ch->ch_id, xfer->len, ch->max_tx_payload);
		return -EINVAL;
	}
	if (xfer->rx_buf && xfer->len > ch->max_rx_payload) {
		dev_err(ch->dev, "%s: ch_%d: RX transfer length %u exceeds capacity %zu\n",
			__func__, ch->ch_id, xfer->len, ch->max_rx_payload);
		return -EINVAL;
	}

	int ret;

	if (!xfer->len && !xfer->tx_buf && !xfer->rx_buf) {
		u8 cmd = LSTP_SPI_CMD_WRITE | cs_bits | cs_flags;

		ret = lstp_request(ch, cmd, NULL, 0, NULL, 0, NULL, NULL);
	} else if (xfer->tx_buf && xfer->rx_buf) {
		u8 cmd = LSTP_SPI_CMD_WRITE_READ | cs_bits | cs_flags;

		ret = lstp_request(ch, cmd, xfer->tx_buf, xfer->len, xfer->rx_buf, xfer->len, NULL,
				   NULL);
	} else if (xfer->tx_buf) {
		u8 cmd = LSTP_SPI_CMD_WRITE | cs_bits | cs_flags;

		ret = lstp_request(ch, cmd, xfer->tx_buf, xfer->len, NULL, 0, NULL, NULL);
	} else if (xfer->rx_buf) {
		struct lstp_spi_read_req req = { .len = cpu_to_le32(xfer->len) };
		u8 cmd = LSTP_SPI_CMD_READ | cs_bits | cs_flags;

		ret = lstp_request(ch, cmd, &req, sizeof(req), xfer->rx_buf, xfer->len, NULL, NULL);
	} else {
		return -EINVAL;
	}

	if (ret) {
		dev_err(ch->dev, "%s: ch_%d: Transfer failed (%pe)\n", __func__, ch->ch_id,
			ERR_PTR(ret));
		xfer->error = SPI_TRANS_FAIL_IO;
		return ret;
	}

	xfer->error = 0;
	return 0;
}

/**
 * lstp_spi_cs_change_delay_to_ns() - Resolve the delay between CS toggles.
 * @xfer:    SPI transfer containing the requested CS-change delay
 * @is_last: Whether @xfer is the final transfer in its message
 *
 * Linux applies a default 10-us delay when a non-final transfer requests a CS
 * change with a zero-valued microsecond delay. Resolve that default here so
 * firmware receives an explicit duration and does not need Linux-specific
 * timing rules.
 *
 * Return: Delay in nanoseconds, or a negative errno.
 */
static int lstp_spi_cs_change_delay_to_ns(struct spi_transfer *xfer, bool is_last)
{
	if (is_last || !xfer->cs_change)
		return 0;

	if (!xfer->cs_change_delay.value && xfer->cs_change_delay.unit == SPI_DELAY_UNIT_USECS)
		return LSTP_SPI_DEFAULT_CS_CHANGE_DELAY_NS;

	return spi_delay_to_ns(&xfer->cs_change_delay, xfer);
}

/**
 * lstp_spi_multi_xfer_validate() - Validate every transfer before any LSTP I/O.
 * @ch:   LSTP channel providing request and response payload limits
 * @mesg: SPI message whose transfers will be batched
 *
 * Marks each transfer not-started, checks buffers/sizes, and ensures every
 * individual transfer fits in an empty MULTI_XFER payload so later packing
 * cannot fail for size reasons.
 *
 * Return: 0 on success, negative errno on failure.
 */
static int lstp_spi_multi_xfer_validate(struct lstp_channel *ch, struct spi_message *mesg)
{
	struct lstp_spi_priv *priv = ch->priv;
	struct spi_transfer *xfer;
	unsigned int num_ops = 0;

	list_for_each_entry(xfer, &mesg->transfers, transfer_list) {
		size_t op_tx = sizeof(struct lstp_spi_multi_xfer_op);
		size_t op_rx = sizeof(struct lstp_spi_multi_xfer_op_resp);

		xfer->error = SPI_TRANS_FAIL_NO_START;
		xfer->effective_speed_hz = priv->current_speed_hz;

		if (xfer->word_delay.value)
			dev_warn_once(ch->dev, "%s: ch_%d: word_delay not supported, ignoring\n",
				      __func__, ch->ch_id);

		if (xfer->len && !xfer->tx_buf && !xfer->rx_buf)
			return -EINVAL;

		if (xfer->tx_buf) {
			if (check_add_overflow(op_tx, (size_t)xfer->len, &op_tx))
				return -EMSGSIZE;
		}
		if (xfer->rx_buf && check_add_overflow(op_rx, (size_t)xfer->len, &op_rx))
			return -EMSGSIZE;

		/* One op must fit alone in an otherwise empty MULTI_XFER payload. */
		if (ch->max_tx_payload < sizeof(struct lstp_spi_multi_xfer_req) ||
		    op_tx > ch->max_tx_payload - sizeof(struct lstp_spi_multi_xfer_req) ||
		    op_rx > ch->max_rx_payload)
			return -EMSGSIZE;

		num_ops++;
	}

	return num_ops ? 0 : -EINVAL;
}

/**
 * lstp_spi_multi_xfer_append_op() - Serialize one transfer into the request buffer.
 * @mesg:        SPI message (for message-end CS rules)
 * @xfer:        Transfer to append
 * @chip_select: Chip select index shared by the message
 * @cs_active:   In/out CS assert state spanning batches
 * @request_pos: In/out write cursor within the request ops payload
 *
 * Return: 0 on success, negative errno if a delay conversion fails.
 */
static int lstp_spi_multi_xfer_append_op(struct spi_message *mesg, struct spi_transfer *xfer,
					 u8 chip_select, bool *cs_active, u8 **request_pos)
{
	int delay_ns = spi_delay_to_ns(&xfer->delay, xfer);

	if (delay_ns < 0)
		return delay_ns;

	bool is_last = list_is_last(&xfer->transfer_list, &mesg->transfers);
	int cs_change_delay_ns = lstp_spi_cs_change_delay_to_ns(xfer, is_last);

	if (cs_change_delay_ns < 0)
		return cs_change_delay_ns;

	u8 operation;

	if (!xfer->len && !xfer->tx_buf && !xfer->rx_buf)
		operation = LSTP_SPI_OP_WRITE;
	else if (xfer->tx_buf && xfer->rx_buf)
		operation = LSTP_SPI_OP_WRITE_READ;
	else if (xfer->tx_buf)
		operation = LSTP_SPI_OP_WRITE;
	else
		operation = LSTP_SPI_OP_READ;

	u8 opcode = FIELD_PREP(LSTP_SPI_MULTI_XFER_OP_MASK, operation) |
		    FIELD_PREP(LSTP_SPI_MULTI_XFER_CS_MASK, chip_select);

	if (!*cs_active) {
		opcode |= LSTP_SPI_MULTI_XFER_CS_ASSERT;
		*cs_active = true;
	}
	if ((is_last && !xfer->cs_change) || (!is_last && xfer->cs_change)) {
		opcode |= LSTP_SPI_MULTI_XFER_CS_DEASSERT;
		*cs_active = false;
	}

	struct lstp_spi_multi_xfer_op *op = (void *)*request_pos;

	op->opcode = opcode;
	op->len = cpu_to_le32(xfer->len);
	op->delay_ns = cpu_to_le32(delay_ns);
	op->cs_change_delay_ns = cpu_to_le32(cs_change_delay_ns);
	*request_pos += sizeof(*op);

	if (xfer->tx_buf) {
		memcpy(*request_pos, xfer->tx_buf, xfer->len);
		*request_pos += xfer->len;
	}

	return 0;
}

/**
 * lstp_spi_multi_xfer_execute_batch() - Exchange one packed MULTI_XFER batch.
 * @ch:           LSTP channel to transfer on
 * @mesg:         SPI message owning the transfers
 * @request:      Already-packed request buffer
 * @request_len:  Packed request size
 * @response:     Response scratch buffer (capacity >= @response_capacity)
 * @response_capacity: Maximum response size permitted by the operation types
 *                     and requested lengths
 * @first:        First transfer in this batch
 * @last:         Last transfer in this batch (inclusive)
 * @op_base:      Index of @first in the full message (for logs)
 * @retry_single: Set when the outer MULTI_XFER request fails before any
 *                per-operation response can be processed
 *
 * The response contains one record per requested operation in request order.
 * Parse every record independently so all results from the submitted batch are
 * reflected in the owning transfers.
 *
 * Return: 0 when every operation succeeds, otherwise the first negative errno.
 */
static int lstp_spi_multi_xfer_execute_batch(struct lstp_channel *ch, struct spi_message *mesg,
					     struct lstp_spi_multi_xfer_req *request,
					     size_t request_len, u8 *response,
					     size_t response_capacity, struct spi_transfer *first,
					     struct spi_transfer *last, unsigned int op_base,
					     bool *retry_single)
{
	*retry_single = false;

	size_t actual_response_len;
	int lstp_status = LSTP_NO_RESPONSE_STATUS;
	int ret = lstp_request(ch, LSTP_SPI_CMD_MULTI_XFER, request, request_len, response,
			       response_capacity, &actual_response_len, &lstp_status);
	struct lstp_spi_priv *priv = ch->priv;

	if (ret) {
		if (priv->first_xfer && lstp_status == LSTP_NOT_SUPP) {
			priv->multi_xfer_supported = false;
			*retry_single = true;
			dev_warn(ch->dev,
				 "%s: ch_%d: firmware does not support MULTI_XFER, falling back to individual transfers\n",
				 __func__, ch->ch_id);
		} else if (priv->first_xfer && ret == -ETIMEDOUT) {
			priv->multi_xfer_supported = false;
			*retry_single = true;
			dev_warn(ch->dev,
				 "%s: ch_%d: MULTI_XFER encountered unexpected error (%pe), falling back to individual transfers\n",
				 __func__, ch->ch_id, ERR_PTR(ret));
		}

		priv->first_xfer = false;
		goto mark_pending;
	}

	priv->first_xfer = false;

	u8 *response_end = response + actual_response_len;
	u8 *response_pos = response;
	struct spi_transfer *xfer = first;
	int first_error = 0;

	for (unsigned int op_index = 0; op_index < request->num_ops; op_index++) {
		size_t expected_data_len = xfer->rx_buf ? xfer->len : 0;
		size_t remaining = response_end - response_pos;

		if (remaining < sizeof(struct lstp_spi_multi_xfer_op_resp)) {
			dev_err(ch->dev,
				"%s: ch_%d: MULTI_XFER operation %u response header truncated (remaining=%zu)\n",
				__func__, ch->ch_id, op_base + op_index, remaining);
			ret = -EIO;
			goto mark_pending;
		}

		struct lstp_spi_multi_xfer_op_resp *op_resp = (void *)response_pos;
		u32 data_len = le32_to_cpu(op_resp->data_len);

		response_pos = op_resp->data;
		remaining = response_end - response_pos;
		if (data_len > remaining) {
			dev_err(ch->dev,
				"%s: ch_%d: MULTI_XFER operation %u response data truncated (declared=%u, remaining=%zu)\n",
				__func__, ch->ch_id, op_base + op_index, data_len, remaining);
			ret = -EIO;
			goto mark_pending;
		}

		if (op_resp->status != LSTP_SUCCESS) {
			/*
			 * A failed READ or WRITE_READ may carry a partial result. Consume
			 * it to preserve response framing, but do not expose data from a
			 * failed transfer through the generic Linux SPI interface.
			 */
			if (data_len > expected_data_len) {
				dev_err(ch->dev,
					"%s: ch_%d: MULTI_XFER failed operation %u response data exceeds transfer length (maximum=%zu, got=%u)\n",
					__func__, ch->ch_id, op_base + op_index, expected_data_len,
					data_len);
				ret = -EIO;
				goto mark_pending;
			}

			xfer->error = SPI_TRANS_FAIL_IO;
			if (!first_error)
				first_error = -EIO;
			dev_err(ch->dev,
				"%s: ch_%d: MULTI_XFER operation %u failed (LSTP status=%u)\n",
				__func__, ch->ch_id, op_base + op_index, op_resp->status);
		} else {
			if (data_len != expected_data_len) {
				dev_err(ch->dev,
					"%s: ch_%d: MULTI_XFER operation %u response data length mismatch (expected=%zu, got=%u)\n",
					__func__, ch->ch_id, op_base + op_index, expected_data_len,
					data_len);
				ret = -EIO;
				goto mark_pending;
			}

			xfer->error = 0;
			mesg->actual_length += xfer->len;
			if (data_len)
				memcpy(xfer->rx_buf, response_pos, data_len);
		}
		response_pos += data_len;

		if (xfer != last)
			xfer = list_next_entry(xfer, transfer_list);
	}

	if (response_pos != response_end) {
		dev_err(ch->dev, "%s: ch_%d: MULTI_XFER response has %zu trailing byte(s)\n",
			__func__, ch->ch_id, response_end - response_pos);
		ret = -EIO;
		goto mark_pending;
	}

	return first_error;

mark_pending:
	list_for_each_entry(first, &mesg->transfers, transfer_list) {
		if (first->error == SPI_TRANS_FAIL_NO_START)
			first->error = SPI_TRANS_FAIL_IO;
	}
	return ret;
}

/**
 * lstp_spi_do_multi_xfer() - Execute a message as one or more MULTI_XFER batches.
 * @ch:          LSTP channel to transfer on
 * @mesg:        SPI message containing the operations to batch
 * @chip_select: Chip select index shared by the message
 * @retry_single: Set when the message may be retried with individual commands
 *
 * Validates the message, then packs each transfer into the current request as
 * it is accepted. When the next transfer would overflow, the current batch is
 * sent and awaited before packing continues.
 *
 * Return: 0 when every operation succeeds, otherwise the first negative errno.
 */
static int lstp_spi_do_multi_xfer(struct lstp_channel *ch, struct spi_message *mesg, u8 chip_select,
				  bool *retry_single)
{
	*retry_single = false;
	BUILD_BUG_ON(sizeof(struct lstp_spi_multi_xfer_req) !=
		     sizeof_field(struct lstp_spi_multi_xfer_req, num_ops));
	BUILD_BUG_ON(sizeof(struct lstp_spi_multi_xfer_op) !=
		     sizeof_field(struct lstp_spi_multi_xfer_op, opcode) +
			     sizeof_field(struct lstp_spi_multi_xfer_op, len) +
			     sizeof_field(struct lstp_spi_multi_xfer_op, delay_ns) +
			     sizeof_field(struct lstp_spi_multi_xfer_op, cs_change_delay_ns));
	BUILD_BUG_ON(sizeof(struct lstp_spi_multi_xfer_op_resp) !=
		     sizeof_field(struct lstp_spi_multi_xfer_op_resp, status) +
			     sizeof_field(struct lstp_spi_multi_xfer_op_resp, data_len));
	BUILD_BUG_ON(FIELD_MAX(LSTP_SPI_MULTI_XFER_OP_MASK) < LSTP_SPI_OP_WRITE_READ);

	int ret = lstp_spi_multi_xfer_validate(ch, mesg);

	if (ret) {
		if (ret == -EMSGSIZE)
			*retry_single = true;

		return ret;
	}

	struct lstp_spi_multi_xfer_req *request = kmalloc(ch->max_tx_payload, GFP_KERNEL);
	u8 *response = kmalloc(ch->max_rx_payload, GFP_KERNEL);

	if (!request || !response) {
		ret = -ENOMEM;
		goto out_free;
	}

	u8 *request_pos = request->ops;
	struct spi_transfer *batch_first = NULL;
	struct spi_transfer *batch_last = NULL;
	unsigned int batch_ops = 0;
	unsigned int op_index = 0;
	unsigned int batch_start = 0;
	size_t response_capacity = 0;
	bool cs_active = false;
	struct spi_transfer *xfer;

	list_for_each_entry(xfer, &mesg->transfers, transfer_list) {
		size_t op_tx = sizeof(struct lstp_spi_multi_xfer_op);
		size_t op_rx = sizeof(struct lstp_spi_multi_xfer_op_resp);
		size_t request_used = request_pos - (u8 *)request;

		if (xfer->tx_buf)
			op_tx += xfer->len;
		if (xfer->rx_buf)
			op_rx += xfer->len;

		/*
		 * Validated above: every op fits alone, and request_used /
		 * response_capacity stays within the LSTP payload limits, so these
		 * adds cannot wrap size_t for the configured payload sizes.
		 */
		if (batch_ops &&
		    (batch_ops ==
			     type_max(typeof_member(struct lstp_spi_multi_xfer_req, num_ops)) ||
		     request_used + op_tx > ch->max_tx_payload ||
		     response_capacity + op_rx > ch->max_rx_payload)) {
			request->num_ops = batch_ops;
			ret = lstp_spi_multi_xfer_execute_batch(ch, mesg, request, request_used,
								response, response_capacity,
								batch_first, batch_last,
								batch_start, retry_single);
			if (ret)
				goto out_free;

			batch_first = NULL;
			batch_last = NULL;
			batch_ops = 0;
			response_capacity = 0;
			request_pos = request->ops;
		}

		ret = lstp_spi_multi_xfer_append_op(mesg, xfer, chip_select, &cs_active,
						    &request_pos);
		if (ret)
			goto out_free;

		if (!batch_first) {
			batch_first = xfer;
			batch_start = op_index;
		}
		batch_last = xfer;
		batch_ops++;
		response_capacity += op_rx;
		op_index++;
	}

	request->num_ops = batch_ops;
	ret = lstp_spi_multi_xfer_execute_batch(ch, mesg, request, request_pos - (u8 *)request,
						response, response_capacity, batch_first,
						batch_last, batch_start, retry_single);

out_free:
	kfree(response);
	kfree(request);
	return ret;
}

/**
 * lstp_spi_transfer_one_message() - Execute a complete SPI message.
 * @ctrl: SPI controller performing the transfer
 * @mesg: SPI message containing one or more transfers
 *
 * Validates the whole message, then packs transfers into MULTI_XFER batches in a
 * single walk when firmware supports it, splitting across packets when needed.
 * Each batch is awaited before the next is packed. Firmware without MULTI_XFER
 * support uses the individual READ, WRITE, or WRITE_READ commands.
 *
 * CS management follows standard SPI semantics:
 * - CS is asserted before the first transfer
 * - CS is deasserted after the last transfer
 * - xfer->cs_change inverts the default: deasserts mid-message, or leaves
 *   CS asserted after the last transfer
 *
 * On completion (success or failure), calls spi_finalize_current_message()
 * so the subsystem can issue the next queued message.
 *
 * Context: Process context. Performs blocking USB I/O. Caller
 * serialization is provided by spi_controller->io_mutex.
 *
 * Return: 0 on success, negative errno on failure.
 */
static int lstp_spi_transfer_one_message(struct spi_controller *ctrl, struct spi_message *mesg)
{
	struct lstp_channel *ch = spi_controller_get_devdata(ctrl);
	u8 chip_select = spi_get_chipselect(mesg->spi, 0);
	int ret = 0;

	if (chip_select >= ctrl->num_chipselect) {
		dev_err(ch->dev, "%s: ch_%d: Invalid chip select %u (max %u)\n", __func__,
			ch->ch_id, chip_select, ctrl->num_chipselect - 1);
		ret = -EINVAL;
		goto finalize;
	}
	if (list_empty(&mesg->transfers))
		goto finalize;

	struct lstp_spi_priv *priv = ch->priv;

	if (priv->multi_xfer_supported) {
		bool retry_single = false;

		ret = lstp_spi_do_multi_xfer(ch, mesg, chip_select, &retry_single);
		/*
		 * Fall back when an outer MULTI_XFER request fails, including a
		 * timeout, or when local framing cannot fit an otherwise valid single
		 * command. Never replay operations from a completed batch.
		 */
		if (!ret || !retry_single)
			goto finalize;
	}

	if (chip_select >= ARRAY_SIZE(lstp_spi_legacy_cs_map)) {
		dev_err(ch->dev,
			"%s: ch_%d: Chip select %u cannot be encoded by individual SPI commands\n",
			__func__, ch->ch_id, chip_select);
		ret = -EOPNOTSUPP;
		goto finalize;
	}

	u8 cs_bits = lstp_spi_legacy_cs_map[chip_select];
	bool cs_active = false;
	struct spi_transfer *xfer;

	list_for_each_entry(xfer, &mesg->transfers, transfer_list) {
		u8 cs_flags = 0;
		bool is_last = list_is_last(&xfer->transfer_list, &mesg->transfers);

		if (!cs_active) {
			cs_flags |= LSTP_SPI_CMD_CS_ASSERT;
			cs_active = true;
		}

		if ((is_last && !xfer->cs_change) || (!is_last && xfer->cs_change)) {
			cs_flags |= LSTP_SPI_CMD_CS_DEASSERT;
			cs_active = false;
		}

		ret = lstp_spi_do_transfer(ch, xfer, cs_bits, cs_flags);
		if (ret)
			break;

		mesg->actual_length += xfer->len;

		if (!is_last && xfer->cs_change)
			spi_transfer_cs_change_delay_exec(mesg, xfer);

		spi_transfer_delay_exec(xfer);
	}

finalize:
	mesg->status = ret;
	spi_finalize_current_message(ctrl);
	return ret;
}

/**
 * lstp_spi_set_cs_timing() - Validate CS timing parameters for an SPI device.
 * @spi: SPI device whose CS timing is being configured
 *
 * Called by spi_setup(). The LSTP firmware manages CS assertion internally, so
 * fine-grained cs_setup / cs_hold / cs_inactive delays cannot be honoured.
 * Accept the configuration but warn if non-zero values were requested.
 *
 * Return: 0 always (timing is silently ignored).
 */
static int lstp_spi_set_cs_timing(struct spi_device *spi)
{
	struct lstp_channel *ch = spi_controller_get_devdata(spi->controller);

	if (spi->cs_setup.value || spi->cs_hold.value || spi->cs_inactive.value)
		dev_warn(ch->dev, "%s: ch_%d: CS timing delays not supported, ignoring\n", __func__,
			 ch->ch_id);
	return 0;
}

/**
 * lstp_spi_max_xfer_size() - Report maximum transfer size for the SPI controller.
 * @spi: SPI device querying the maximum size
 *
 * Returns the maximum number of bytes that can be transferred in a single
 * SPI transaction. This is limited by the USB endpoint buffer size minus
 * the LSTP header overhead.
 *
 * Context: Any context.
 *
 * Return: Maximum transfer size in bytes.
 */
static size_t lstp_spi_max_xfer_size(struct spi_device *spi)
{
	if (spi) {
		struct lstp_channel *ch = spi_controller_get_devdata(spi->controller);

		return min(ch->max_tx_payload, ch->max_rx_payload);
	}

	return LSTP_USB_EP_MAX_SIZE - sizeof(struct lstp_header);
}

/*******************************************************************************
 * SPI channel initialization and start
 ******************************************************************************/

/**
 * lstp_spi_create_spidev() - Create spidev devices for the SPI controller.
 * @ctrl: SPI controller to create spidev devices for
 * @ch:   LSTP channel to create spidev devices for
 *
 * Creates spidev devices on a SPI controller based on the number of chip selects.
 * Uses the "spidev" modalias which must be present in spidev's allowlist.
 */
static void lstp_spi_create_spidev(struct spi_controller *ctrl, struct lstp_channel *ch)
{
	struct lstp_spi_priv *priv = ch->priv;

	for (u8 cs = 0; cs < ctrl->num_chipselect; cs++) {
		struct spi_board_info info = {
			.max_speed_hz = priv->current_speed_hz,
			.mode = SPI_MODE_0,
			.chip_select = cs,
		};

		strscpy(info.modalias, "spidev", sizeof(info.modalias));

		if (!spi_new_device(ctrl, &info)) {
			dev_err(ch->dev, "%s: ch_%d: Could not create spidev for CS%u\n", __func__,
				ch->ch_id, cs);
		}
	}
}

/**
 * lstp_spi_init() - Initialize an LSTP SPI channel.
 * @ch:   LSTP channel to initialize as SPI controller
 * @info: config blob (struct lstp_spi_config); defaults are used if absent or short
 *
 * Allocates and initializes the SPI controller but does not register it; call
 * lstp_spi_start() once the RX URB is active to register it and create a spidev
 * for each chip select.
 *
 * Context: Process context. Called during probe before RX URB is active.
 *
 * Return: 0 on success, negative errno on failure.
 */
static int lstp_spi_init(struct lstp_channel *ch, const struct lstp_channel_init_info *info)
{
	const struct lstp_spi_config *config = info->config_len >= sizeof(*config) ? info->config :
										     NULL;
	struct lstp_spi_priv *priv = devm_kzalloc(ch->dev, sizeof(*priv), GFP_KERNEL);

	if (!priv)
		return -ENOMEM;

	struct spi_controller *ctrl = devm_spi_alloc_host(ch->dev, 0);

	if (!ctrl)
		return -ENOMEM;

	/* Parse SPI config (uses defaults if no config is present) */
	u8 num_devices;
	u32 speed_hz;

	if (config) {
		num_devices = config->num_devices;
		speed_hz = le32_to_cpu(config->speed_hz);
	} else {
		/* Firmware without SPI channel configuration uses the defaults. */
		dev_err(ch->dev, "%s: ch_%d: No SPI channel config, using defaults\n", __func__,
			ch->ch_id);
		num_devices = LSTP_SPI_DEFAULT_NUM_DEVICES;
		speed_hz = LSTP_SPI_DEFAULT_SPEED_HZ;
	}

	if (num_devices == 0 || num_devices > LSTP_SPI_MULTI_XFER_NUM_CS) {
		dev_err(ch->dev, "%s: ch_%d: Invalid num_devices %u (max %lu)\n", __func__,
			ch->ch_id, num_devices, LSTP_SPI_MULTI_XFER_NUM_CS);
		return -EINVAL;
	}
	/* Optimistically try MULTI_XFER; the first request determines support. */
	priv->multi_xfer_supported = true;
	priv->first_xfer = true;
	if (num_devices > ARRAY_SIZE(lstp_spi_legacy_cs_map))
		priv->first_xfer = false;

	if (speed_hz == 0) {
		dev_err(ch->dev, "%s: ch_%d: Device returned SPI speed of %u Hz\n", __func__,
			ch->ch_id, speed_hz);
		return -EINVAL;
	}

	spi_controller_set_devdata(ctrl, ch);
	ctrl->bus_num = -1;
	ctrl->num_chipselect = num_devices;
	ctrl->transfer_one_message = lstp_spi_transfer_one_message;
	ctrl->max_transfer_size = lstp_spi_max_xfer_size;
	ctrl->set_cs_timing = lstp_spi_set_cs_timing;

	/* Set firmware node so SPI core auto-enumerates child devices (DT or ACPI) */
	device_set_node(&ctrl->dev, ch->fwnode);

	priv->ctrl = ctrl;
	priv->current_speed_hz = speed_hz;

	ch->priv = priv;

	dev_dbg(ch->dev, "%s: ch_%d: Initialized as %s\n", __func__, ch->ch_id, ch->display_name);
	return 0;
}

/**
 * lstp_spi_start() - Start an LSTP SPI channel.
 * @ch: LSTP channel to start
 *
 * Registers the SPI controller with the Linux SPI subsystem and creates
 * a spidev device for each chip select so that userspace can access the
 * bus via /dev/spidevN.CS.
 *
 * Context: Process context. Called during probe after RX URB is active.
 *
 * Return: 0 on success, negative errno on failure.
 */
static int lstp_spi_start(struct lstp_channel *ch)
{
	struct lstp_spi_priv *priv = ch->priv;

	if (!priv || !priv->ctrl) {
		dev_err(ch->dev, "%s: ch_%d: SPI controller not initialized\n", __func__,
			ch->ch_id);
		return -EINVAL;
	}

	struct spi_controller *ctrl = priv->ctrl;
	int ret = devm_spi_register_controller(ch->dev, ctrl);

	if (ret) {
		dev_err(ch->dev, "%s: ch_%d: Could not register SPI controller (%pe)\n", __func__,
			ch->ch_id, ERR_PTR(ret));
		return ret;
	}

	if (ch->fwnode) {
		unsigned int child_count = 0;
		struct fwnode_handle *child;

		fwnode_for_each_available_child_node(ch->fwnode, child)
			child_count++;

		if (child_count == 0) {
			dev_warn(ch->dev,
				 "%s: ch_%d: Firmware node present but defines no SPI devices\n",
				 __func__, ch->ch_id);
		} else {
			dev_info(ch->dev, "%s: ch_%d: Firmware node present with %u SPI devices\n",
				 __func__, ch->ch_id, child_count);
		}
	} else if (lstp_auto_bind_spidev) {
		lstp_spi_create_spidev(ctrl, ch);
	}

	deprecated_lstp_channel_publish_child_dev(ch, &ctrl->dev);

	dev_info(ch->dev, "%s: ch_%d: Started as %s (devices=%u, speed=%u Hz)\n", __func__,
		 ch->ch_id, ch->display_name, ctrl->num_chipselect, priv->current_speed_hz);
	return 0;
}

/* clang-format off */
LSTP_SUBSYS(spi, LSTP_CHANNEL_TYPE_SPI, lstp_spi_init, lstp_spi_start,
	    .fwnode_compatible = "nvidia,lstp-spi",
);
/* clang-format on */
