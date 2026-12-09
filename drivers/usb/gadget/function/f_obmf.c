// SPDX-License-Identifier: GPL-2.0-only
/*
 * f_obmf.c: OBMF-ICP over USB, device side of memory device channels
 *
 * The function presents an OCP OBMF-ICP over USB 1.0 interface with the
 * channels made in its configfs directory, each a memory device that the
 * host produces and this device consumes (OBMF-ICP 1.0.0, 4.2). The host
 * reads the channel 0 registers below and enables a channel once it serves
 * its memory.
 */

/* The register layout before Errata 1, in place of the one in obmf.h */
#if IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0)
#include <linux/usb/obmf-v100.h>
#endif
#include <linux/auxiliary_bus.h>
#include <linux/bitfield.h>
#include <linux/cleanup.h>
#include <linux/debugfs.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/log2.h>
#include <linux/module.h>
#include <linux/nls.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/unaligned.h>
#include <linux/usb.h>
#include <linux/usb/ch9.h>
#include <linux/usb/composite.h>
#include <linux/usb/gadget.h>
#include <linux/usb/obmf.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include <kunit/static_stub.h>

#include "configfs.h"
#include "u_obmf.h"

/*
 * The register layout the function is built for, OBMF-ICP 1.0.0 or
 * OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026), as the bind line and the module
 * information name it
 */
#if IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0)
#define F_OBMF_LAYOUT_WORD "1.0.0"
#else
#define F_OBMF_LAYOUT_WORD "errata1"
#endif

/*
 * OBMF-ICP 1.0.0, 5.3, Table 5: every MMIO payload starts with the
 * transaction and a reserved byte, answers included
 */
#define F_OBMF_MMIO_HEAD_LEN 2
#define F_OBMF_MMIO_TRANSACTION GENMASK(2, 0)

/*
 * A channel 0 Short Read of up to 64 bytes is never refused for its
 * size: OBMF-ICP 1.0.0, 3.2 item 30 asks a 64-byte payload, head
 * included, and some hosts read 64 data bytes at a time
 */
#define F_OBMF_MIN_CH0_READ 64

/* OBMF-ICP 1.0.0, 5.15.1, Table 74: MEM_DEV_STATUS */
#define F_OBMF_MEMDEV_WRITE_PROTECTED BIT(0)

/*
 * OBMF-ICP 1.0.0, 5.15.2, Table 87: CAPABILITIES, neither WRITEABLE nor
 * NO_ERASE: the memory is the host's, read only here
 */
#define F_OBMF_CAPABILITIES 0

/* OBMF-ICP 1.0.0, 5.15, Table 65: HEALTH_STATUS "Status OK" */
#define F_OBMF_HEALTH_OK 1
/* and "Channel not ready, configuration not present or configuration error" */
#define F_OBMF_HEALTH_CFG_ERROR 3

/*
 * OBMF-ICP 1.0.0, 5.15, Table 64: CONFIG_STATUS, the same bit in either
 * layout
 */
#define F_OBMF_RUNTIME_CONFIG_APPLIED BIT(4)

/*
 * OBMF-ICP 1.0.0, 5.15, Table 64: CHANNEL_N_OFFSET, one per channel
 * number from 1, in the table
 */
#define F_OBMF_CH_OFFSET(n) (OBMF_CH0_TABLE + 4 * ((n) - 1))

/* Option defaults and limits, sizes in bytes */
#define F_OBMF_DEVICE_SIZE SZ_64K
#define F_OBMF_ERASE_SIZE SZ_4K
#define F_OBMF_MAX_READ_SIZE 512
#define F_OBMF_READ_SIZE_MIN 64
#define F_OBMF_READ_SIZE_MAX SZ_4K
#define F_OBMF_VENDOR_ID 0xffff

#define F_OBMF_IN_REQS 4
#define F_OBMF_OUT_REQS 2

/*
 * The delays of the retry of refused OUT requests, in ms: the first, the
 * one that reports, the longest
 */
#define F_OBMF_RETRY_MS 10
#define F_OBMF_RETRY_SAY_MS 1000
#define F_OBMF_RETRY_MAX_MS 60000

/*
 * How many times one Memory Read a CHANNEL_RESET dropped is sent again
 * before the reader gets -EIO, in the layout before Errata 1: the reset
 * ends only the request the host could not answer, and the channel stays
 * on with the same image, so the same read is served the next time; the
 * bound ends the read of a host that resets the channel at each try. A
 * read of several Memory Reads gets the bound for each of them. In
 * Errata 1 (3 Dec 2026) the reset disables the channel, and the read sent again
 * fails -ENODEV.
 */
#define F_OBMF_RESET_RETRIES 5

/**
 * struct f_obmf_ch_type - what a kind of channel adds to the function
 * @name: the prefix of its configfs group and the name of its auxiliary
 *	device
 * @desc: what its auxiliary device is, for the log
 * @type: CHANNEL_TYPE
 * @role: DEVICE_ROLE
 * @requests: the function sends requests on the channel
 * @cfg_size: the size of its CONFIGURATION_DATA
 * @cfs_type: its configfs group's attributes
 * @init: sets its options to their defaults
 * @conflict: why its options cannot go together, NULL if they can
 * @cfg_fill: writes its CONFIGURATION_DATA
 * @payload: MAX_REQUEST_PAYLOAD_SIZE and MAX_RESPONSE_PAYLOAD_SIZE: the
 *	largest message either way, header included
 * @specific_status: CHANNEL_SPECIFIC_STATUS
 * @rx_request: answers a request from the host, under read_spinlock
 * @aux_add: adds the channel's auxiliary device, under the instance's lock,
 *	for the channel's online state counted @gen
 */
struct f_obmf_ch_type {
	const char *name;
	const char *desc;
	u8 type;
	u8 role;
	bool requests;
	u32 cfg_size;
	const struct config_item_type *cfs_type;
	void (*init)(struct f_obmf_ch *ch);
	const char *(*conflict)(const struct f_obmf_ch *ch);
	void (*cfg_fill)(const struct f_obmf_ch *ch, void *cfg);
	u16 (*payload)(const struct f_obmf_ch *ch);
	u8 (*specific_status)(const struct f_obmf_ch *ch);
	void (*rx_request)(struct f_obmf *obmf, struct f_obmf_ch *ch,
			   const u8 *p, size_t len);
	int (*aux_add)(struct f_obmf_ch *ch, unsigned int gen);
};

/**
 * struct f_obmf - the function in one configuration
 * @func: the function
 * @opts: its instance, which holds the channels
 * @in_ep: bulk IN
 * @out_ep: bulk OUT
 * @in_req: the IN requests: F_OBMF_IN_REQS for answers, then one for each
 *	channel the function sends requests on
 * @out_req: the OUT requests
 * @in_free: IN requests free for answers, under the instance's
 *	read_spinlock
 * @rd_free: IN requests free for the channels' requests, likewise, so that
 *	answers the host does not read never take a channel's; a request
 *	takes one of @in_free when none is free here
 * @in_ready: IN requests holding a message, to be queued in order
 * @in_busy: a sender has dropped read_spinlock to queue an IN request; it
 *	queues @in_ready before it returns
 * @out_held: OUT messages waiting for an IN request for their answer
 * @out_free: OUT requests neither queued, in their completion nor in
 *	@out_held or @out_cancelled; each OUT request is in one of these
 *	places, and moves between them under read_spinlock
 * @out_cancelled: OUT requests queued under the setting still current at
 *	their completion, whose transfer the UDC cancelled, shut down or
 *	aborted; queued again only at the next selection of the interface
 * @out_stamp: the instance's setting count each OUT request was last
 *	queued under, by its index in @out_req
 * @out_retry: queues @out_free again after a refusal, as no completion or
 *	send may come to do it; enabled while bound
 * @retry_ms: its next delay, under read_spinlock
 * @retry_said: it reported the refusals in this binding, likewise
 * @msg_len: the longest message either way, header included
 * @out_len: the OUT request length: @msg_len and one byte more, aligned for
 *	the endpoint, so that a message of whole packets and the zero-length
 *	packet after it end one transfer
 */
struct f_obmf {
	struct usb_function func;
	struct f_obmf_opts *opts;
	struct usb_ep *in_ep;
	struct usb_ep *out_ep;
	struct usb_request *in_req[F_OBMF_IN_REQS + F_OBMF_MAX_CHANNELS];
	struct usb_request *out_req[F_OBMF_OUT_REQS];
	struct list_head in_free;
	struct list_head rd_free;
	struct list_head in_ready;
	bool in_busy;
	struct list_head out_held;
	struct list_head out_free;
	struct list_head out_cancelled;
	unsigned int out_stamp[F_OBMF_OUT_REQS];
	struct delayed_work out_retry;
	unsigned int retry_ms;
	bool retry_said;
	size_t msg_len;
	size_t out_len;
};

static inline struct f_obmf *func_to_obmf(struct usb_function *f)
{
	return container_of(f, struct f_obmf, func);
}

/* OBMF-ICP over USB 1.0, 5.1 and 5.3: one interface, bulk OUT and IN */
static struct usb_interface_descriptor f_obmf_intf_desc = {
	.bLength = USB_DT_INTERFACE_SIZE,
	.bDescriptorType = USB_DT_INTERFACE,
	.bNumEndpoints = 2,
	.bInterfaceClass = USB_CLASS_MISC,
	.bInterfaceSubClass = OBMF_USB_SUBCLASS,
	.bInterfaceProtocol = OBMF_USB_PROTOCOL,
};

/* The transfer sizes are set at bind */
static struct obmf_usb_func_desc f_obmf_func_desc = {
	.length = sizeof(struct obmf_usb_func_desc),
	.descriptor_type = USB_DT_CS_INTERFACE,
	.descriptor_subtype = OBMF_USB_FUNCTIONAL,
	.bcd_obmf_version = cpu_to_le16(OBMF_USB_VERSION),
};

static struct usb_endpoint_descriptor f_obmf_fs_in_desc = {
	.bLength = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType = USB_DT_ENDPOINT,
	.bEndpointAddress = USB_DIR_IN,
	.bmAttributes = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize = cpu_to_le16(64),
};

static struct usb_endpoint_descriptor f_obmf_fs_out_desc = {
	.bLength = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType = USB_DT_ENDPOINT,
	.bEndpointAddress = USB_DIR_OUT,
	.bmAttributes = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize = cpu_to_le16(64),
};

static struct usb_endpoint_descriptor f_obmf_hs_in_desc = {
	.bLength = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType = USB_DT_ENDPOINT,
	.bmAttributes = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize = cpu_to_le16(512),
};

static struct usb_endpoint_descriptor f_obmf_hs_out_desc = {
	.bLength = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType = USB_DT_ENDPOINT,
	.bmAttributes = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize = cpu_to_le16(512),
};

static struct usb_endpoint_descriptor f_obmf_ss_in_desc = {
	.bLength = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType = USB_DT_ENDPOINT,
	.bmAttributes = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize = cpu_to_le16(1024),
};

static struct usb_endpoint_descriptor f_obmf_ss_out_desc = {
	.bLength = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType = USB_DT_ENDPOINT,
	.bmAttributes = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize = cpu_to_le16(1024),
};

static struct usb_ss_ep_comp_descriptor f_obmf_ss_comp_desc = {
	.bLength = sizeof(f_obmf_ss_comp_desc),
	.bDescriptorType = USB_DT_SS_ENDPOINT_COMP,
};

static struct usb_descriptor_header *f_obmf_fs_descs[] = {
	(struct usb_descriptor_header *)&f_obmf_intf_desc,
	(struct usb_descriptor_header *)&f_obmf_func_desc,
	(struct usb_descriptor_header *)&f_obmf_fs_out_desc,
	(struct usb_descriptor_header *)&f_obmf_fs_in_desc,
	NULL,
};

static struct usb_descriptor_header *f_obmf_hs_descs[] = {
	(struct usb_descriptor_header *)&f_obmf_intf_desc,
	(struct usb_descriptor_header *)&f_obmf_func_desc,
	(struct usb_descriptor_header *)&f_obmf_hs_out_desc,
	(struct usb_descriptor_header *)&f_obmf_hs_in_desc,
	NULL,
};

static struct usb_descriptor_header *f_obmf_ss_descs[] = {
	(struct usb_descriptor_header *)&f_obmf_intf_desc,
	(struct usb_descriptor_header *)&f_obmf_func_desc,
	(struct usb_descriptor_header *)&f_obmf_ss_out_desc,
	(struct usb_descriptor_header *)&f_obmf_ss_comp_desc,
	(struct usb_descriptor_header *)&f_obmf_ss_in_desc,
	(struct usb_descriptor_header *)&f_obmf_ss_comp_desc,
	NULL,
};

/* OBMF-ICP over USB 1.0, 5.1: iInterface */
static struct usb_string f_obmf_string_defs[] = { [0].s = "OCP OBMF", {} };

static struct usb_gadget_strings f_obmf_string_table = {
	.language = 0x0409, /* en-us */
	.strings = f_obmf_string_defs,
};

static struct usb_gadget_strings *f_obmf_strings[] = {
	&f_obmf_string_table,
	NULL,
};

/* The channel of @number while bound, NULL if there is none */
static struct f_obmf_ch *f_obmf_ch_get(const struct f_obmf_opts *opts,
				       unsigned int number)
{
	if (!number || number > F_OBMF_MAX_CHANNELS)
		return NULL;
	return opts->table[number];
}

/* The bound channel next above @number, NULL after the last */
static struct f_obmf_ch *f_obmf_next(const struct f_obmf_opts *opts,
				     unsigned int number)
{
	while (++number <= F_OBMF_MAX_CHANNELS) {
		if (opts->table[number])
			return opts->table[number];
	}
	return NULL;
}

/* The bound channel next below @number, NULL before the first */
static struct f_obmf_ch *f_obmf_prev(const struct f_obmf_opts *opts,
				     unsigned int number)
{
	while (--number) {
		if (opts->table[number])
			return opts->table[number];
	}
	return NULL;
}

/*
 * Both transfer sizes: the largest message of any channel, header
 * included, and at least the answer to a 64-byte channel 0 read
 */
static u16 f_obmf_transfer_size(const struct f_obmf_opts *opts)
{
	const struct f_obmf_ch *ch;
	u16 size = OBMF_HDR_LEN + F_OBMF_MMIO_HEAD_LEN + F_OBMF_MIN_CH0_READ;

	list_for_each_entry(ch, &opts->channels, list)
		size = max(size, ch->type->payload(ch));
	return size;
}

/*
 * CHANNEL_STATUS. The configuration in force is always the gadget's;
 * after an apply of another one, CONFIGURATION_VALID 0 and HEALTH_STATUS 3
 * report that it was not taken (OBMF-ICP 1.0.0, 5.15, runtime step 4).
 * In Errata 1 (3 Dec 2026) RUNTIME_CONFIG_SUPPORTED reads 1: the function has
 * no configuration lock, so nothing disables runtime configuration.
 */
static u16 f_obmf_ch_status(const struct f_obmf_ch *ch)
{
	u16 v = ch->ch_status;

	if (ch->rejected)
		v |= FIELD_PREP(OBMF_CH_STATUS_HEALTH, F_OBMF_HEALTH_CFG_ERROR);
	else
		v |= FIELD_PREP(OBMF_CH_STATUS_HEALTH, F_OBMF_HEALTH_OK) |
		     OBMF_CH_STATUS_CONFIG_VALID;
	if (!IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0)) {
		v |= OBMF_CH_STATUS_RUNTIME_SUPPORTED;
		if (ch->enabled)
			v |= OBMF_CH_STATUS_ENABLED;
	}
	return v;
}

/*
 * MAX_REQUEST_PAYLOAD_SIZE and MAX_RESPONSE_PAYLOAD_SIZE: the payload,
 * and the message header too in the layout before Errata 1, whose devices
 * count it (OBMF_LIMIT_HDR)
 */
static u16 f_obmf_ch_limit(const struct f_obmf_ch *ch)
{
	return ch->type->payload(ch) - OBMF_HDR_LEN + OBMF_LIMIT_HDR;
}

/* A register of @len bytes, 1 or 2, at @p: little endian */
static void f_obmf_put_reg(u8 *p, unsigned int len, u16 v)
{
	if (len == 1)
		*p = v;
	else
		put_unaligned_le16(v, p);
}

/* The registers of a channel's header that change while it is bound */
static void f_obmf_ch_regs(const struct f_obmf_ch *ch, u8 *h)
{
	f_obmf_put_reg(h + OBMF_CH_STATUS, OBMF_CH_STATUS_LEN,
		       f_obmf_ch_status(ch));
	f_obmf_put_reg(h + OBMF_CH_CONTROL, OBMF_CH_CONTROL_LEN,
		       ch->ch_control);
	h[OBMF_CH_SPECIFIC_STATUS] = ch->type->specific_status(ch);
}

/* A channel's header (OBMF-ICP 1.0.0, 5.15, Table 65) */
static void f_obmf_ch_hdr_fill(const struct f_obmf_ch *ch, u8 *h)
{
	struct obmf_ch_prefix *p = (void *)h;
	u16 max = f_obmf_ch_limit(ch);

	p->channel_type = ch->type->type;
	p->channel_number = ch->number;
	memcpy(p->channel_name, ch->channel_name,
	       strnlen(ch->channel_name, sizeof(p->channel_name)));
	p->device_role = ch->type->role;
	f_obmf_ch_regs(ch, h);
	put_unaligned_le16(max, h + OBMF_CH_MAX_REQUEST);
	put_unaligned_le16(max, h + OBMF_CH_MAX_RESPONSE);
	put_unaligned_le32(ch->type->cfg_size, h + OBMF_CH_CONFIG_SIZE);
}

/* The bytes of a channel's header that change while it is bound */
static void f_obmf_ch_live(struct f_obmf_ch *ch)
{
	lockdep_assert_held(&ch->opts->read_spinlock);
	f_obmf_ch_regs(ch, ch->opts->image + ch->hdr);
}

/* The queue, apart so that the KUnit cases can stand in for the UDC */
static int f_obmf_ep_queue(struct usb_ep *ep, struct usb_request *req)
{
	KUNIT_STATIC_STUB_REDIRECT(f_obmf_ep_queue, ep, req);
	return usb_ep_queue(ep, req, GFP_ATOMIC);
}

/*
 * Puts the header of a message of @len payload bytes in a free IN request
 * and returns where its payload goes, for the caller to fill under the
 * lock; f_obmf_in_kick() queues it once the caller has done with the
 * state the lock protects. An answer takes
 * one of @in_free. A request takes one of @rd_free, else one of @in_free:
 * the channel's request before may still be at the UDC, unread by the host
 * or with its completion still to come.
 */
static u8 *f_obmf_msg(struct f_obmf *obmf, u8 channel, u8 status, size_t len)
{
	struct usb_request *req = NULL;
	struct obmf_hdr *h;

	lockdep_assert_held(&obmf->opts->read_spinlock);
	if (!(status & OBMF_HDR_RQRESP))
		req = list_first_entry_or_null(&obmf->rd_free,
					       struct usb_request, list);
	if (!req)
		req = list_first_entry_or_null(&obmf->in_free,
					       struct usb_request, list);
	if (!req)
		return ERR_PTR(-EAGAIN);
	if (WARN_ON_ONCE(OBMF_HDR_LEN + len > obmf->msg_len))
		return ERR_PTR(-EMSGSIZE);
	h = req->buf;
	h->channel = channel;
	h->status = status;
	h->size = cpu_to_le16(len);
	req->length = OBMF_HDR_LEN + len;
	/* OBMF-ICP over USB 1.0, 6.1: a short packet ends a message */
	req->zero = 1;
	list_move_tail(&req->list, &obmf->in_ready);
	return req->buf + OBMF_HDR_LEN;
}

static int f_obmf_send(struct f_obmf *obmf, u8 channel, u8 status,
		       const void *data, size_t len)
{
	u8 *p = f_obmf_msg(obmf, channel, status, len);

	if (IS_ERR(p))
		return PTR_ERR(p);
	if (len)
		memcpy(p, data, len);
	return 0;
}

static void f_obmf_reply(struct f_obmf *obmf, u8 channel, u8 status,
			 const void *data, size_t len)
{
	f_obmf_send(obmf, channel, status | OBMF_HDR_RQRESP, data, len);
}

/*
 * A channel 0 answer: the MMIO head, with the request's transaction and
 * the reserved bits 0 (OBMF-ICP 1.0.0, 5.3, Table 5), then @len bytes of
 * a read's data
 */
static void f_obmf_ch0_reply(struct f_obmf *obmf, u8 trans, u8 status,
			     const void *data, size_t len)
{
	u8 *p = f_obmf_msg(obmf, 0, status | OBMF_HDR_RQRESP,
			   F_OBMF_MMIO_HEAD_LEN + len);

	if (IS_ERR(p))
		return;
	p[0] = trans & F_OBMF_MMIO_TRANSACTION;
	p[1] = 0;
	if (len)
		memcpy(p + F_OBMF_MMIO_HEAD_LEN, data, len);
}

/* A free IN request back on its list: the first F_OBMF_IN_REQS answer */
static void f_obmf_in_put(struct f_obmf *obmf, struct usb_request *req)
{
	unsigned int i;

	for (i = 0; i < F_OBMF_IN_REQS; i++) {
		if (obmf->in_req[i] == req) {
			list_add_tail(&req->list, &obmf->in_free);
			return;
		}
	}
	list_add_tail(&req->list, &obmf->rd_free);
}

/* The messages not queued yet are dropped, their requests free again */
static void f_obmf_in_drop_ready(struct f_obmf *obmf)
{
	struct usb_request *req, *n;

	list_for_each_entry_safe(req, n, &obmf->in_ready, list) {
		list_del(&req->list);
		f_obmf_in_put(obmf, req);
	}
}

/* The channel's waiting request ends with @err */
static void f_obmf_rd_end(struct f_obmf_ch *ch, int err)
{
	lockdep_assert_held(&ch->opts->read_spinlock);
	if (!ch->rd_armed)
		return;
	ch->rd_armed = false;
	ch->rd_err = err;
	ch->rd_done = true;
	wake_up(&ch->queue);
}

/*
 * The channel's read @req did not reach the host whole, so no answer to
 * it can come: its read fails with @err, or, its reader gone, the hold
 * for it ends
 */
static void f_obmf_rd_unsent(struct f_obmf_ch *ch, struct usb_request *req,
			     int err)
{
	lockdep_assert_held(&ch->opts->read_spinlock);
	if (req != ch->rd_req)
		return;
	ch->rd_req = NULL;
	if (ch->rd_armed) {
		f_obmf_rd_end(ch, err);
	} else if (ch->held) {
		ch->held = false;
		wake_up(&ch->queue);
	}
}

/* The one message that is not an answer: a read (OBMF-ICP 1.0.0, 5.12) */
static bool f_obmf_is_read(const struct usb_request *req)
{
	const struct obmf_hdr *h = req->buf;

	return !(h->status & OBMF_HDR_RQRESP);
}

/*
 * Queues @req, a message built while the instance's setting count was
 * @setting, only if the count has not moved: the interface has not been
 * reset or disabled since. The count moves under @queue_lock, which is
 * held across the queue call, so the edge comes either after it, and its
 * usb_ep_disable() gives the request back, or before it, and nothing of
 * the old setting is queued.
 */
static int f_obmf_in_queue(struct f_obmf *obmf, struct usb_request *req,
			   unsigned int setting)
{
	struct f_obmf_opts *opts = obmf->opts;

	KUNIT_STATIC_STUB_REDIRECT(f_obmf_in_queue, obmf, req, setting);
	guard(spinlock)(&opts->queue_lock);
	if (opts->setting != setting)
		return -ESHUTDOWN;
	return f_obmf_ep_queue(obmf->in_ep, req);
}

/*
 * Queues the messages in @in_ready, in order. A UDC may give a request
 * back from within usb_ep_queue() (dummy_hcd does, for a short IN
 * request), and the completion takes read_spinlock, so the lock is
 * dropped around the queue. @in_busy, set before, makes a completion
 * that comes meanwhile leave the messages it adds to this loop: they go
 * out in order and no queue call runs inside another.
 */
static void f_obmf_in_kick(struct f_obmf *obmf)
	__must_hold(&obmf->opts->read_spinlock)
{
	struct f_obmf_opts *opts = obmf->opts;
	const struct obmf_hdr *h;
	struct usb_request *req;
	unsigned int setting;
	struct f_obmf_ch *ch;
	int ret;

	lockdep_assert_held(&opts->read_spinlock);
	while (!obmf->in_busy) {
		if (opts->active != obmf) {
			/* Disabled: unbind may wait for the sender */
			f_obmf_in_drop_ready(obmf);
			wake_up(&opts->read_queue);
			return;
		}
		req = list_first_entry_or_null(&obmf->in_ready,
					       struct usb_request, list);
		if (!req)
			return;
		list_del(&req->list);
		/* Once queued, the request may be back and in use again */
		h = req->buf;
		ch = f_obmf_is_read(req) ? f_obmf_ch_get(opts, h->channel) :
					   NULL;
		obmf->in_busy = true;
		setting = opts->setting;
		spin_unlock(&opts->read_spinlock);
		ret = f_obmf_in_queue(obmf, req, setting);
		spin_lock(&opts->read_spinlock);
		obmf->in_busy = false;
		if (!ret) {
			if (ch)
				ch->stats.tx_requests++;
			continue;
		}
		f_obmf_in_put(obmf, req);
		if (ret != -ESHUTDOWN)
			opts->stats.tx_errors++;
		if (!ch)
			continue;
		/*
		 * The request ends at once; f_obmf_ch_request() says why. A UDC
		 * refuses with -ESHUTDOWN once disconnected, which may be before
		 * the disconnect reaches f_obmf_disable(): the channel is going.
		 * A request not queued for a reset in between already ended.
		 */
		f_obmf_rd_unsent(ch, req, ret == -ESHUTDOWN ? -ENODEV : -ECOMM);
	}
}

/*
 * An answer names no request (OBMF-ICP 1.0.0, 5.12, Table 62), so a request
 * that lost its waiting reader stays outstanding: nothing else is sent on
 * the channel until its answer comes, the host resets the channel, the
 * request turns out not to have reached the host whole (the UDC refused
 * it, or its transfer ended in an error or was cancelled), the interface
 * is reset or goes down, or the function is unbound. The channel disabled
 * touches no endpoint, so the host may still read the request and answer
 * it after the channel is on again: the hold stays across it.
 */
static void f_obmf_hold(struct f_obmf_ch *ch)
{
	lockdep_assert_held(&ch->opts->read_spinlock);
	ch->held = true;
	ch->held_said = false;
}

/*
 * Online: the interface is selected and the channel enabled: by
 * CHANNEL_ENABLE as the host writes it in the layout before Errata 1, by
 * the CHANNEL_ENABLE of the last apply taken in Errata 1 (3 Dec 2026),
 * Issue 7. Each change is counted, so that a reader of the device added
 * before sees the channel went offline even when it is online again by then.
 * A read on the wire at the off fails and its request stays outstanding.
 */
static void f_obmf_update_online(struct f_obmf_ch *ch)
{
	struct f_obmf_opts *opts = ch->opts;
	bool on = opts->active &&
		  (IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0) ?
			   ch->ch_control & OBMF_CH_CONTROL_ENABLE :
			   ch->enabled);

	lockdep_assert_held(&opts->read_spinlock);
	if (on == ch->online)
		return;
	ch->online = on;
	ch->gen++;
	if (on) {
		ch->rd_size = ch->type->payload(ch) - OBMF_HDR_LEN;
	} else if (ch->rd_armed) {
		f_obmf_rd_end(ch, -ENODEV);
		f_obmf_hold(ch);
	}
	wake_up(&ch->queue);
	/* The auxiliary device follows in process context */
	queue_work(system_dfl_wq, &opts->work);
}

/*
 * CONFIG_STATUS[RUNTIME_CONFIG_APPLIED] after a valid apply: set once each
 * enabled channel that received an apply reports CONFIGURATION_VALID
 * with no CHANNEL_ERROR_INDICATOR, else clear (OBMF-ICP 1.0.0, 5.15,
 * Table 64). A rejected apply clears it whatever the channel's ENABLE.
 * The layout before Errata 1 only.
 */
static void f_obmf_runtime_applied(struct f_obmf_opts *opts)
{
	u8 *st = opts->image + OBMF_CH0_CONFIG_STATUS;
	const struct f_obmf_ch *ch;
	bool set = true;

	lockdep_assert_held(&opts->read_spinlock);
	for (ch = f_obmf_next(opts, 0); ch;
	     ch = f_obmf_next(opts, ch->number)) {
		if (ch->ch_control & OBMF_CH_CONTROL_ENABLE && ch->applied &&
		    (ch->rejected || ch->ch_status & OBMF_CH_STATUS_ERROR))
			set = false;
	}
	if (set)
		*st |= F_OBMF_RUNTIME_CONFIG_APPLIED;
	else
		*st &= ~F_OBMF_RUNTIME_CONFIG_APPLIED;
}

/* Apart so that the KUnit cases can count the reports */
static void f_obmf_say_rejected(struct f_obmf_ch *ch)
{
	KUNIT_STATIC_STUB_REDIRECT(f_obmf_say_rejected, ch);
	dev_warn_ratelimited(ch->opts->parent,
			     "obmf: channel %u: configuration change refused\n",
			     ch->number);
}

/*
 * APPLY_CONFIGURATION. The gadget's configuration is set in configfs and
 * a host cannot change it: an apply with nothing written, or with what
 * is in force, is taken; one of anything else is refused. The bytes
 * written are dropped either way. In Errata 1 (3 Dec 2026) a taken apply
 * enables or disables the channel as CHANNEL_ENABLE was written, and sets
 * RUNTIME_CONFIG_APPLIED, which a refused one leaves as it was (Issue 6);
 * a refused one changes neither.
 */
static void f_obmf_apply(struct f_obmf_ch *ch)
{
	struct f_obmf_opts *opts = ch->opts;
	const u8 *h = opts->image + ch->hdr;
	bool same;

	same = !ch->staged ||
	       (!memcmp(ch->stage_name,
			h + offsetof(struct obmf_ch_prefix, channel_name),
			sizeof(ch->stage_name)) &&
		!memcmp(ch->stage_cfg, h + OBMF_CH_HDR_LEN,
			ch->type->cfg_size));
	ch->staged = false;
	ch->applied = true;
	ch->rejected = !same;
	if (same) {
		if (IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0)) {
			f_obmf_runtime_applied(opts);
		} else {
			ch->enabled = ch->ch_control & OBMF_CH_CONTROL_ENABLE;
			opts->image[OBMF_CH0_CONFIG_STATUS] |=
				F_OBMF_RUNTIME_CONFIG_APPLIED;
		}
		ch->stats.applies++;
		return;
	}
	ch->ch_status |= OBMF_CH_STATUS_ERROR;
	if (IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0))
		opts->image[OBMF_CH0_CONFIG_STATUS] &=
			~F_OBMF_RUNTIME_CONFIG_APPLIED;
	ch->stats.apply_rejected++;
	f_obmf_say_rejected(ch);
}

/* @req is in @in_ready: not queued yet */
static bool f_obmf_in_ready_has(struct f_obmf *obmf, struct usb_request *req)
{
	struct usb_request *r;

	list_for_each_entry(r, &obmf->in_ready, list) {
		if (r == req)
			return true;
	}
	return false;
}

/*
 * CHANNEL_RESET: the channel's pending request and answer are dropped. The
 * read in flight, or one whose answer came and was not taken yet, ends
 * marked as reset. The request no longer holds the channel. A request not
 * queued yet is taken back.
 * One the UDC already has stays there: the IN endpoint gives its requests
 * back in order, so the host gets it before the answer to its
 * CHANNEL_RESET write, and drops it as a request that came before the
 * reset ended. A reader woken here cannot overtake that answer: its send
 * takes read_spinlock, held from this write to the answer's queueing.
 * In the layout before Errata 1, CHANNEL_ENABLE is as the same write sets
 * it: the reader of the read the reset ended sends it again, up to
 * F_OBMF_RESET_RETRIES times, and a reader waiting on the request sends
 * its own. In Errata 1 (3 Dec 2026) the channel is disabled (below): both fail
 * with -ENODEV, and the memory device ends.
 *
 * An answer the host sends after its reset write, to a request it read
 * before, finds no request (dropped, rx_late) or is taken by a read sent
 * since: the host sends none.
 */
static void f_obmf_ch_reset(struct f_obmf_ch *ch)
{
	struct f_obmf_opts *opts = ch->opts;
	struct f_obmf *obmf = opts->active;

	lockdep_assert_held(&opts->read_spinlock);
	ch->stats.resets++;
	/*
	 * The configuration is reapplied from its persistent values: those
	 * in force, the instance's, which no host write changes. What the
	 * host wrote and did not apply is dropped, and a refused apply's
	 * configuration error with it: the configuration in force is valid.
	 * CHANNEL_ERROR_INDICATOR stays until CLEAR_CHANNEL_ERROR, and
	 * RUNTIME_CONFIG_APPLIED until an interface reset or, in the layout
	 * before Errata 1, the next apply. In Errata 1 (3 Dec 2026) the
	 * configuration has CHANNEL_ENABLED too, and with no persistent value
	 * its default holds: disabled until the next apply with CHANNEL_ENABLE.
	 * The memory device ends with it, whether a read is in flight or not.
	 */
	ch->staged = false;
	ch->rejected = false;
	if (!IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0))
		ch->enabled = false;
	if (ch->rd_armed || (ch->rd_done && ch->rd_answered)) {
		ch->rd_reset = true;
		ch->stats.reset_reads++;
	}
	if (ch->rd_done && ch->rd_answered) {
		ch->rd_answered = false;
		ch->rd_err = -EIO;
		ch->rd_status = 0;
		ch->rd_got = 0;
	}
	f_obmf_rd_end(ch, -EIO);
	if (obmf && ch->rd_req && f_obmf_in_ready_has(obmf, ch->rd_req)) {
		list_del(&ch->rd_req->list);
		f_obmf_in_put(obmf, ch->rd_req);
	}
	ch->rd_req = NULL;
	if (ch->held) {
		ch->held = false;
		wake_up(&ch->queue);
	}
	ch->ch_status |= OBMF_CH_STATUS_RESET_DONE;
}

/* A write of a channel's CHANNEL_CONTROL (OBMF-ICP 1.0.0, 5.15, Table 65) */
static void f_obmf_control(struct f_obmf_ch *ch, u8 val)
{
	lockdep_assert_held(&ch->opts->read_spinlock);
	if ((val ^ ch->ch_control) & OBMF_CH_CONTROL_ENABLE)
		dev_dbg(ch->opts->parent, "obmf: host %s CHANNEL_ENABLE\n",
			val & OBMF_CH_CONTROL_ENABLE ? "set" : "cleared");
	ch->ch_control = val & OBMF_CH_CONTROL_ENABLE;
	/* The refused change is over once its bytes are dropped */
	if (val & OBMF_CH_CONTROL_CLEAR_ERROR)
		ch->ch_status &= ~OBMF_CH_STATUS_ERROR;
	/*
	 * Table 65 sets no order between the bits of one write: an apply is
	 * judged on the bytes written before a reset in it drops them, and in
	 * Errata 1 (3 Dec 2026) takes the CHANNEL_ENABLE of the same write.
	 * The errata's RUNTIME_CONFIG_DISABLE (bit 5) and
	 * MANUF_CONFIG_LOCK_REQUEST have no effect and read 0: the function has
	 * no configuration lock (Issue 7).
	 */
	if (val & OBMF_CH_CONTROL_APPLY)
		f_obmf_apply(ch);
	if (val & OBMF_CH_CONTROL_RESET)
		f_obmf_ch_reset(ch);
	/* Errata 1 (3 Dec 2026): an apply or a reset clears CHANNEL_ENABLE */
	if (!IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0) &&
	    val & (OBMF_CH_CONTROL_APPLY | OBMF_CH_CONTROL_RESET))
		ch->ch_control = 0;
	f_obmf_ch_live(ch);
	f_obmf_update_online(ch);
}

/* A write of @len bytes at @addr lands in the field at @field */
static bool f_obmf_hits(u32 field, size_t size, u32 addr, size_t len)
{
	return addr < field + size && field < addr + len;
}

/* The bytes of a write at @addr that land in the field at @field */
static void f_obmf_stage_field(u8 *stage, u32 field, size_t size, u32 addr,
			       const u8 *data, size_t len)
{
	u32 lo = max(field, addr);
	u32 hi = min_t(u32, field + size, addr + len);

	if (lo < hi)
		memcpy(stage + lo - field, data + lo - addr, hi - lo);
}

/*
 * CHANNEL_NAME and CONFIGURATION_DATA are writable (Table 65), but a
 * write is buffered until APPLY_CONFIGURATION (OBMF-ICP 1.0.0, 5.15,
 * runtime step 2): it goes to the channel's staging copy, and a read
 * still shows the configuration in force.
 */
static void f_obmf_stage(struct f_obmf_ch *ch, u32 addr, const u8 *data,
			 size_t len)
{
	u32 name = ch->hdr + offsetof(struct obmf_ch_prefix, channel_name);
	u32 cfg = ch->hdr + OBMF_CH_HDR_LEN;
	const u8 *img = ch->opts->image;

	lockdep_assert_held(&ch->opts->read_spinlock);
	if (!f_obmf_hits(name, sizeof(ch->stage_name), addr, len) &&
	    !f_obmf_hits(cfg, ch->type->cfg_size, addr, len))
		return;
	if (!ch->staged) {
		memcpy(ch->stage_name, img + name, sizeof(ch->stage_name));
		memcpy(ch->stage_cfg, img + cfg, ch->type->cfg_size);
		ch->staged = true;
	}
	f_obmf_stage_field(ch->stage_name, name, sizeof(ch->stage_name), addr,
			   data, len);
	f_obmf_stage_field(ch->stage_cfg, cfg, ch->type->cfg_size, addr, data,
			   len);
}

/*
 * Errata 1 (3 Dec 2026), Issue 6: OBMF_DEVICE_NAME is read-write, and a
 * write is buffered until CONFIG_CONTROL's APPLY_CONFIGURATION: it goes to
 * the staging copy, and a read still shows the name in force. In the layout
 * before it the name is read only.
 */
static void f_obmf_ch0_stage(struct f_obmf_opts *opts, u32 addr, const u8 *data,
			     size_t len)
{
	u32 name = offsetof(struct obmf_ch0_prefix, device_name);
	size_t size = sizeof(opts->stage_device_name);

	lockdep_assert_held(&opts->read_spinlock);
	if (IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0) ||
	    !f_obmf_hits(name, size, addr, len))
		return;
	if (!opts->ch0_staged) {
		memcpy(opts->stage_device_name, opts->image + name, size);
		opts->ch0_staged = true;
	}
	f_obmf_stage_field(opts->stage_device_name, name, size, addr, data,
			   len);
}

/* Apart so that the KUnit cases can count the reports */
static void f_obmf_say_ch0_rejected(struct f_obmf_opts *opts)
{
	KUNIT_STATIC_STUB_REDIRECT(f_obmf_say_ch0_rejected, opts);
	dev_warn_ratelimited(opts->parent,
			     "obmf: channel 0: configuration change refused\n");
}

/*
 * A write of CONFIG_CONTROL (Errata 1 (3 Dec 2026), Issue 6).
 * APPLY_CONFIGURATION applies the buffered OBMF_DEVICE_NAME by the channels'
 * rule: the name in force, or nothing written, is taken, any other refused, and
 * the bytes written are dropped either way. CONFIGURATION_VALID reports the
 * outcome; a taken apply sets RUNTIME_CONFIG_APPLIED, a refused one leaves it.
 * The function has no configuration lock (MANUF_CONFIG_LOCK_SUPPORTED 0), so
 * the other bits have no effect, and none is kept: each reads 0.
 */
static void f_obmf_ch0_control(struct f_obmf_opts *opts, u8 val)
{
	u32 name = offsetof(struct obmf_ch0_prefix, device_name);
	u8 *st = opts->image + OBMF_CH0_CONFIG_STATUS;
	bool same;

	lockdep_assert_held(&opts->read_spinlock);
	if (!(val & OBMF_CH0_CONTROL_APPLY))
		return;
	same = !opts->ch0_staged ||
	       !memcmp(opts->stage_device_name, opts->image + name,
		       sizeof(opts->stage_device_name));
	opts->ch0_staged = false;
	if (same) {
		*st |= OBMF_CH0_STATUS_CONFIG_VALID |
		       OBMF_CH0_STATUS_RUNTIME_APPLIED;
		return;
	}
	*st &= ~OBMF_CH0_STATUS_CONFIG_VALID;
	f_obmf_say_ch0_rejected(opts);
}

/*
 * A Short Write: the bytes of the buffered fields are taken first
 * (OBMF_DEVICE_NAME in Errata 1 (3 Dec 2026), each channel's CHANNEL_NAME and
 * CONFIGURATION_DATA), then CONFIG_CONTROL and
 * each channel's CHANNEL_CONTROL act, in number order, so that an apply
 * judges every byte the same write carried. A control register acts when
 * the write covers its low byte; in Errata 1 (3 Dec 2026) the bits of its
 * high byte are reserved, and a write of that byte alone changes nothing.
 * MEM_DEV_CONTROL's CLEAR_STATUS has no sticky bit to clear. A write to a
 * read-only register succeeds and changes nothing.
 */
static void f_obmf_regs_write(struct f_obmf_opts *opts, u32 addr,
			      const u8 *data, size_t len)
{
	struct f_obmf_ch *ch;
	u32 reg;

	f_obmf_ch0_stage(opts, addr, data, len);
	for (ch = f_obmf_next(opts, 0); ch; ch = f_obmf_next(opts, ch->number))
		f_obmf_stage(ch, addr, data, len);
	reg = OBMF_CH0_CONFIG_CONTROL;
	if (!IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0) && addr <= reg &&
	    reg - addr < len)
		f_obmf_ch0_control(opts, data[reg - addr]);
	for (ch = f_obmf_next(opts, 0); ch;
	     ch = f_obmf_next(opts, ch->number)) {
		reg = ch->hdr + OBMF_CH_CONTROL;
		if (addr <= reg && reg - addr < len)
			f_obmf_control(ch, data[reg - addr]);
	}
}

/*
 * A Short Read covering a channel's CHANNEL_STATUS clears its RESET_DONE,
 * after the bytes are copied: the bit reads 1 once per reset
 */
static void f_obmf_status_read(struct f_obmf_opts *opts, u32 addr, size_t n)
{
	struct f_obmf_ch *ch;
	u32 at;

	lockdep_assert_held(&opts->read_spinlock);
	for (ch = f_obmf_next(opts, 0); ch;
	     ch = f_obmf_next(opts, ch->number)) {
		at = ch->hdr + OBMF_CH_STATUS;
		if (at < addr || at - addr >= n ||
		    !(ch->ch_status & OBMF_CH_STATUS_RESET_DONE))
			continue;
		ch->ch_status &= ~OBMF_CH_STATUS_RESET_DONE;
		f_obmf_ch_live(ch);
	}
}

/* OBMF-ICP 1.0.0, 5.3: MMIO Short Read and Short Write on channel 0 */
static void f_obmf_ch0(struct f_obmf *obmf, const u8 *p, size_t len)
{
	const struct obmf_mmio_short_write_req *wr;
	const struct obmf_mmio_short_read_req *rd;
	struct f_obmf_opts *opts = obmf->opts;
	size_t size = opts->image_len;
	u8 trans = 0, status;
	u32 addr = 0;
	size_t n;

	opts->stats.ch0_requests++;
	if (!len)
		goto invalid;
	trans = p[0];
	switch (trans & F_OBMF_MMIO_TRANSACTION) {
	case OBMF_MMIO_SHORT_READ:
		if (len != 1 + sizeof(*rd))
			goto invalid;
		rd = (const void *)(p + 1);
		addr = le32_to_cpu(rd->address);
		n = le16_to_cpu(rd->read_length);
		/* Refused unless its answer, head and data, fits a message */
		if (n > obmf->msg_len - OBMF_HDR_LEN - F_OBMF_MMIO_HEAD_LEN) {
			status = OBMF_STATUS_SIZE_UNSUPPORTED;
			goto refused;
		}
		if (!n || addr >= size || n > size - addr)
			goto invalid;
		/* Tables 5 and 9: the head, then the data */
		f_obmf_ch0_reply(obmf, trans, OBMF_STATUS_SUCCESS,
				 opts->image + addr, n);
		f_obmf_status_read(opts, addr, n);
		return;
	case OBMF_MMIO_SHORT_WRITE:
		if (len <= 1 + sizeof(*wr))
			goto invalid;
		wr = (const void *)(p + 1);
		addr = le32_to_cpu(wr->address);
		n = len - 1 - sizeof(*wr);
		if (addr >= size || n > size - addr)
			goto invalid;
		f_obmf_regs_write(opts, addr, wr->data, n);
		/*
		 * Tables 5 and 11: the head alone. Queued before
		 * read_spinlock is dropped, so a reader a CHANNEL_RESET in
		 * this write let go queues its read after it
		 * (f_obmf_ch_reset())
		 */
		f_obmf_ch0_reply(obmf, trans, OBMF_STATUS_SUCCESS, NULL, 0);
		return;
	}
invalid:
	status = OBMF_STATUS_INVALID;
refused:
	/*
	 * The address is 0 when the request is too short to give one, and
	 * the transaction 0 when it gives none
	 */
	dev_dbg_ratelimited(opts->parent,
			    "obmf: channel 0 refused %#x: %zu bytes, at %#x\n",
			    status, len, addr);
	f_obmf_ch0_reply(obmf, trans, status, NULL, 0);
}

/*
 * An answer on a channel the function requests on (OBMF-ICP 1.0.0, 5.12,
 * Table 62): the data on success, else no payload. One request is in
 * flight per channel (Table 1 #15), so the answer is the channel's
 * waiting request's; with none waiting it is late, and it ends a hold. A
 * longer answer within the channel's payload is taken for forward
 * compatibility: the bytes asked for are used, the rest ignored.
 */
static void f_obmf_ch_answer(struct f_obmf_ch *ch, u8 status, const u8 *data,
			     size_t len)
{
	struct f_obmf_opts *opts = ch->opts;

	lockdep_assert_held(&opts->read_spinlock);
	if (!ch->rd_armed) {
		ch->stats.rx_late++;
		if (ch->held) {
			ch->held = false;
			wake_up(&ch->queue);
		}
		return;
	}
	ch->stats.rx_answers++;
	ch->rd_answered = true;
	ch->rd_status = status;
	ch->rd_got = len;
	if (status == OBMF_STATUS_SUCCESS && len >= ch->rd_len &&
	    len <= ch->type->payload(ch) - OBMF_HDR_LEN) {
		if (len > ch->rd_len)
			dev_dbg_ratelimited(opts->parent,
					    "obmf: %zu-byte answer, %zu used\n",
					    len, ch->rd_len);
		memcpy(ch->rd_buf, data, ch->rd_len);
		f_obmf_rd_end(ch, 0);
	} else if (status == OBMF_STATUS_BUSY && !len) {
		/* The host has no image yet */
		f_obmf_rd_end(ch, -EBUSY);
	} else {
		if (status == OBMF_STATUS_SUCCESS || len)
			opts->stats.rx_malformed++;
		else
			ch->stats.status_errors++;
		f_obmf_rd_end(ch, -EIO);
	}
}

/* Apart so that the KUnit cases can count the reports */
static void f_obmf_say_unasked(struct f_obmf_opts *opts, u8 channel)
{
	KUNIT_STATIC_STUB_REDIRECT(f_obmf_say_unasked, opts, channel);
	dev_warn_ratelimited(opts->parent,
			     "obmf: channel %u: answer dropped, no request\n",
			     channel);
}

static void f_obmf_say_no_channel(struct f_obmf_opts *opts, u8 channel)
{
	KUNIT_STATIC_STUB_REDIRECT(f_obmf_say_no_channel, opts, channel);
	dev_warn_ratelimited(opts->parent,
			     "obmf: channel %u: no such channel\n", channel);
}

/* An answer on a channel that sends no request: a host and device mismatch */
static void f_obmf_unasked(struct f_obmf_opts *opts, u8 channel)
{
	opts->stats.rx_malformed++;
	f_obmf_say_unasked(opts, channel);
}

/* OBMF-ICP 1.0.0, 5.1, Table 4: 0x05, a request for a channel not there */
static void f_obmf_no_channel(struct f_obmf *obmf, u8 channel)
{
	struct f_obmf_opts *opts = obmf->opts;

	opts->stats.rx_no_channel++;
	f_obmf_say_no_channel(opts, channel);
	f_obmf_reply(obmf, channel, OBMF_STATUS_UNKNOWN_CHANNEL, NULL, 0);
}

/*
 * One message from the host, to the channel its header names. Return:
 * -EAGAIN when it needs an answer and no IN request is free; the caller
 * keeps it and calls again once one is.
 */
static int f_obmf_rx(struct f_obmf *obmf, const u8 *buf, size_t len)
{
	const struct obmf_hdr *h = (const void *)buf;
	struct f_obmf_opts *opts = obmf->opts;
	struct f_obmf_ch *ch;

	lockdep_assert_held(&opts->read_spinlock);
	/* OBMF-ICP over USB 1.0, 6.1: one message per transfer */
	if (len < OBMF_HDR_LEN || le16_to_cpu(h->size) != len - OBMF_HDR_LEN) {
		opts->stats.rx_malformed++;
		return 0;
	}
	ch = f_obmf_ch_get(opts, h->channel);
	if (h->status & OBMF_HDR_RQRESP) {
		if (ch && ch->type->requests)
			f_obmf_ch_answer(ch, h->status & OBMF_HDR_STATUS,
					 buf + OBMF_HDR_LEN,
					 len - OBMF_HDR_LEN);
		else
			f_obmf_unasked(opts, h->channel);
		return 0;
	}
	if (list_empty(&obmf->in_free))
		return -EAGAIN;
	if (!h->channel)
		f_obmf_ch0(obmf, buf + OBMF_HDR_LEN, len - OBMF_HDR_LEN);
	else if (ch)
		ch->type->rx_request(obmf, ch, buf + OBMF_HDR_LEN,
				     len - OBMF_HDR_LEN);
	else
		f_obmf_no_channel(obmf, h->channel);
	return 0;
}

/* The setting count OUT request @req was last queued under */
static unsigned int *f_obmf_out_stamp(struct f_obmf *obmf,
				      struct usb_request *req)
{
	unsigned int i;

	for (i = 0; i < F_OBMF_OUT_REQS; i++) {
		if (obmf->out_req[i] == req)
			return &obmf->out_stamp[i];
	}
	WARN_ON_ONCE(1);
	return &obmf->out_stamp[0];
}

/*
 * Queues an OUT request, stamped with the setting count; one the UDC
 * refuses waits on @out_free, and while the interface is selected the
 * retry is armed (one already pending is left as it is)
 */
static int f_obmf_out_queue(struct f_obmf *obmf, struct usb_request *req)
{
	struct f_obmf_opts *opts = obmf->opts;
	int ret;

	lockdep_assert_held(&opts->read_spinlock);
	req->length = obmf->out_len;
	*f_obmf_out_stamp(obmf, req) = opts->setting;
	ret = f_obmf_ep_queue(obmf->out_ep, req);
	if (!ret)
		return 0;
	list_add_tail(&req->list, &obmf->out_free);
	if (opts->active == obmf)
		queue_delayed_work(system_freezable_wq, &obmf->out_retry,
				   msecs_to_jiffies(obmf->retry_ms));
	return ret;
}

/* An OUT request back from its completion or from @out_held */
static void f_obmf_out_again(struct f_obmf *obmf, struct usb_request *req)
{
	int ret = f_obmf_out_queue(obmf, req);

	if (ret && ret != -ESHUTDOWN)
		obmf->opts->stats.tx_errors++;
}

/*
 * The OUT requests the UDC refused are queued again, once, while the
 * function's interface is selected: from each send and each completion,
 * except an OUT one cancelled under the current setting and a cancelled
 * IN one, so that a refusal does not shrink the pool until the interface
 * is next selected
 */
static void f_obmf_out_refill(struct f_obmf *obmf)
{
	struct f_obmf_opts *opts = obmf->opts;
	struct usb_request *req, *n;
	LIST_HEAD(todo);

	lockdep_assert_held(&opts->read_spinlock);
	if (opts->active != obmf)
		return;
	list_splice_init(&obmf->out_free, &todo);
	list_for_each_entry_safe(req, n, &todo, list) {
		list_del(&req->list);
		if (f_obmf_out_queue(obmf, req))
			opts->stats.rx_requeue_fail++;
		else
			opts->stats.rx_requeue++;
	}
	/* Healed, here or before: the next refusal backs off from the start */
	if (list_empty(&obmf->out_free))
		obmf->retry_ms = F_OBMF_RETRY_MS;
}

/* Apart so that the KUnit cases can count the reports */
static void f_obmf_say_retry(struct f_obmf *obmf)
{
	KUNIT_STATIC_STUB_REDIRECT(f_obmf_say_retry, obmf);
	dev_warn(obmf->opts->parent,
		 "obmf: OUT requests refused by the UDC, retrying\n");
}

/*
 * The retry of refused OUT requests, for when no completion or send comes:
 * both refused with nothing on the wire, and the host needs OUT to bring a
 * channel online. Each run that finds one refused doubles the delay up to
 * F_OBMF_RETRY_SAY_MS, reports once per binding if the UDC still refuses
 * then, and keeps doubling up to F_OBMF_RETRY_MAX_MS: it never stops while
 * the interface is selected, as nothing else would bring OUT back.
 */
static void f_obmf_out_retry(struct work_struct *work)
{
	struct f_obmf *obmf =
		container_of(to_delayed_work(work), struct f_obmf, out_retry);
	struct f_obmf_opts *opts = obmf->opts;
	bool say;

	scoped_guard(spinlock_irqsave, &opts->read_spinlock) {
		if (opts->active != obmf || list_empty(&obmf->out_free))
			return;
		if (obmf->retry_ms < F_OBMF_RETRY_SAY_MS)
			obmf->retry_ms = min_t(unsigned int, 2 * obmf->retry_ms,
					       F_OBMF_RETRY_SAY_MS);
		else
			obmf->retry_ms = min_t(unsigned int, 2 * obmf->retry_ms,
					       F_OBMF_RETRY_MAX_MS);
		f_obmf_out_refill(obmf);
		if (list_empty(&obmf->out_free))
			return;
		say = obmf->retry_ms >= F_OBMF_RETRY_SAY_MS &&
		      !obmf->retry_said;
		obmf->retry_said |= say;
	}
	if (say)
		f_obmf_say_retry(obmf);
}

/* Apart so that the KUnit cases can count them */
static void f_obmf_retry_on(struct f_obmf *obmf)
{
	KUNIT_STATIC_STUB_REDIRECT(f_obmf_retry_on, obmf);
	enable_delayed_work(&obmf->out_retry);
}

static void f_obmf_retry_off(struct f_obmf *obmf)
{
	KUNIT_STATIC_STUB_REDIRECT(f_obmf_retry_off, obmf);
	disable_delayed_work_sync(&obmf->out_retry);
}

/* Apart so that the KUnit cases can count the reports */
static void f_obmf_say_parked(struct f_obmf *obmf)
{
	KUNIT_STATIC_STUB_REDIRECT(f_obmf_say_parked, obmf);
	dev_warn_ratelimited(obmf->opts->parent,
			     "obmf: no IN request free, host requests wait\n");
}

/*
 * A host request waits for an IN request for its answer: the host has not
 * read the answers before. The first one to wait after none did is
 * reported; f_obmf_in_complete() answers them once the host reads.
 */
static void f_obmf_park(struct f_obmf *obmf, struct usb_request *req)
{
	struct f_obmf_opts *opts = obmf->opts;
	bool first = list_empty(&obmf->out_held);

	lockdep_assert_held(&opts->read_spinlock);
	list_add_tail(&req->list, &obmf->out_held);
	opts->stats.rx_parked++;
	if (first)
		f_obmf_say_parked(obmf);
}

/*
 * The UDC cancelled the transfer (-ECONNRESET), or shut down (-ESHUTDOWN)
 * or reset (-ECONNABORTED) the endpoint; some UDCs also end a transfer
 * that met a bus or DMA error with -ECONNRESET or -ECONNABORTED
 */
static bool f_obmf_cancelled(int status)
{
	return status == -ECONNRESET || status == -ESHUTDOWN ||
	       status == -ECONNABORTED;
}

/*
 * A request given back while the function is not the selected one waits
 * on @out_free for the next selection of the interface. One queued before
 * the current setting holds data of an interface that was reset since, if
 * any: it is dropped unread, and the request queued again, whatever its
 * status, as the selection left it to do.
 *
 * One queued under the current setting and cancelled waits on
 * @out_cancelled for the next selection, and its completion queues
 * nothing: a UDC may empty an endpoint by giving back its requests one at
 * a time until none is left, still taking new ones meanwhile (aspeed-vhub
 * does at a pull-down, before it disables the device), so a request
 * queued from such a completion would come back at once, and the UDC
 * would never stop. Other OUT requests may still be queued while it
 * empties the endpoint: a stale one here, a held one once an IN request
 * is free for its answer, a refused one from the retry, a send or another
 * completion. Each one the UDC takes comes back once more, and if it is
 * cancelled, or the interface is no longer selected, that completion
 * queues nothing. A cancel on a link that stays up parks the request the
 * same way, until the host selects the interface again.
 */
static void f_obmf_out_complete(struct usb_ep *ep, struct usb_request *req)
{
	struct f_obmf *obmf = req->context;
	struct f_obmf_opts *opts = obmf->opts;
	bool stale;

	guard(spinlock_irqsave)(&opts->read_spinlock);
	if (opts->active != obmf) {
		list_add_tail(&req->list, &obmf->out_free);
		return;
	}
	stale = *f_obmf_out_stamp(obmf, req) != opts->setting;
	if (!stale && f_obmf_cancelled(req->status)) {
		list_add_tail(&req->list, &obmf->out_cancelled);
		return;
	}
	f_obmf_out_refill(obmf);
	if (stale) {
		if (!req->status)
			opts->stats.rx_stale++;
		f_obmf_out_again(obmf, req);
		return;
	}
	switch (req->status) {
	case 0:
		if (f_obmf_rx(obmf, req->buf, req->actual) == -EAGAIN)
			f_obmf_park(obmf, req);
		else
			f_obmf_out_again(obmf, req);
		break;
	default:
		/* OBMF-ICP over USB 1.0, 8.1: a broken transfer is discarded */
		opts->stats.rx_malformed++;
		f_obmf_out_again(obmf, req);
	}
	f_obmf_in_kick(obmf);
}

static void f_obmf_in_complete(struct usb_ep *ep, struct usb_request *req)
{
	struct f_obmf *obmf = req->context;
	struct f_obmf_opts *opts = obmf->opts;
	const struct obmf_hdr *h = req->buf;
	struct usb_request *out;
	struct f_obmf_ch *ch;

	guard(spinlock_irqsave)(&opts->read_spinlock);
	ch = f_obmf_is_read(req) ? f_obmf_ch_get(opts, h->channel) : NULL;
	f_obmf_in_put(obmf, req);
	/*
	 * A bulk transfer that ends in an error, or one the UDC cancelled,
	 * did not finish
	 */
	if (req->status && req->status != -ESHUTDOWN) {
		if (req->status == -ECONNRESET)
			opts->stats.tx_cancels++;
		else
			opts->stats.tx_errors++;
		if (ch)
			f_obmf_rd_unsent(ch, req, -ECOMM);
	}
	if (ch && ch->rd_req == req)
		ch->rd_req = NULL;
	/*
	 * A cancelled transfer refills nothing: the refused OUT requests are
	 * left to the retry, which runs while the interface stays selected.
	 * The held messages are still handled below while an IN request is
	 * free for the answer, and their OUT requests queued again; the IN
	 * messages ready are sent
	 */
	if (!f_obmf_cancelled(req->status))
		f_obmf_out_refill(obmf);
	/* A message held for want of an IN request is answered now */
	while (opts->active == obmf) {
		out = list_first_entry_or_null(&obmf->out_held,
					       struct usb_request, list);
		if (!out || f_obmf_rx(obmf, out->buf, out->actual) == -EAGAIN)
			break;
		list_del(&out->list);
		f_obmf_out_again(obmf, out);
	}
	f_obmf_in_kick(obmf);
}

/*
 * OBMF-ICP 1.0.0, 5.15 (p60), item 6: "On every OBMF/interface reset,
 * runtime overrides are discarded". The reset ends every hold: the host
 * answers nothing it read before.
 */
static void f_obmf_reset(struct f_obmf_opts *opts)
{
	struct f_obmf_ch *ch;

	lockdep_assert_held(&opts->read_spinlock);
	for (ch = f_obmf_next(opts, 0); ch;
	     ch = f_obmf_next(opts, ch->number)) {
		ch->ch_control = 0;
		ch->ch_status = 0;
		if (!IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0))
			ch->enabled = false;
		ch->staged = false;
		ch->applied = false;
		ch->rejected = false;
		f_obmf_ch_live(ch);
		f_obmf_update_online(ch);
		ch->held = false;
		ch->rd_req = NULL;
	}
	opts->ch0_staged = false;
	if (!opts->image)
		return;
	opts->image[OBMF_CH0_CONFIG_STATUS] &= ~F_OBMF_RUNTIME_CONFIG_APPLIED;
	/* Errata 1 (3 Dec 2026): the name in force is valid again */
	if (!IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0))
		opts->image[OBMF_CH0_CONFIG_STATUS] |=
			OBMF_CH0_STATUS_CONFIG_VALID;
}

/* The function's interface no longer selected: a new setting count */
static void f_obmf_deselect(struct f_obmf *obmf)
{
	struct f_obmf_opts *opts = obmf->opts;

	lockdep_assert_held(&opts->queue_lock);
	guard(spinlock)(&opts->read_spinlock);
	/* Not synced: a run started finds the interface deselected */
	cancel_delayed_work(&obmf->out_retry);
	if (opts->active != obmf)
		return;
	dev_dbg(opts->parent, "obmf: interface down\n");
	opts->active = NULL;
	opts->setting++;
	f_obmf_reset(opts);
}

static void f_obmf_down(struct f_obmf *obmf)
{
	lockdep_assert_held(&obmf->opts->queue_lock);
	f_obmf_deselect(obmf);
	/* Completes the queued requests with -ESHUTDOWN */
	usb_ep_disable(obmf->in_ep);
	usb_ep_disable(obmf->out_ep);
}

static void f_obmf_disable(struct usb_function *f)
{
	struct f_obmf *obmf = func_to_obmf(f);

	guard(spinlock_irqsave)(&obmf->opts->queue_lock);
	f_obmf_down(obmf);
}

/* Both endpoints set for the gadget's speed and enabled, or neither enabled */
static int f_obmf_ep_up(struct f_obmf *obmf)
{
	struct usb_function *f = &obmf->func;
	struct usb_gadget *gadget = f->config->cdev->gadget;
	int ret;

	ret = config_ep_by_speed(gadget, f, obmf->in_ep);
	if (ret)
		return ret;
	ret = config_ep_by_speed(gadget, f, obmf->out_ep);
	if (ret)
		return ret;
	ret = usb_ep_enable(obmf->in_ep);
	if (ret)
		return ret;
	ret = usb_ep_enable(obmf->out_ep);
	if (ret)
		usb_ep_disable(obmf->in_ep);
	return ret;
}

/*
 * The interface stays down until it is selected again. The host sees a
 * failed SET_CONFIGURATION fail; a device may stall SET_INTERFACE on an
 * interface with one setting (USB 2.0, 9.4.10), so a host can take that
 * stall for success. Apart so that the KUnit cases can count the reports.
 */
static void f_obmf_say_set_alt(struct f_obmf *obmf, int err)
{
	KUNIT_STATIC_STUB_REDIRECT(f_obmf_say_set_alt, obmf, err);
	dev_err_ratelimited(obmf->opts->parent,
			    "obmf: interface down, endpoints not enabled: %d\n",
			    err);
}

/*
 * The queue lock is held from the disable to the end, so that no sender
 * queues a message built before the reset. After the enable, both
 * endpoints are flushed: on a UDC whose flush empties its FIFO, data left
 * there by the setting before is dropped; on a UDC without a flush
 * operation the call does nothing. Then the OUT requests are queued,
 * stamped with the new setting count.
 */
static int f_obmf_set_alt(struct usb_function *f, unsigned int intf,
			  unsigned int alt)
{
	struct f_obmf *obmf = func_to_obmf(f);
	struct f_obmf_opts *opts = obmf->opts;
	struct usb_request *req, *n;
	LIST_HEAD(todo);
	int ret;

	if (alt)
		return -EINVAL;
	guard(spinlock_irqsave)(&opts->queue_lock);
	f_obmf_down(obmf);
	ret = f_obmf_ep_up(obmf);
	if (ret) {
		scoped_guard(spinlock, &opts->read_spinlock)
			opts->stats.set_alt_errors++;
		f_obmf_say_set_alt(obmf, ret);
		return ret;
	}
	obmf->out_len = usb_ep_align(obmf->out_ep, obmf->msg_len + 1);
	/*
	 * Before read_spinlock and the selection: a UDC may give a request
	 * back from its flush, and the completion takes read_spinlock and
	 * finds the interface not selected
	 */
	usb_ep_fifo_flush(obmf->in_ep);
	usb_ep_fifo_flush(obmf->out_ep);

	/*
	 * The IN requests stay on their lists: disabling the endpoint gave
	 * the queued ones back, one a UDC kept goes back to its list when it
	 * completes, and a sender may still hold one. Of the OUT requests,
	 * those on @out_free, @out_held and @out_cancelled are queued: one
	 * whose completion has not run yet queues itself, so none is queued
	 * twice.
	 */
	guard(spinlock)(&opts->read_spinlock);
	/* Before the queue calls, so that a refusal among them arms it anew */
	cancel_delayed_work(&obmf->out_retry);
	obmf->retry_ms = F_OBMF_RETRY_MS;
	f_obmf_in_drop_ready(obmf);
	list_splice_tail_init(&obmf->out_held, &obmf->out_free);
	list_splice_tail_init(&obmf->out_cancelled, &obmf->out_free);
	dev_dbg(opts->parent, "obmf: interface up, messages up to %zu bytes\n",
		obmf->msg_len);
	opts->active = obmf;
	opts->setting++;
	f_obmf_reset(opts);
	list_splice_init(&obmf->out_free, &todo);
	list_for_each_entry_safe(req, n, &todo, list) {
		list_del(&req->list);
		f_obmf_out_again(obmf, req);
	}
	return 0;
}

static void f_obmf_free_req(struct usb_ep *ep, struct usb_request *req)
{
	if (!req)
		return;
	kfree(req->buf);
	usb_ep_free_request(ep, req);
}

static void f_obmf_free_reqs(struct f_obmf *obmf)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(obmf->in_req); i++) {
		f_obmf_free_req(obmf->in_ep, obmf->in_req[i]);
		obmf->in_req[i] = NULL;
	}
	for (i = 0; i < F_OBMF_OUT_REQS; i++) {
		f_obmf_free_req(obmf->out_ep, obmf->out_req[i]);
		obmf->out_req[i] = NULL;
	}
	INIT_LIST_HEAD(&obmf->in_free);
	INIT_LIST_HEAD(&obmf->rd_free);
	INIT_LIST_HEAD(&obmf->in_ready);
	INIT_LIST_HEAD(&obmf->out_held);
	INIT_LIST_HEAD(&obmf->out_free);
	INIT_LIST_HEAD(&obmf->out_cancelled);
}

static struct usb_request *
f_obmf_alloc_req(struct f_obmf *obmf, struct usb_ep *ep, size_t len,
		 void (*complete)(struct usb_ep *ep, struct usb_request *req))
{
	struct usb_request *req;

	req = usb_ep_alloc_request(ep, GFP_KERNEL);
	if (!req)
		return NULL;
	req->buf = kmalloc(len, GFP_KERNEL);
	if (!req->buf) {
		usb_ep_free_request(ep, req);
		return NULL;
	}
	req->complete = complete;
	req->context = obmf;
	return req;
}

/*
 * The IN requests: F_OBMF_IN_REQS for answers and one for each channel the
 * function requests on (OBMF-ICP 1.0.0, Table 1 #15: one request in flight
 * per channel), so that answers the host leaves unread do not stop a
 * request. The OUT buffers: a message and one byte more, up to any bulk
 * packet size.
 */
static int f_obmf_alloc_reqs(struct f_obmf *obmf)
{
	size_t len = obmf->msg_len, out_len = round_up(len + 1, SZ_1K);
	struct f_obmf_opts *opts = obmf->opts;
	unsigned int i, n = F_OBMF_IN_REQS;
	const struct f_obmf_ch *ch;

	scoped_guard(mutex, &opts->lock) {
		list_for_each_entry(ch, &opts->channels, list)
			n += ch->type->requests;
	}
	for (i = 0; i < n; i++) {
		obmf->in_req[i] = f_obmf_alloc_req(obmf, obmf->in_ep, len,
						   f_obmf_in_complete);
		if (!obmf->in_req[i])
			return -ENOMEM;
		f_obmf_in_put(obmf, obmf->in_req[i]);
	}
	for (i = 0; i < F_OBMF_OUT_REQS; i++) {
		obmf->out_req[i] = f_obmf_alloc_req(obmf, obmf->out_ep, out_len,
						    f_obmf_out_complete);
		if (!obmf->out_req[i])
			return -ENOMEM;
		list_add_tail(&obmf->out_req[i]->list, &obmf->out_free);
	}
	return 0;
}

static bool f_obmf_rd_settled(struct f_obmf_ch *ch)
{
	guard(spinlock_irqsave)(&ch->opts->read_spinlock);
	return ch->rd_done;
}

/* The hold ended, or the channel went offline since its count was @gen */
static bool f_obmf_unheld(struct f_obmf_ch *ch, unsigned int gen)
{
	guard(spinlock_irqsave)(&ch->opts->read_spinlock);
	return !ch->held || ch->gen != gen;
}

/*
 * Sends the request, armed first, as the answer may follow at once. A
 * device added for the count @gen sends nothing once the count moved.
 */
static int f_obmf_ch_send(struct f_obmf_ch *ch, unsigned int gen,
			  const void *msg, size_t len, void *buf, size_t n)
{
	struct f_obmf_opts *opts = ch->opts;
	struct f_obmf *obmf;
	int ret;

	guard(spinlock_irqsave)(&opts->read_spinlock);
	if (!ch->online || ch->gen != gen)
		return -ENODEV;
	if (ch->held)
		return -EBUSY;
	obmf = opts->active;
	ch->rd_buf = buf;
	ch->rd_len = n;
	ch->rd_done = false;
	ch->rd_answered = false;
	ch->rd_reset = false;
	ch->rd_status = 0;
	ch->rd_got = 0;
	ch->rd_armed = true;
	ret = f_obmf_send(obmf, ch->number, 0, msg, len);
	if (ret) {
		ch->rd_armed = false;
		return ret;
	}
	ch->rd_req = list_last_entry(&obmf->in_ready, struct usb_request, list);
	f_obmf_out_refill(obmf);
	f_obmf_in_kick(obmf);
	return 0;
}

/*
 * A refused answer: its status and data size. This and the f_obmf_say_*()
 * reports are apart so that the KUnit cases can count them.
 */
static void f_obmf_rd_warn(struct f_obmf_ch *ch, u32 addr)
{
	struct device *dev = ch->opts->parent;

	KUNIT_STATIC_STUB_REDIRECT(f_obmf_rd_warn, ch, addr);
	dev_warn_ratelimited(dev, "obmf: read at %#x: status %#x, %zu bytes\n",
			     addr, ch->rd_status, ch->rd_got);
}

static void f_obmf_say_held(struct f_obmf_ch *ch, u32 addr)
{
	KUNIT_STATIC_STUB_REDIRECT(f_obmf_say_held, ch, addr);
	dev_warn(ch->opts->parent,
		 "obmf: read at %#x: held, an answer is owed\n", addr);
}

static void f_obmf_say_reset(struct f_obmf_ch *ch, u32 addr)
{
	KUNIT_STATIC_STUB_REDIRECT(f_obmf_say_reset, ch, addr);
	dev_warn_ratelimited(ch->opts->parent,
			     "obmf: read at %#x: reset, failed\n", addr);
}

static void f_obmf_say_timeout(struct f_obmf_ch *ch, u32 addr)
{
	KUNIT_STATIC_STUB_REDIRECT(f_obmf_say_timeout, ch, addr);
	dev_warn_ratelimited(ch->opts->parent, "obmf: read at %#x: no answer\n",
			     addr);
}

/* A read not sent; apart so that the KUnit cases can count the reports */
static void f_obmf_say_unsent(struct f_obmf_ch *ch, u32 addr, int err)
{
	KUNIT_STATIC_STUB_REDIRECT(f_obmf_say_unsent, ch, addr, err);
	dev_warn_ratelimited(ch->opts->parent,
			     "obmf: read at %#x: not sent: %d\n", addr, err);
}

/*
 * A read the UDC refused, or whose transfer ended in an error or was
 * cancelled; apart so that the KUnit cases can count the reports
 */
static void f_obmf_say_lost(struct f_obmf_ch *ch, u32 addr)
{
	KUNIT_STATIC_STUB_REDIRECT(f_obmf_say_lost, ch, addr);
	dev_warn_ratelimited(ch->opts->parent,
			     "obmf: read at %#x: transfer failed\n", addr);
}

/*
 * One request on the channel for a device added at the count @gen, @n bytes
 * of its answer's data to @buf; @addr names it in the log. OBMF-ICP 1.0.0
 * allows one outstanding request per channel (Table 1 #15) and sets no
 * timeout (6.6): a request whose reader stops waiting (a timeout, a kill,
 * the channel disabled) stays outstanding and holds the channel, until
 * its answer, CHANNEL_RESET, the UDC refusing the request or ending its
 * transfer in an error or a cancel, or an interface reset or disable
 * (f_obmf_hold()). A read on a held channel waits up to one
 * timeout for the hold to end and is then sent with a timeout of its own,
 * or fails with -EBUSY and nothing sent; the channel going offline ends
 * the wait with -ENODEV. A read CHANNEL_RESET failed returns -EAGAIN.
 */
static int f_obmf_ch_request(struct f_obmf_ch *ch, unsigned int gen, u32 addr,
			     const void *msg, size_t len, void *buf, size_t n)
{
	unsigned long tmo = msecs_to_jiffies(OBMF_DEFAULT_TIMEOUT_MS);
	struct f_obmf_opts *opts = ch->opts;
	struct device *dev = opts->parent;
	bool said;
	long left;
	int ret;

	lockdep_assert_held(&ch->rd_lock);
	if (wait_event_killable_timeout(ch->queue, f_obmf_unheld(ch, gen),
					tmo) < 0)
		return -EINTR;

	ret = f_obmf_ch_send(ch, gen, msg, len, buf, n);
	if (ret == -ENODEV)
		return ret;
	if (ret == -EBUSY) {
		scoped_guard(spinlock_irqsave, &opts->read_spinlock) {
			ch->stats.held_reads++;
			said = ch->held_said;
			ch->held_said = true;
		}
		if (!said)
			f_obmf_say_held(ch, addr);
		return ret;
	}
	if (ret) {
		scoped_guard(spinlock_irqsave, &opts->read_spinlock)
			ch->stats.unsent_reads++;
		f_obmf_say_unsent(ch, addr, ret);
		return -EIO;
	}

	left = wait_event_killable_timeout(ch->queue, f_obmf_rd_settled(ch),
					   tmo);
	guard(spinlock_irqsave)(&opts->read_spinlock);
	/*
	 * From here the reader has the result, if one came: a later
	 * CHANNEL_RESET must not count this read or fail it
	 */
	ch->rd_answered = false;
	if (ch->rd_done && ch->rd_err == -ECOMM) {
		f_obmf_say_lost(ch, addr);
		return -EIO;
	}
	/* The caller sends it again or fails it */
	if (ch->rd_done && ch->rd_reset)
		return -EAGAIN;
	if (ch->rd_done) {
		/* Table 60 0x41: the caller tries a smaller read */
		if (ch->rd_err == -EIO && n > F_OBMF_READ_SIZE_MIN &&
		    ch->rd_status == OBMF_STATUS_MEMDEV_SIZE_UNSUPPORTED &&
		    !ch->rd_got)
			return -EMSGSIZE;
		if (ch->rd_err == -EBUSY)
			dev_dbg(dev, "obmf: read at %#x: not ready\n", addr);
		else if (ch->rd_err == -EIO)
			f_obmf_rd_warn(ch, addr);
		return ch->rd_err;
	}
	ch->rd_armed = false;
	f_obmf_hold(ch);
	if (left < 0)
		return -EINTR;
	ch->stats.timeouts++;
	f_obmf_say_timeout(ch, addr);
	return -ETIMEDOUT;
}

static void f_obmf_say_cut(struct f_obmf_ch *ch, size_t n, size_t size)
{
	KUNIT_STATIC_STUB_REDIRECT(f_obmf_say_cut, ch, n, size);
	dev_warn_ratelimited(ch->opts->parent,
			     "obmf: %zu-byte read refused, reading %zu bytes\n",
			     n, size);
}

/*
 * A read of @n bytes answered 0x41, "Unsupported transaction size" (OBMF-ICP
 * 1.0.0, 5.12, Table 60). Nothing in the register space gives the host's
 * read limit, so the following reads are half the size, until the channel
 * next goes online. They stop at F_OBMF_READ_SIZE_MIN, the smallest
 * MAX_READ_SIZE the function offers: the specification's 64-byte minimum
 * binds only channel 0 and MMIO Short transactions (3.2, 5.15), not this
 * channel.
 */
static void f_obmf_read_smaller(struct f_obmf_ch *ch, size_t n)
{
	size_t size = max_t(size_t, n / 2, F_OBMF_READ_SIZE_MIN);

	scoped_guard(spinlock_irqsave, &ch->opts->read_spinlock) {
		ch->rd_size = min(ch->rd_size, size);
		ch->stats.size_cuts++;
	}
	f_obmf_say_cut(ch, n, size);
}

/**
 * struct f_obmf_aux - the memory device the function adds while online
 * @md: the memory device
 * @ch: its channel, which deletes @md before it can be freed
 * @gen: the channel's count of online changes when @md was added
 * @number: the channel's number, for as long as @md is held
 */
struct f_obmf_aux {
	struct f_obmf_memdev md;
	struct f_obmf_ch *ch;
	unsigned int gen;
	u8 number;
};

/*
 * One Memory Read on the wire (OBMF-ICP 1.0.0, 5.12, Table 61), for the
 * device added at the count @gen
 */
static int f_obmf_memdev_chunk(struct f_obmf_ch *ch, unsigned int gen, u32 addr,
			       void *buf, size_t n)
{
	u8 p[1 + sizeof(struct obmf_memdev_req)] = { OBMF_MEMDEV_READ };
	struct obmf_memdev_req *req = (void *)(p + 1);
	int ret;

	req->address = cpu_to_le32(addr);
	req->data_size = cpu_to_le16(n);
	if (mutex_lock_killable(&ch->rd_lock))
		return -EINTR;
	ret = f_obmf_ch_request(ch, gen, addr, p, sizeof(p), buf, n);
	mutex_unlock(&ch->rd_lock);
	return ret;
}

/**
 * f_obmf_memdev_read() - read the memory device from the host
 * @md: the memory device
 * @offset: where to start
 * @buf: where the data goes
 * @len: how many bytes
 *
 * Reads of at most MAX_READ_SIZE, one on the wire at a time, or less once
 * the host refused one for its size. In the layout before Errata 1, each
 * Memory Read a CHANNEL_RESET of the host dropped is sent again, up to
 * F_OBMF_RESET_RETRIES times; in Errata 1 (3 Dec 2026) the reset disables the
 * channel. May sleep; called only by the driver bound to @md, between its
 * probe and the end of its remove.
 *
 * Return: 0 with @len bytes in @buf, else -EINVAL past DEVICE_SIZE,
 * -ENODEV once the host has disabled the channel (in Errata 1 (3 Dec 2026)
 * also by a CHANNEL_RESET) or the UDC has disconnected, -EBUSY while the host
 * has no image or still owes the answer to a read that failed, -ETIMEDOUT
 * without an answer, -EINTR when killed, or -EIO for any other failure,
 * one Memory Read every try of which a reset dropped among them (the
 * layout before Errata 1).
 */
int f_obmf_memdev_read(struct f_obmf_memdev *md, u32 offset, void *buf,
		       size_t len)
{
	struct f_obmf_aux *aux = container_of(md, struct f_obmf_aux, md);
	struct f_obmf_ch *ch = aux->ch;
	unsigned int resets = 0;
	size_t n;
	int ret;

	if (offset > md->size || len > md->size - offset)
		return -EINVAL;
	for (; len; offset += n, buf += n, len -= n) {
		scoped_guard(spinlock_irqsave, &ch->opts->read_spinlock)
			n = min_t(size_t, len, ch->rd_size);
		ret = f_obmf_memdev_chunk(ch, aux->gen, offset, buf, n);
		if (ret == -EMSGSIZE) {
			f_obmf_read_smaller(ch, n);
			/* The same offset again */
			n = 0;
			continue;
		}
		/*
		 * The host reset the channel, which dropped the read: the
		 * same read again, of the same device, while the channel stays
		 * on. A new image, or a reset that takes the channel off,
		 * ends the device: the read sent again then fails -ENODEV,
		 * so a read never mixes two images.
		 */
		if (ret == -EAGAIN && resets++ < F_OBMF_RESET_RETRIES) {
			dev_dbg(ch->opts->parent,
				"obmf: read at %#x: reset, sent again\n",
				offset);
			n = 0;
			continue;
		}
		if (ret == -EAGAIN) {
			f_obmf_say_reset(ch, offset);
			return -EIO;
		}
		if (ret)
			return ret;
		resets = 0;
	}
	return 0;
}
EXPORT_SYMBOL_NS_GPL(f_obmf_memdev_read, "OBMF");

/* Apart so that the KUnit cases can make it fail */
static int f_obmf_aux_dev_add(struct auxiliary_device *adev)
{
	KUNIT_STATIC_STUB_REDIRECT(f_obmf_aux_dev_add, adev);
	return auxiliary_device_add(adev);
}

/* The auxiliary devices' ids, each freed when its device is */
static DEFINE_IDA(f_obmf_ida);

static void f_obmf_aux_release(struct device *dev)
{
	struct auxiliary_device *adev = to_auxiliary_dev(dev);

	ida_free(&f_obmf_ida, adev->id);
	kfree(container_of(adev, struct f_obmf_aux, md.adev));
}

static struct f_obmf_aux *to_f_obmf_aux(struct device *dev)
{
	return container_of(to_auxiliary_dev(dev), struct f_obmf_aux, md.adev);
}

/* CHANNEL_NAME and CHANNEL_NUMBER, as the host's channel devices show them */
static ssize_t name_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	return sysfs_emit(buf, "%s\n", to_f_obmf_aux(dev)->md.name);
}
static DEVICE_ATTR_RO(name);

static ssize_t channel_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	return sysfs_emit(buf, "%u\n", to_f_obmf_aux(dev)->number);
}
static DEVICE_ATTR_RO(channel);

static struct attribute *f_obmf_aux_attrs[] = { &dev_attr_name.attr,
						&dev_attr_channel.attr, NULL };
ATTRIBUTE_GROUPS(f_obmf_aux);

/*
 * A memory device, "usb_f_obmf.memdev.<id>" under the gadget's device,
 * its id taken here and freed with the device: a device still held keeps
 * its name until it is freed, and the channel's next one gets another
 */
static int f_obmf_memdev_aux_add(struct f_obmf_ch *ch, unsigned int gen)
{
	struct f_obmf_opts *opts = ch->opts;
	struct auxiliary_device *adev;
	struct f_obmf_aux *aux;
	int ret;

	lockdep_assert_held(&opts->lock);
	aux = kzalloc_obj(*aux, GFP_KERNEL);
	if (!aux)
		return -ENOMEM;
	ret = ida_alloc(&f_obmf_ida, GFP_KERNEL);
	if (ret < 0) {
		kfree(aux);
		return ret;
	}
	aux->ch = ch;
	aux->gen = gen;
	aux->number = ch->number;
	strscpy(aux->md.name, ch->channel_name);
	aux->md.size = ch->device_size;
	aux->md.erase_size = ch->erase_size;
	aux->md.capabilities = F_OBMF_CAPABILITIES;
	aux->md.max_read_size = ch->max_read_size;
	adev = &aux->md.adev;
	adev->name = ch->type->name;
	adev->id = ret;
	adev->dev.parent = opts->parent;
	adev->dev.release = f_obmf_aux_release;
	/* Before the add, so that they are there at its uevent */
	adev->dev.groups = f_obmf_aux_groups;
	ret = auxiliary_device_init(adev);
	if (ret) {
		ida_free(&f_obmf_ida, adev->id);
		kfree(aux);
		return ret;
	}
	ret = f_obmf_aux_dev_add(adev);
	if (ret) {
		auxiliary_device_uninit(adev);
		return ret;
	}
	ch->adev = adev;
	ch->adev_gen = gen;
	dev_info(opts->parent,
		 "obmf: channel %u \"%s\": memory device online, %u bytes\n",
		 ch->number, ch->channel_name, ch->device_size);
	return 0;
}

static const char *f_obmf_memdev_conflict(const struct f_obmf_ch *ch)
{
	if (ch->device_size % ch->erase_size)
		return "device_size is not a multiple of erase_size";
	return NULL;
}

/* OBMF-ICP 1.0.0, 5.15.2, Table 87; ERASE_SIZE in KB on the wire */
static void f_obmf_memdev_cfg_fill(const struct f_obmf_ch *ch, void *p)
{
	struct obmf_memdev_cfg *cfg = p;

	/* The staging copy's size */
	BUILD_BUG_ON(sizeof(*cfg) > F_OBMF_MAX_CFG_SIZE);
	cfg->capabilities = cpu_to_le32(F_OBMF_CAPABILITIES);
	cfg->device_size = cpu_to_le32(ch->device_size);
	cfg->erase_size = cpu_to_le16(ch->erase_size / SZ_1K);
	cfg->max_read_size = cpu_to_le16(ch->max_read_size);
}

/* Both payload fields: a read's answer, header included; the read is less */
static u16 f_obmf_memdev_payload(const struct f_obmf_ch *ch)
{
	return ch->max_read_size + OBMF_HDR_LEN;
}

/* The memory is the host's: write protected, no media error here */
static u8 f_obmf_memdev_specific_status(const struct f_obmf_ch *ch)
{
	return F_OBMF_MEMDEV_WRITE_PROTECTED;
}

/* Apart so that the KUnit cases can count the reports */
static void f_obmf_say_request(struct f_obmf_ch *ch)
{
	KUNIT_STATIC_STUB_REDIRECT(f_obmf_say_request, ch);
	dev_warn_ratelimited(ch->opts->parent,
			     "obmf: channel %u: host request refused\n",
			     ch->number);
}

/* OBMF-ICP 1.0.0, 5.12, Table 59: the consumer only requests */
static void f_obmf_memdev_rx_request(struct f_obmf *obmf, struct f_obmf_ch *ch,
				     const u8 *p, size_t len)
{
	ch->stats.rx_refused++;
	f_obmf_say_request(ch);
	f_obmf_reply(obmf, ch->number, OBMF_STATUS_INVALID, NULL, 0);
}

static void f_obmf_memdev_init(struct f_obmf_ch *ch)
{
	ch->device_size = F_OBMF_DEVICE_SIZE;
	ch->erase_size = F_OBMF_ERASE_SIZE;
	ch->max_read_size = F_OBMF_MAX_READ_SIZE;
}

/* Its driver's remove waits for a request in flight, which offline ended */
static void f_obmf_aux_del(struct f_obmf_ch *ch)
{
	lockdep_assert_held(&ch->opts->lock);
	auxiliary_device_delete(ch->adev);
	auxiliary_device_uninit(ch->adev);
	ch->adev = NULL;
}

/* Apart so that the KUnit cases can count the reports */
static void f_obmf_say_add(struct f_obmf_ch *ch, int err)
{
	KUNIT_STATIC_STUB_REDIRECT(f_obmf_say_add, ch, err);
	dev_warn(ch->opts->parent,
		 "obmf: channel %u \"%s\": %s not added: %pe\n", ch->number,
		 ch->channel_name, ch->type->desc, ERR_PTR(err));
}

/*
 * A channel's auxiliary device exists while the channel is online, one per
 * online period: a channel that went offline and online again since its
 * device was added gets a new one. The devices to go are deleted in
 * reverse number order, then the new ones added in number order.
 */
static void f_obmf_work(struct work_struct *work)
{
	struct f_obmf_opts *opts = container_of(work, struct f_obmf_opts, work);
	unsigned int gen[F_OBMF_MAX_CHANNELS + 1] = {};
	bool on[F_OBMF_MAX_CHANNELS + 1] = {};
	struct f_obmf_ch *ch;
	int ret;

	guard(mutex)(&opts->lock);
	scoped_guard(spinlock_irqsave, &opts->read_spinlock) {
		for (ch = f_obmf_next(opts, 0); ch;
		     ch = f_obmf_next(opts, ch->number)) {
			on[ch->number] = ch->online;
			gen[ch->number] = ch->gen;
		}
	}
	for (ch = f_obmf_prev(opts, F_OBMF_MAX_CHANNELS + 1); ch;
	     ch = f_obmf_prev(opts, ch->number)) {
		if (!ch->adev ||
		    (on[ch->number] && ch->adev_gen == gen[ch->number]))
			continue;
		f_obmf_aux_del(ch);
		dev_info(opts->parent, "obmf: channel %u \"%s\": %s offline\n",
			 ch->number, ch->channel_name, ch->type->desc);
	}
	for (ch = f_obmf_next(opts, 0); ch;
	     ch = f_obmf_next(opts, ch->number)) {
		if (!on[ch->number] || ch->adev || !opts->parent)
			continue;
		ret = ch->type->aux_add(ch, gen[ch->number]);
		if (ret) {
			ch->stats.add_errors++;
			f_obmf_say_add(ch, ret);
		}
	}
}

/* The function's counters, and each channel's in ch<number>/ */
static void f_obmf_debugfs_add(struct f_obmf_opts *opts)
{
	struct f_obmf_stats *s = &opts->stats;
	struct f_obmf_ch_stats *c;
	struct f_obmf_ch *ch;
	struct dentry *d, *cd;
	char name[8];

	lockdep_assert_held(&opts->lock);
	/* Named after the gadget's device */
	d = debugfs_create_dir(dev_name(opts->parent), usb_debug_root);
	opts->debugfs = d;
	debugfs_create_ulong("rx_malformed", 0444, d, &s->rx_malformed);
	debugfs_create_ulong("ch0_requests", 0444, d, &s->ch0_requests);
	debugfs_create_ulong("tx_errors", 0444, d, &s->tx_errors);
	debugfs_create_ulong("tx_cancels", 0444, d, &s->tx_cancels);
	debugfs_create_ulong("rx_no_channel", 0444, d, &s->rx_no_channel);
	debugfs_create_ulong("rx_requeue", 0444, d, &s->rx_requeue);
	debugfs_create_ulong("rx_requeue_fail", 0444, d, &s->rx_requeue_fail);
	debugfs_create_ulong("rx_stale", 0444, d, &s->rx_stale);
	debugfs_create_ulong("set_alt_errors", 0444, d, &s->set_alt_errors);
	debugfs_create_ulong("rx_parked", 0444, d, &s->rx_parked);
	for (ch = f_obmf_next(opts, 0); ch;
	     ch = f_obmf_next(opts, ch->number)) {
		c = &ch->stats;
		snprintf(name, sizeof(name), "ch%u", ch->number);
		cd = debugfs_create_dir(name, d);
		debugfs_create_ulong("tx_requests", 0444, cd, &c->tx_requests);
		debugfs_create_ulong("rx_answers", 0444, cd, &c->rx_answers);
		debugfs_create_ulong("timeouts", 0444, cd, &c->timeouts);
		debugfs_create_ulong("rx_late", 0444, cd, &c->rx_late);
		debugfs_create_ulong("status_errors", 0444, cd,
				     &c->status_errors);
		debugfs_create_ulong("size_cuts", 0444, cd, &c->size_cuts);
		debugfs_create_ulong("held_reads", 0444, cd, &c->held_reads);
		debugfs_create_ulong("rx_refused", 0444, cd, &c->rx_refused);
		debugfs_create_ulong("add_errors", 0444, cd, &c->add_errors);
		debugfs_create_ulong("applies", 0444, cd, &c->applies);
		debugfs_create_ulong("apply_rejected", 0444, cd,
				     &c->apply_rejected);
		debugfs_create_ulong("resets", 0444, cd, &c->resets);
		debugfs_create_ulong("reset_reads", 0444, cd, &c->reset_reads);
		debugfs_create_ulong("unsent_reads", 0444, cd,
				     &c->unsent_reads);
	}
}

/*
 * While bound: the channels by number, their counters from 0, and the
 * channel 0 registers (OBMF-ICP 1.0.0, 5.15, Tables 64 and 65): the
 * header, NUM_OF_CHANNELS the highest number, one CHANNEL_N_OFFSET per
 * number up to it (0 for a number with no channel), then each channel's
 * header and CONFIGURATION_DATA in number order.
 */
static int f_obmf_table_build(struct f_obmf_opts *opts)
{
	struct obmf_ch0_prefix *h;
	struct f_obmf_ch *ch;
	unsigned int last = 0;
	size_t len;
	u8 *img;

	lockdep_assert_held(&opts->lock);
	list_for_each_entry(ch, &opts->channels, list)
		last = ch->number;
	len = F_OBMF_CH_OFFSET(last + 1);
	list_for_each_entry(ch, &opts->channels, list) {
		ch->hdr = ALIGN(len, 4);
		len = ch->hdr + OBMF_CH_HDR_LEN + ch->type->cfg_size;
	}
	img = kzalloc(len, GFP_KERNEL);
	if (!img)
		return -ENOMEM;
	h = (void *)img;
	h->version_major_bcd = 0x01;
	h->vendor_id = cpu_to_le16(opts->vendor_id);
	h->device_id = cpu_to_le16(opts->device_id);
	memcpy(h->device_name, opts->obmf_device_name,
	       strnlen(opts->obmf_device_name, sizeof(h->device_name)));
	h->num_of_channels = last;
	/*
	 * Errata 1 (3 Dec 2026), Issue 6: RUNTIME_CONFIG_SUPPORTED is always 1
	 * on a device with no configuration lock; the name in force is valid
	 */
	if (!IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0))
		img[OBMF_CH0_CONFIG_STATUS] =
			OBMF_CH0_STATUS_RUNTIME_SUPPORTED |
			OBMF_CH0_STATUS_CONFIG_VALID;
	list_for_each_entry(ch, &opts->channels, list) {
		put_unaligned_le32(ch->hdr, img + F_OBMF_CH_OFFSET(ch->number));
		f_obmf_ch_hdr_fill(ch, img + ch->hdr);
		ch->type->cfg_fill(ch, img + ch->hdr + OBMF_CH_HDR_LEN);
		memset(&ch->stats, 0, sizeof(ch->stats));
		opts->table[ch->number] = ch;
	}
	opts->image = img;
	opts->image_len = len;
	return 0;
}

static void f_obmf_table_free(struct f_obmf_opts *opts)
{
	lockdep_assert_held(&opts->lock);
	memset(opts->table, 0, sizeof(opts->table));
	kfree(opts->image);
	opts->image = NULL;
	opts->image_len = 0;
}

/*
 * The channels are the instance's, so that the function in several
 * configurations keeps one set; the first bind sets them up, the last
 * unbind takes them down.
 */
static int f_obmf_instance_bind(struct f_obmf_opts *opts, struct device *parent)
{
	int ret;

	guard(mutex)(&opts->lock);
	if (opts->bind_count) {
		opts->bind_count++;
		return 0;
	}
	ret = f_obmf_table_build(opts);
	if (ret)
		return ret;
	opts->bind_count = 1;
	opts->parent = parent;
	memset(&opts->stats, 0, sizeof(opts->stats));
	f_obmf_debugfs_add(opts);
	return 0;
}

static void f_obmf_instance_unbind(struct f_obmf_opts *opts)
{
	struct f_obmf_ch *ch;

	scoped_guard(mutex, &opts->lock) {
		if (--opts->bind_count)
			return;
	}
	/* Offline since disable; the work it queued takes the lock */
	flush_work(&opts->work);
	guard(mutex)(&opts->lock);
	/* The bound table, not the list, in reverse number order */
	for (ch = f_obmf_prev(opts, F_OBMF_MAX_CHANNELS + 1); ch;
	     ch = f_obmf_prev(opts, ch->number)) {
		if (ch->adev)
			f_obmf_aux_del(ch);
	}
	debugfs_remove(opts->debugfs);
	opts->debugfs = NULL;
	f_obmf_table_free(opts);
	opts->parent = NULL;
}

/*
 * Why the options cannot go together, NULL if they can; @buf, of @size
 * bytes, holds a reason that names a channel. A board that selects a
 * channel by its name needs the names unique.
 */
static const char *f_obmf_opts_conflict(const struct f_obmf_opts *opts,
					char *buf, size_t size)
{
	const struct f_obmf_ch *ch, *c;
	const char *why;

	lockdep_assert_held(&opts->lock);
	if (list_empty(&opts->channels))
		return "no channel";
	list_for_each_entry(ch, &opts->channels, list) {
		why = ch->type->conflict(ch);
		if (why) {
			snprintf(buf, size, "%s: %s", ch->group.cg_item.ci_name,
				 why);
			return buf;
		}
		c = ch;
		list_for_each_entry_continue(c, &opts->channels, list) {
			if (ch->channel_name[0] &&
			    !strcmp(c->channel_name, ch->channel_name)) {
				snprintf(buf, size,
					 "channel name '%s' used twice",
					 ch->channel_name);
				return buf;
			}
		}
	}
	return NULL;
}

static int f_obmf_bind(struct usb_configuration *c, struct usb_function *f);

/*
 * OBMF-ICP over USB 1.0, 5.4: "Exactly one Interface Descriptor dedicated
 * to the OCP OBMF-ICP Interface". One instance per gadget, which may be
 * linked into several configurations: its debugfs directory takes the
 * gadget's name. Why another
 * obmf function cannot be bound beside @f, NULL if none is in the way.
 */
static const char *f_obmf_other(struct usb_configuration *c,
				struct usb_function *f)
{
	struct f_obmf_opts *opts = func_to_obmf(f)->opts;
	struct usb_configuration *oc;
	struct usb_function *o;

	list_for_each_entry(oc, &c->cdev->configs, list) {
		list_for_each_entry(o, &oc->functions, list) {
			if (o == f || o->bind != f_obmf_bind)
				continue;
			if (oc == c)
				return "one obmf function per configuration";
			if (func_to_obmf(o)->opts != opts)
				return "one obmf instance per gadget";
		}
	}
	return NULL;
}

static int f_obmf_bind(struct usb_configuration *c, struct usb_function *f)
{
	struct usb_composite_dev *cdev = c->cdev;
	struct f_obmf *obmf = func_to_obmf(f);
	struct f_obmf_opts *opts = obmf->opts;
	struct usb_string *us;
	const char *why;
	char buf[64];
	int ret;

	/*
	 * An rmdir may take a channel off the list meanwhile, never add one:
	 * what is sized here is at least what the first bind builds
	 */
	why = f_obmf_other(c, f);
	scoped_guard(mutex, &opts->lock) {
		if (!why)
			why = f_obmf_opts_conflict(opts, buf, sizeof(buf));
		obmf->msg_len = f_obmf_transfer_size(opts);
	}
	if (why) {
		ERROR(cdev, "obmf: %s\n", why);
		return -EINVAL;
	}

	us = usb_gstrings_attach(cdev, f_obmf_strings,
				 ARRAY_SIZE(f_obmf_string_defs));
	if (IS_ERR(us))
		return PTR_ERR(us);
	f_obmf_intf_desc.iInterface = us[0].id;

	ret = usb_interface_id(c, f);
	if (ret < 0)
		return ret;
	f_obmf_intf_desc.bInterfaceNumber = ret;

	obmf->in_ep = usb_ep_autoconfig(cdev->gadget, &f_obmf_fs_in_desc);
	if (!obmf->in_ep)
		return -ENODEV;
	obmf->out_ep = usb_ep_autoconfig(cdev->gadget, &f_obmf_fs_out_desc);
	if (!obmf->out_ep)
		return -ENODEV;
	f_obmf_hs_in_desc.bEndpointAddress = f_obmf_fs_in_desc.bEndpointAddress;
	f_obmf_hs_out_desc.bEndpointAddress =
		f_obmf_fs_out_desc.bEndpointAddress;
	f_obmf_ss_in_desc.bEndpointAddress = f_obmf_fs_in_desc.bEndpointAddress;
	f_obmf_ss_out_desc.bEndpointAddress =
		f_obmf_fs_out_desc.bEndpointAddress;

	f_obmf_func_desc.max_wr_transfer_size = cpu_to_le16(obmf->msg_len);
	f_obmf_func_desc.max_rd_transfer_size = cpu_to_le16(obmf->msg_len);

	ret = usb_assign_descriptors(f, f_obmf_fs_descs, f_obmf_hs_descs,
				     f_obmf_ss_descs, f_obmf_ss_descs);
	if (ret)
		return ret;
	ret = f_obmf_alloc_reqs(obmf);
	if (!ret)
		ret = f_obmf_instance_bind(opts, &cdev->gadget->dev);
	if (ret) {
		f_obmf_free_reqs(obmf);
		usb_free_all_descriptors(f);
		return ret;
	}
	/* Last: a bind that fails gets no unbind, and leaves it disabled */
	obmf->retry_ms = F_OBMF_RETRY_MS;
	obmf->retry_said = false;
	f_obmf_retry_on(obmf);
	/* No value on the wire tells the layouts apart */
	INFO(cdev, "obmf: OBMF-ICP register layout %s\n", F_OBMF_LAYOUT_WORD);
	return 0;
}

static bool f_obmf_in_idle(struct f_obmf *obmf)
{
	guard(spinlock_irqsave)(&obmf->opts->read_spinlock);
	return !obmf->in_busy;
}

static void f_obmf_unbind(struct usb_configuration *c, struct usb_function *f)
{
	struct f_obmf *obmf = func_to_obmf(f);
	struct f_obmf_opts *opts = obmf->opts;

	scoped_guard(spinlock_irqsave, &opts->queue_lock)
		f_obmf_deselect(obmf);
	/* A sender may be in usb_ep_queue() with one of the requests */
	wait_event(opts->read_queue, f_obmf_in_idle(obmf));
	/* A run in progress ends before the requests go */
	f_obmf_retry_off(obmf);
	f_obmf_instance_unbind(opts);
	f_obmf_free_reqs(obmf);
	usb_free_all_descriptors(f);
}

static bool f_obmf_device_size_ok(u32 v)
{
	return v >= SZ_1K && v <= OBMF_MEMDEV_MAX_SIZE;
}

/* ERASE_SIZE is in KB on the wire (OBMF-ICP 1.0.0, 5.15.2, Table 87) */
static bool f_obmf_erase_size_ok(u32 v)
{
	return v >= SZ_1K && v <= OBMF_MEMDEV_MAX_SIZE && is_power_of_2(v);
}

static bool f_obmf_max_read_size_ok(u32 v)
{
	return v >= F_OBMF_READ_SIZE_MIN && v <= F_OBMF_READ_SIZE_MAX;
}

static bool f_obmf_id_ok(u32 v)
{
	return v <= U16_MAX;
}

static inline struct f_obmf_opts *to_f_obmf_opts(struct config_item *item)
{
	return container_of(to_config_group(item), struct f_obmf_opts,
			    func_inst.group);
}

static void f_obmf_attr_release(struct config_item *item)
{
	struct f_obmf_opts *opts = to_f_obmf_opts(item);

	usb_put_function_instance(&opts->func_inst);
}

#ifndef OBMF_COMPAT_CONFIGFS_OPS_NONCONST
static const struct configfs_item_operations f_obmf_item_ops = {
#else
static struct configfs_item_operations f_obmf_item_ops = {
#endif
	.release = f_obmf_attr_release,
};

/* Options are fixed while the function is in a configuration */
static ssize_t f_obmf_num_show(struct f_obmf_opts *opts, const u32 *v, bool hex,
			       char *page)
{
	guard(mutex)(&opts->lock);
	return hex ? sysfs_emit(page, "0x%04x\n", *v) :
		     sysfs_emit(page, "%u\n", *v);
}

static ssize_t f_obmf_num_store(struct f_obmf_opts *opts, u32 *v,
				bool (*ok)(u32 v), const char *page, size_t len)
{
	u32 num;
	int ret;

	ret = kstrtou32(page, 0, &num);
	if (ret)
		return ret;
	if (!ok(num))
		return -EINVAL;
	guard(mutex)(&opts->lock);
	if (opts->refcnt)
		return -EBUSY;
	*v = num;
	return len;
}

/* A number in bytes, or an ID shown in hex */
#define F_OBMF_OPT(name, ok, hex)                                          \
	static ssize_t f_obmf_opts_##name##_show(struct config_item *item, \
						 char *page)               \
	{                                                                  \
		struct f_obmf_opts *opts = to_f_obmf_opts(item);           \
									   \
		return f_obmf_num_show(opts, &opts->name, hex, page);      \
	}                                                                  \
									   \
	static ssize_t f_obmf_opts_##name##_store(                         \
		struct config_item *item, const char *page, size_t len)    \
	{                                                                  \
		struct f_obmf_opts *opts = to_f_obmf_opts(item);           \
									   \
		return f_obmf_num_store(opts, &opts->name, ok, page, len); \
	}                                                                  \
									   \
	CONFIGFS_ATTR(f_obmf_opts_, name)

F_OBMF_OPT(vendor_id, f_obmf_id_ok, true);
F_OBMF_OPT(device_id, f_obmf_id_ok, true);

static inline struct f_obmf_ch *to_f_obmf_ch(struct config_item *item)
{
	return container_of(to_config_group(item), struct f_obmf_ch, group);
}

/* A channel's number in bytes, fixed as the instance's options are */
#define F_OBMF_CH_OPT(name, ok)                                               \
	static ssize_t f_obmf_ch_##name##_show(struct config_item *item,      \
					       char *page)                    \
	{                                                                     \
		struct f_obmf_ch *ch = to_f_obmf_ch(item);                    \
									      \
		return f_obmf_num_show(ch->opts, &ch->name, false, page);     \
	}                                                                     \
									      \
	static ssize_t f_obmf_ch_##name##_store(struct config_item *item,     \
						const char *page, size_t len) \
	{                                                                     \
		struct f_obmf_ch *ch = to_f_obmf_ch(item);                    \
									      \
		return f_obmf_num_store(ch->opts, &ch->name, ok, page, len);  \
	}                                                                     \
									      \
	CONFIGFS_ATTR(f_obmf_ch_, name)

F_OBMF_CH_OPT(device_size, f_obmf_device_size_ok);
F_OBMF_CH_OPT(erase_size, f_obmf_erase_size_ok);
F_OBMF_CH_OPT(max_read_size, f_obmf_max_read_size_ok);

static ssize_t f_obmf_str_show(struct f_obmf_opts *opts, const char *str,
			       char *page)
{
	guard(mutex)(&opts->lock);
	return sysfs_emit(page, "%s\n", str);
}

/* A string up to its field's size less a NUL, a trailing newline dropped */
static ssize_t f_obmf_str_store(struct f_obmf_opts *opts, char *dst,
				size_t size, const char *page, size_t len)
{
	size_t n = len;

	if (n && page[n - 1] == '\n')
		n--;
	if (n >= size)
		return -EOVERFLOW;
	guard(mutex)(&opts->lock);
	if (opts->refcnt)
		return -EBUSY;
	memcpy(dst, page, n);
	memset(dst + n, 0, size - n);
	return len;
}

#define F_OBMF_STR_OPT(name)                                                  \
	static ssize_t f_obmf_opts_##name##_show(struct config_item *item,    \
						 char *page)                  \
	{                                                                     \
		struct f_obmf_opts *opts = to_f_obmf_opts(item);              \
									      \
		return f_obmf_str_show(opts, opts->name, page);               \
	}                                                                     \
									      \
	static ssize_t f_obmf_opts_##name##_store(                            \
		struct config_item *item, const char *page, size_t len)       \
	{                                                                     \
		struct f_obmf_opts *opts = to_f_obmf_opts(item);              \
									      \
		return f_obmf_str_store(opts, opts->name, sizeof(opts->name), \
					page, len);                           \
	}                                                                     \
									      \
	CONFIGFS_ATTR(f_obmf_opts_, name)

F_OBMF_STR_OPT(obmf_device_name);

/*
 * CHANNEL_NAME as a host takes it: valid UTF-8 without control
 * characters; a host gives a channel any other name no name at all
 */
static bool f_obmf_name_ok(const char *s, size_t n)
{
	unicode_t c;
	size_t i;
	int k;

	for (i = 0; i < n; i += k) {
		k = utf8_to_utf32((const u8 *)s + i, n - i, &c);
		if (k < 0 || c < 0x20 || c == 0x7f)
			return false;
	}
	return true;
}

static ssize_t f_obmf_ch_channel_name_show(struct config_item *item, char *page)
{
	struct f_obmf_ch *ch = to_f_obmf_ch(item);

	return f_obmf_str_show(ch->opts, ch->channel_name, page);
}

static ssize_t f_obmf_ch_channel_name_store(struct config_item *item,
					    const char *page, size_t len)
{
	struct f_obmf_ch *ch = to_f_obmf_ch(item);
	size_t n = len;

	if (n && page[n - 1] == '\n')
		n--;
	if (!f_obmf_name_ok(page, n))
		return -EINVAL;
	return f_obmf_str_store(ch->opts, ch->channel_name,
				sizeof(ch->channel_name), page, len);
}

CONFIGFS_ATTR(f_obmf_ch_, channel_name);

static struct configfs_attribute *f_obmf_memdev_attrs[] = {
	&f_obmf_ch_attr_channel_name,
	&f_obmf_ch_attr_device_size,
	&f_obmf_ch_attr_erase_size,
	&f_obmf_ch_attr_max_read_size,
	NULL,
};

/* After its group's rmdir, once the last bind with it is undone */
static void f_obmf_ch_release(struct config_item *item)
{
	struct f_obmf_ch *ch = to_f_obmf_ch(item);

	mutex_destroy(&ch->rd_lock);
	kfree(ch);
}

#ifndef OBMF_COMPAT_CONFIGFS_OPS_NONCONST
static const struct configfs_item_operations f_obmf_ch_item_ops = {
#else
static struct configfs_item_operations f_obmf_ch_item_ops = {
#endif
	.release = f_obmf_ch_release,
};

static const struct config_item_type f_obmf_memdev_cfs_type = {
	.ct_item_ops = &f_obmf_ch_item_ops,
	.ct_attrs = f_obmf_memdev_attrs,
	.ct_owner = THIS_MODULE,
};

/* A memory device the host produces and this device consumes */
static const struct f_obmf_ch_type f_obmf_memdev_type = {
	.name = "memdev",
	.desc = "memory device",
	.type = OBMF_TYPE_MEMDEV,
	.role = OBMF_ROLE_CONSUMER,
	.requests = true,
	.cfg_size = sizeof(struct obmf_memdev_cfg),
	.cfs_type = &f_obmf_memdev_cfs_type,
	.init = f_obmf_memdev_init,
	.conflict = f_obmf_memdev_conflict,
	.cfg_fill = f_obmf_memdev_cfg_fill,
	.payload = f_obmf_memdev_payload,
	.specific_status = f_obmf_memdev_specific_status,
	.rx_request = f_obmf_memdev_rx_request,
	.aux_add = f_obmf_memdev_aux_add,
};

static const struct f_obmf_ch_type *const f_obmf_types[] = {
	&f_obmf_memdev_type,
};

/* A channel of @type numbered @number, in the instance's number order */
static struct f_obmf_ch *f_obmf_ch_add(struct f_obmf_opts *opts,
				       const struct f_obmf_ch_type *type,
				       u8 number)
{
	struct list_head *pos = &opts->channels;
	struct f_obmf_ch *ch, *c;

	lockdep_assert_held(&opts->lock);
	if (WARN_ON(!number || number > F_OBMF_MAX_CHANNELS))
		return NULL;
	ch = kzalloc_obj(*ch, GFP_KERNEL);
	if (!ch)
		return NULL;
	ch->opts = opts;
	ch->type = type;
	ch->number = number;
	mutex_init(&ch->rd_lock);
	init_waitqueue_head(&ch->queue);
	list_for_each_entry(c, &opts->channels, list) {
		if (c->number > number) {
			pos = &c->list;
			break;
		}
	}
	list_add_tail(&ch->list, pos);
	return ch;
}

static bool f_obmf_number_used(const struct f_obmf_opts *opts, u8 number)
{
	const struct f_obmf_ch *ch;

	list_for_each_entry(ch, &opts->channels, list) {
		if (ch->number == number)
			return true;
	}
	return false;
}

/*
 * mkdir <type>.<number>: the type is one built in, the number a channel
 * number not taken by another group of the instance. Both are fixed for
 * the group's life; its name is the default CHANNEL_NAME, so it must fit
 * that field whole.
 */
static struct config_group *f_obmf_ch_make(struct config_group *group,
					   const char *name)
{
	struct f_obmf_opts *opts = to_f_obmf_opts(&group->cg_item);
	const struct f_obmf_ch_type *type = NULL;
	const char *dot = strchr(name, '.');
	struct f_obmf_ch *ch;
	unsigned int i;
	u8 number;
	int ret;

	if (!dot ||
	    strlen(name) >= sizeof_field(struct f_obmf_ch, channel_name))
		return ERR_PTR(-EINVAL);
	for (i = 0; i < ARRAY_SIZE(f_obmf_types); i++) {
		if (strlen(f_obmf_types[i]->name) == dot - name &&
		    !strncmp(name, f_obmf_types[i]->name, dot - name))
			type = f_obmf_types[i];
	}
	if (!type)
		return ERR_PTR(-EINVAL);
	ret = kstrtou8(dot + 1, 0, &number);
	if (ret)
		return ERR_PTR(ret);
	if (!number || number > F_OBMF_MAX_CHANNELS)
		return ERR_PTR(-ERANGE);

	guard(mutex)(&opts->lock);
	if (opts->refcnt || f_obmf_number_used(opts, number))
		return ERR_PTR(-EBUSY);
	ch = f_obmf_ch_add(opts, type, number);
	if (!ch)
		return ERR_PTR(-ENOMEM);
	type->init(ch);
	strscpy(ch->channel_name, name);
	config_group_init_type_name(&ch->group, name, type->cfs_type);
	return &ch->group;
}

/* Apart so that the KUnit cases can stand in for the gadget */
static void f_obmf_gadget_unregister(struct config_group *group)
{
	KUNIT_STATIC_STUB_REDIRECT(f_obmf_gadget_unregister, group);
	unregister_gadget_item(group->cg_item.ci_parent->ci_parent);
}

/*
 * rmdir: configfs cannot refuse it, so a gadget that has the instance in
 * a configuration is unbound first, which ends every use of the channel.
 * Not under the instance's lock: unbind takes it.
 */
static void f_obmf_ch_drop(struct config_group *group, struct config_item *item)
{
	struct f_obmf_opts *opts = to_f_obmf_opts(&group->cg_item);
	struct f_obmf_ch *ch = to_f_obmf_ch(item);
	bool linked;

	scoped_guard(mutex, &opts->lock) {
		list_del(&ch->list);
		linked = opts->refcnt;
	}
	if (linked)
		f_obmf_gadget_unregister(group);
	config_item_put(item);
}

#ifndef OBMF_COMPAT_CONFIGFS_OPS_NONCONST
static const struct configfs_group_operations f_obmf_group_ops = {
#else
static struct configfs_group_operations f_obmf_group_ops = {
#endif
	.make_group = f_obmf_ch_make,
	.drop_item = f_obmf_ch_drop,
};

static struct configfs_attribute *f_obmf_attrs[] = {
	&f_obmf_opts_attr_obmf_device_name,
	&f_obmf_opts_attr_vendor_id,
	&f_obmf_opts_attr_device_id,
	NULL,
};

static const struct config_item_type f_obmf_func_type = {
	.ct_item_ops = &f_obmf_item_ops,
	.ct_group_ops = &f_obmf_group_ops,
	.ct_attrs = f_obmf_attrs,
	.ct_owner = THIS_MODULE,
};

/* configfs removed the channels' groups before the instance's */
static void f_obmf_free_inst(struct usb_function_instance *fi)
{
	struct f_obmf_opts *opts =
		container_of(fi, struct f_obmf_opts, func_inst);

	mutex_destroy(&opts->lock);
	kfree(opts);
}

static struct usb_function_instance *f_obmf_alloc_inst(void)
{
	struct f_obmf_opts *opts;

	opts = kzalloc_obj(*opts, GFP_KERNEL);
	if (!opts)
		return ERR_PTR(-ENOMEM);
	mutex_init(&opts->lock);
	spin_lock_init(&opts->queue_lock);
	spin_lock_init(&opts->read_spinlock);
	init_waitqueue_head(&opts->read_queue);
	INIT_WORK(&opts->work, f_obmf_work);
	INIT_LIST_HEAD(&opts->channels);
	opts->func_inst.free_func_inst = f_obmf_free_inst;
	opts->vendor_id = F_OBMF_VENDOR_ID;
	strscpy(opts->obmf_device_name, "OBMF gadget");
	/* The channels are its groups, made by mkdir */
	config_group_init_type_name(&opts->func_inst.group, "",
				    &f_obmf_func_type);
	return &opts->func_inst;
}

static void f_obmf_free(struct usb_function *f)
{
	struct f_obmf *obmf = func_to_obmf(f);
	struct f_obmf_opts *opts = obmf->opts;

	scoped_guard(mutex, &opts->lock)
		opts->refcnt--;
	kfree(obmf);
}

static struct usb_function *f_obmf_alloc(struct usb_function_instance *fi)
{
	struct f_obmf_opts *opts =
		container_of(fi, struct f_obmf_opts, func_inst);
	struct f_obmf *obmf;

	obmf = kzalloc_obj(*obmf, GFP_KERNEL);
	if (!obmf)
		return ERR_PTR(-ENOMEM);
	obmf->opts = opts;
	INIT_LIST_HEAD(&obmf->in_free);
	INIT_LIST_HEAD(&obmf->rd_free);
	INIT_LIST_HEAD(&obmf->in_ready);
	INIT_LIST_HEAD(&obmf->out_held);
	INIT_LIST_HEAD(&obmf->out_free);
	INIT_LIST_HEAD(&obmf->out_cancelled);
	/* Enabled by each bind, disabled by each unbind */
	INIT_DELAYED_WORK(&obmf->out_retry, f_obmf_out_retry);
	disable_delayed_work(&obmf->out_retry);
	scoped_guard(mutex, &opts->lock)
		opts->refcnt++;

	obmf->func.name = "obmf";
	obmf->func.bind = f_obmf_bind;
	obmf->func.unbind = f_obmf_unbind;
	obmf->func.set_alt = f_obmf_set_alt;
	obmf->func.disable = f_obmf_disable;
	obmf->func.free_func = f_obmf_free;
	return &obmf->func;
}

#if IS_ENABLED(CONFIG_USB_F_OBMF_KUNIT_TEST)
#include "tests/f_obmf_kunit.c"
#endif

DECLARE_USB_FUNCTION_INIT(obmf, f_obmf_alloc_inst, f_obmf_alloc);
MODULE_DESCRIPTION("OBMF-ICP over USB memory device function");
MODULE_LICENSE("GPL");
/* The bind line's word, so the test of that line checks it too */
MODULE_INFO(layout, F_OBMF_LAYOUT_WORD);
