// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit cases for the OBMF function, included by f_obmf.c for its static
 * functions. No UDC: the queue is replaced, and a message from the host
 * is given to the receive path as an OUT completion would give it.
 */

#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <kunit/test-bug.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/kernfs.h>
#include <linux/kthread.h>
#include <linux/mtd/mtd.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/tracepoint.h>
#include <linux/unaligned.h>
#include <trace/events/printk.h>

/* The channel every case has, memdev.1 */
#define F_OBMF_CH 1

/*
 * A value for the build's layout: @v100 for OBMF-ICP 1.0.0, @e1 for
 * Errata 1 (3 Dec 2026)
 */
#define F_OBMF_TEST_L(v100, e1) \
	(IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0) ? (v100) : (e1))

/*
 * The register layout as the text gives it, in this one place: typed from
 * OBMF-ICP 1.0.0, 5.15, Tables 64 and 65, and Errata 1 (3 Dec 2026), Issues 6
 * and 7, never taken from the headers. f_obmf_test_layout_names() checks the
 * names of <linux/usb/obmf.h> against it; the cases that check the image byte
 * by byte read it at these offsets, every other case at the names.
 * A layout that moves again is a change of the header and of this table.
 *
 * Channel 0, from its start:
 */
#define F_OBMF_TEST_T_VERSION_MINOR 0x00
#define F_OBMF_TEST_T_VERSION_MAJOR 0x01
#define F_OBMF_TEST_T_VENDOR_ID 0x02
#define F_OBMF_TEST_T_DEVICE_ID 0x04
#define F_OBMF_TEST_T_DEVICE_NAME 0x06
#define F_OBMF_TEST_T_NUM_OF_CHANNELS 0x26
/* Errata 1 (3 Dec 2026): reserved bytes before CONFIG_STATUS, CHANNEL_STATUS */
#define F_OBMF_TEST_T_E1_CH0_RESERVED 0x27
#define F_OBMF_TEST_T_CH0_RESERVED_LEN F_OBMF_TEST_L(0, 1)
#define F_OBMF_TEST_T_CONFIG_STATUS F_OBMF_TEST_L(0x27, 0x28)
#define F_OBMF_TEST_T_CONFIG_STATUS_LEN F_OBMF_TEST_L(1, 2)
/* Errata 1 (3 Dec 2026): where the 1.0.0 build checks that nothing acts */
#define F_OBMF_TEST_T_E1_CONFIG_CONTROL 0x2a
#define F_OBMF_TEST_T_CONFIG_CONTROL \
	F_OBMF_TEST_L(0x28, F_OBMF_TEST_T_E1_CONFIG_CONTROL)
#define F_OBMF_TEST_T_CONFIG_CONTROL_LEN F_OBMF_TEST_L(0, 2)
#define F_OBMF_TEST_T_VENDOR_CONFIG F_OBMF_TEST_L(0x28, 0x2c)
#define F_OBMF_TEST_T_TABLE F_OBMF_TEST_L(0x2c, 0x30)
/* each entry of the table, CHANNEL_OFFSET of channel 1 first */
#define F_OBMF_TEST_T_TABLE_ENTRY 4
/* A channel header, from its start */
#define F_OBMF_TEST_T_CHANNEL_TYPE 0x00
#define F_OBMF_TEST_T_CHANNEL_NUMBER 0x01
#define F_OBMF_TEST_T_CHANNEL_NAME 0x02
#define F_OBMF_TEST_T_DEVICE_ROLE 0x12
#define F_OBMF_TEST_T_E1_CH_PREFIX_RESERVED 0x13
#define F_OBMF_TEST_T_CH_PREFIX_RESERVED_LEN F_OBMF_TEST_L(0, 1)
#define F_OBMF_TEST_T_CH_STATUS F_OBMF_TEST_L(0x13, 0x14)
#define F_OBMF_TEST_T_CH_STATUS_LEN F_OBMF_TEST_L(1, 2)
#define F_OBMF_TEST_T_CH_CONTROL F_OBMF_TEST_L(0x14, 0x16)
#define F_OBMF_TEST_T_CH_CONTROL_LEN F_OBMF_TEST_L(1, 2)
#define F_OBMF_TEST_T_CH_SPECIFIC_STATUS F_OBMF_TEST_L(0x15, 0x18)
#define F_OBMF_TEST_T_CH_SPECIFIC_CONTROL F_OBMF_TEST_L(0x16, 0x19)
#define F_OBMF_TEST_T_CH_MAX_REQUEST F_OBMF_TEST_L(0x17, 0x1a)
#define F_OBMF_TEST_T_CH_MAX_RESPONSE F_OBMF_TEST_L(0x19, 0x1c)
#define F_OBMF_TEST_T_CH_RESERVED F_OBMF_TEST_L(0x1b, 0x1e)
#define F_OBMF_TEST_T_CH_RESERVED_LEN F_OBMF_TEST_L(1, 2)
#define F_OBMF_TEST_T_CH_CONFIG_SIZE F_OBMF_TEST_L(0x1c, 0x20)
#define F_OBMF_TEST_T_CH_HDR_LEN F_OBMF_TEST_L(0x20, 0x24)
/* The bits of those registers */
#define F_OBMF_TEST_T_CH0_STATUS_LOCK_SUPPORTED 0x0001
#define F_OBMF_TEST_T_CH0_STATUS_MANUF_LOCKED 0x0002
#define F_OBMF_TEST_T_CH0_STATUS_RUNTIME_SUPPORTED 0x0004
#define F_OBMF_TEST_T_CH0_STATUS_MANUF_VALID 0x0008
#define F_OBMF_TEST_T_CH0_STATUS_RUNTIME_APPLIED 0x0010
#define F_OBMF_TEST_T_CH0_STATUS_CONFIG_VALID 0x0020
#define F_OBMF_TEST_T_CH0_STATUS_LOCKED 0x0040
#define F_OBMF_TEST_T_CH0_CONTROL_RUNTIME_DISABLE 0x0001
#define F_OBMF_TEST_T_CH0_CONTROL_PERSIST_ON_APPLY 0x0002
#define F_OBMF_TEST_T_CH0_CONTROL_APPLY 0x0004
#define F_OBMF_TEST_T_CH0_CONTROL_LOCK_REQ 0x0008
#define F_OBMF_TEST_T_CH0_CONTROL_LOCK_COMMIT 0x0010
#define F_OBMF_TEST_T_CH_STATUS_HEALTH 0x000f
#define F_OBMF_TEST_T_CH_STATUS_RESET_DONE 0x0010
#define F_OBMF_TEST_T_CH_STATUS_CONFIG_VALID 0x0020
#define F_OBMF_TEST_T_CH_STATUS_LOCKED 0x0040
#define F_OBMF_TEST_T_CH_STATUS_ERROR 0x0080
#define F_OBMF_TEST_T_CH_STATUS_RUNTIME_SUPPORTED 0x0100
#define F_OBMF_TEST_T_CH_STATUS_ENABLED 0x0200
#define F_OBMF_TEST_T_CH_CONTROL_ENABLE 0x0001
#define F_OBMF_TEST_T_CH_CONTROL_RESET 0x0002
#define F_OBMF_TEST_T_CH_CONTROL_APPLY 0x0004
#define F_OBMF_TEST_T_CH_CONTROL_LOCK_REQ 0x0008
#define F_OBMF_TEST_T_CH_CONTROL_CLEAR_ERROR 0x0010
#define F_OBMF_TEST_T_CH_CONTROL_RUNTIME_DISABLE 0x0020
/* A payload limit counts the 4-byte message header in 1.0.0 */
#define F_OBMF_TEST_T_LIMIT_HDR F_OBMF_TEST_L(4, 0)
/* CONFIGURATION_DATA of a memory device (Table 87), from its start */
#define F_OBMF_TEST_T_MD_CAPABILITIES 0x00
#define F_OBMF_TEST_T_MD_DEVICE_SIZE 0x04
#define F_OBMF_TEST_T_MD_ERASE_SIZE 0x08
#define F_OBMF_TEST_T_MD_MAX_READ_SIZE 0x0a
#define F_OBMF_TEST_T_MD_MAX_WRITE_SIZE 0x0c
#define F_OBMF_TEST_T_MD_RESERVED 0x0e
#define F_OBMF_TEST_T_MD_LEN 0x10

/*
 * Where the cases find channel 1's header in the image of that one
 * channel: after the table's one entry; with channels 1 and 3
 * (f_obmf_test_add_ch()), after the table's three, and channel 3's after
 * channel 1's 16 bytes of CONFIGURATION_DATA. The registers by the names
 * of <linux/usb/obmf.h>, so that every case runs on the build's layout.
 */
#define F_OBMF_TEST_CST OBMF_CH0_CONFIG_STATUS
#define F_OBMF_TEST_H1 (OBMF_CH0_TABLE + F_OBMF_TEST_T_TABLE_ENTRY)
#define F_OBMF_TEST_NAME1 \
	(F_OBMF_TEST_H1 + offsetof(struct obmf_ch_prefix, channel_name))
#define F_OBMF_TEST_ST1 (F_OBMF_TEST_H1 + OBMF_CH_STATUS)
#define F_OBMF_TEST_CTL1 (F_OBMF_TEST_H1 + OBMF_CH_CONTROL)
#define F_OBMF_TEST_CFG1 (F_OBMF_TEST_H1 + OBMF_CH_HDR_LEN)
#define F_OBMF_TEST_END1 (F_OBMF_TEST_CFG1 + F_OBMF_TEST_T_MD_LEN)
#define F_OBMF_TEST_SIZE1 (F_OBMF_TEST_CFG1 + F_OBMF_TEST_T_MD_DEVICE_SIZE)
#define F_OBMF_TEST_MRS1 (F_OBMF_TEST_CFG1 + F_OBMF_TEST_T_MD_MAX_READ_SIZE)
#define F_OBMF_TEST_SPS1 (F_OBMF_TEST_H1 + OBMF_CH_SPECIFIC_STATUS)
#define F_OBMF_TEST_SPC1 (F_OBMF_TEST_H1 + OBMF_CH_SPECIFIC_CONTROL)
#define F_OBMF_TEST_3H1 (OBMF_CH0_TABLE + 3 * F_OBMF_TEST_T_TABLE_ENTRY)
#define F_OBMF_TEST_3H3 \
	(F_OBMF_TEST_3H1 + OBMF_CH_HDR_LEN + F_OBMF_TEST_T_MD_LEN)
#define F_OBMF_TEST_3END \
	(F_OBMF_TEST_3H3 + OBMF_CH_HDR_LEN + F_OBMF_TEST_T_MD_LEN)
#define F_OBMF_TEST_3ST1 (F_OBMF_TEST_3H1 + OBMF_CH_STATUS)
#define F_OBMF_TEST_3CTL1 (F_OBMF_TEST_3H1 + OBMF_CH_CONTROL)
#define F_OBMF_TEST_3ST3 (F_OBMF_TEST_3H3 + OBMF_CH_STATUS)
#define F_OBMF_TEST_3CTL3 (F_OBMF_TEST_3H3 + OBMF_CH_CONTROL)

/*
 * The CHANNEL_CONTROL write that enables a channel: CHANNEL_ENABLE in the
 * layout before Errata 1, with APPLY_CONFIGURATION in Errata 1 (3 Dec 2026),
 * where the enable acts at an apply (Issue 7)
 */
#define F_OBMF_TEST_EN                        \
	F_OBMF_TEST_L(OBMF_CH_CONTROL_ENABLE, \
		      OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_APPLY)
/* and the one that disables it */
#define F_OBMF_TEST_OFF F_OBMF_TEST_L(0, OBMF_CH_CONTROL_APPLY)
/*
 * CHANNEL_CONTROL after a write of CHANNEL_ENABLE with APPLY_CONFIGURATION or
 * CHANNEL_RESET: in Errata 1 (3 Dec 2026) the apply or the reset clears the bit
 */
#define F_OBMF_TEST_EN_KEPT F_OBMF_TEST_L(0x01, 0)

struct f_obmf_test {
	struct kunit *test;
	struct f_obmf_opts *opts;
	/* channel 1, made by the mkdir of memdev.1 */
	struct f_obmf_ch *ch;
	struct f_obmf *obmf;
	struct usb_ep in_ep;
	struct usb_ep out_ep;
	/* for answers, then for channel 1's and a second channel's requests */
	struct usb_request in_req[F_OBMF_IN_REQS + 2];
	struct usb_request out_req[F_OBMF_OUT_REQS];
	/* the last message sent, and how many */
	u8 sent[F_OBMF_READ_SIZE_MAX + OBMF_HDR_LEN];
	size_t sent_len;
	int nsent;
	/* the size field of the first messages sent, in order */
	u16 sent_size[8];
	/* queue calls in progress, and those made inside another */
	int in_queue;
	int nested;
	int requeued;
	int queue_err;
	int out_queue_err;
	/*
	 * The OUT requests at the UDC; one kept stays there at a disable, as
	 * one whose completion has not run yet
	 */
	bool out_queued[F_OBMF_OUT_REQS];
	bool out_kept[F_OBMF_OUT_REQS];
	/* when each OUT request was last queued, for the UDC's queue order */
	int out_seq[F_OBMF_OUT_REQS];
	int seq;
	/*
	 * an IN request the UDC ends with @nuke_in_status after the first OUT
	 * completion of f_obmf_test_nuke_out()
	 */
	struct usb_request *nuke_in;
	int nuke_in_status;
	/*
	 * a disable gives the OUT requests back until none is queued, taking
	 * new ones meanwhile, as aspeed-vhub's does; endpoint disables that
	 * found the interface still selected
	 */
	bool drain_loop;
	int disabled_selected;
	/* a disable ends queued OUT requests with this message, status 0 */
	const u8 *out_disable_msg;
	size_t out_disable_len;
	/*
	 * IN requests the UDC keeps (hold_in), given back at a disable, or
	 * with @in_kept_flush at the next flush (@flush_gives_back)
	 */
	struct usb_request *in_kept[8];
	int nkept;
	bool in_kept_flush;
	/* usb_ep_fifo_flush() per endpoint, and the OUT queue calls before */
	int flushed_in;
	int flushed_out;
	int flush_requeued;
	/*
	 * each flush gives its endpoint's kept requests back, as a UDC may;
	 * how many, and how many flushes found the interface selected
	 */
	bool flush_gives_back;
	int flush_given;
	int flush_selected;
	/* OUT queue calls, refused ones too */
	int out_calls;
	/* the endpoints' request allocations, and the one to fail, 0 none */
	int nalloc;
	int alloc_fail_at;
	/* the OUT retry's enables and disables */
	int retry_on;
	int retry_off;
	/* the host reads no IN message: the queue keeps the request */
	bool hold_in;
	/* the OUT endpoint's enable fails with this, 0 none */
	int out_enable_err;
	/* the reports of a failed interface selection, and the last errno */
	int said_set_alt;
	int said_set_alt_err;
	/* the reports of host requests waiting for an IN request */
	int said_parked;
	/* the reports of reads not sent, the last one's address and errno */
	int said_unsent;
	u32 said_unsent_addr;
	int said_unsent_err;
	/* the reports of reads the UDC refused or ended, the last address */
	int said_lost;
	u32 said_lost_addr;
	/*
	 * the reports of answers refused, held reads, reads failed by a
	 * reset, reads with no answer, smaller reads and devices not added
	 */
	int said_refused;
	int said_held;
	int said_reset;
	int said_timeout;
	int said_cut;
	int said_add;
	/*
	 * the reports of applies refused, answers with no request, requests
	 * for no channel or refused, and OUT requests refused for a second
	 */
	int said_rejected;
	int said_unasked;
	int said_no_channel;
	int said_request;
	int said_retry;
	/* the last read request queued */
	struct usb_request *last_in;
	/* the host's answer to each read, from a work item */
	struct work_struct answer;
	int mode;
	u8 rd_ch;
	u32 rd_addr;
	u16 rd_size;
	int nreads;
	u8 *ans;
	/* the host refuses larger reads with 0x41; 0 for no limit */
	u16 host_limit;
	/* the host's late answer to a request it read before */
	u8 late_msg[OBMF_HDR_LEN + 4];
	/* the memory device of the first time online, held */
	struct f_obmf_memdev *md;
	/* gadget unbinds an rmdir asked for */
	int unregistered;
	/* the reports of channel 0 applies refused */
	int said_ch0_rejected;
};

enum {
	F_OBMF_TEST_DATA,
	F_OBMF_TEST_SHORT,
	F_OBMF_TEST_LONG,
	F_OBMF_TEST_TOO_LONG,
	F_OBMF_TEST_BUSY,
	F_OBMF_TEST_DENIED,
	F_OBMF_TEST_SILENT,
	F_OBMF_TEST_RESET,
	F_OBMF_TEST_RESET_FIRST,
	F_OBMF_TEST_RESET_SECOND,
	F_OBMF_TEST_RESET_SWAP,
	F_OBMF_TEST_RESET_SPLIT,
	F_OBMF_TEST_OFFLINE,
	F_OBMF_TEST_IN_ERROR,
	F_OBMF_TEST_IN_CANCEL,
};

/* The header of the last message sent */
#define SENT_CH(t) ((t)->sent[0])
#define SENT_STATUS(t) ((t)->sent[1])
#define SENT_SIZE(t) get_unaligned_le16(&(t)->sent[2])
#define SENT_DATA(t) (&(t)->sent[OBMF_HDR_LEN])
/* A channel 0 answer's data, after its 2-byte MMIO head */
#define SENT_MMIO(t) (SENT_DATA(t) + 2)

/* Which of the pool's OUT requests @req is, -1 if none */
static int f_obmf_test_out_idx(struct f_obmf_test *t, struct usb_request *req)
{
	int i;

	for (i = 0; i < F_OBMF_OUT_REQS; i++) {
		if (req == &t->out_req[i])
			return i;
	}
	return -1;
}

/*
 * In for the UDC: an OUT request waits; an IN request completes at once,
 * from within the queue call, as dummy_hcd completes a short IN request.
 * The case is the endpoint's, so that a work item may queue too. An OUT
 * request queued while it is still queued fails the case.
 */
static int f_obmf_test_queue(struct usb_ep *ep, struct usb_request *req)
{
	struct f_obmf_test *t = ep->driver_data;
	int i;

	if (ep == &t->out_ep) {
		t->out_calls++;
		if (t->out_queue_err)
			return t->out_queue_err;
		i = f_obmf_test_out_idx(t, req);
		if (i >= 0) {
			if (t->out_queued[i])
				KUNIT_FAIL(t->test,
					   "OUT request %d queued twice", i);
			t->out_queued[i] = true;
			t->out_seq[i] = ++t->seq;
		}
		t->requeued++;
		return 0;
	}
	if (t->queue_err)
		return t->queue_err;
	memcpy(t->sent, req->buf, req->length);
	t->sent_len = req->length;
	if (t->nsent < ARRAY_SIZE(t->sent_size))
		t->sent_size[t->nsent] = SENT_SIZE(t);
	t->nsent++;
	/* A read request (Table 61): the host answers from a work item */
	if (req->length == OBMF_HDR_LEN + 7 && t->sent[0] &&
	    !(t->sent[1] & OBMF_HDR_RQRESP)) {
		t->rd_ch = t->sent[0];
		t->rd_addr = get_unaligned_le32(t->sent + 5);
		t->rd_size = get_unaligned_le16(t->sent + 9);
		t->nreads++;
		t->last_in = req;
		if (t->mode != F_OBMF_TEST_SILENT)
			schedule_work(&t->answer);
	}
	if (t->hold_in) {
		if (t->nkept < ARRAY_SIZE(t->in_kept))
			t->in_kept[t->nkept++] = req;
		return 0;
	}
	if (t->in_queue)
		t->nested++;
	t->in_queue++;
	req->status = 0;
	req->actual = req->length;
	f_obmf_in_complete(ep, req);
	t->in_queue--;
	return 0;
}

static void f_obmf_test_answer(struct work_struct *work)
{
	struct f_obmf_test *t = container_of(work, struct f_obmf_test, answer);
	struct obmf_hdr *h = (void *)t->ans;
	struct f_obmf_opts *opts = t->opts;
	struct f_obmf_ch *ch = t->ch;
	u8 status = OBMF_STATUS_SUCCESS;
	int mode = t->mode;
	size_t i, n = 0;

	/* The host resets the channel during the first or second read */
	if (mode == F_OBMF_TEST_RESET_FIRST)
		mode = t->nreads == 1 ? F_OBMF_TEST_RESET : F_OBMF_TEST_DATA;
	if (mode == F_OBMF_TEST_RESET_SECOND)
		mode = t->nreads == 2 ? F_OBMF_TEST_RESET : F_OBMF_TEST_DATA;
	/* Every try of the first read but the last, and the second's first */
	if (mode == F_OBMF_TEST_RESET_SPLIT)
		mode = t->nreads <= F_OBMF_RESET_RETRIES ||
				       t->nreads == F_OBMF_RESET_RETRIES + 2 ?
			       F_OBMF_TEST_RESET :
			       F_OBMF_TEST_DATA;
	switch (mode) {
	case F_OBMF_TEST_RESET_SWAP:
		/* A reset, then a new image: off and on again */
		scoped_guard(spinlock_irqsave, &opts->read_spinlock) {
			f_obmf_control(ch, OBMF_CH_CONTROL_ENABLE |
						   OBMF_CH_CONTROL_RESET);
			f_obmf_control(ch, F_OBMF_TEST_OFF);
			f_obmf_control(ch, F_OBMF_TEST_EN);
		}
		return;
	case F_OBMF_TEST_RESET:
		scoped_guard(spinlock_irqsave, &opts->read_spinlock)
			f_obmf_control(ch, OBMF_CH_CONTROL_ENABLE |
						   OBMF_CH_CONTROL_RESET);
		return;
	case F_OBMF_TEST_OFFLINE:
		scoped_guard(spinlock_irqsave, &opts->read_spinlock)
			f_obmf_control(ch, F_OBMF_TEST_OFF);
		return;
	case F_OBMF_TEST_IN_ERROR:
	case F_OBMF_TEST_IN_CANCEL:
		/* The UDC ends the read's IN transfer in an error, or cancels it */
		t->last_in->status = mode == F_OBMF_TEST_IN_ERROR ? -EPROTO :
								    -ECONNRESET;
		f_obmf_in_complete(&t->in_ep, t->last_in);
		return;
	case F_OBMF_TEST_DATA:
		if (t->host_limit && t->rd_size > t->host_limit)
			status = OBMF_STATUS_MEMDEV_SIZE_UNSUPPORTED;
		else
			n = t->rd_size;
		break;
	case F_OBMF_TEST_SHORT:
		n = t->rd_size - 1;
		break;
	case F_OBMF_TEST_LONG:
		n = t->rd_size + 3;
		break;
	case F_OBMF_TEST_TOO_LONG:
		n = ch->max_read_size + 1;
		break;
	case F_OBMF_TEST_BUSY:
		status = OBMF_STATUS_BUSY;
		break;
	case F_OBMF_TEST_DENIED:
		status = OBMF_STATUS_MEMDEV_ACCESS_DENIED;
		break;
	}
	for (i = 0; i < n; i++)
		t->ans[OBMF_HDR_LEN + i] = (t->rd_addr + i) & 0xff;
	h->channel = t->rd_ch;
	h->status = OBMF_HDR_RQRESP | status;
	h->size = cpu_to_le16(n);
	scoped_guard(spinlock_irqsave, &opts->read_spinlock)
		f_obmf_rx(t->obmf, t->ans, OBMF_HDR_LEN + n);
}

/*
 * The answer to the request read before, 0xa0 at each byte; then the host
 * answers the request it read after, if one was sent
 */
static void f_obmf_test_late(struct f_obmf_test *t)
{
	struct obmf_hdr *h = (void *)t->late_msg;
	int n = t->nreads;

	t->mode = F_OBMF_TEST_DATA;
	h->channel = F_OBMF_CH;
	h->status = OBMF_HDR_RQRESP;
	h->size = cpu_to_le16(4);
	memset(t->late_msg + OBMF_HDR_LEN, 0xa0, 4);
	scoped_guard(spinlock_irqsave, &t->opts->read_spinlock)
		f_obmf_rx(t->obmf, t->late_msg, sizeof(t->late_msg));
	if (n > 1)
		schedule_work(&t->answer);
}

static void f_obmf_test_stop_answers(void *data)
{
	struct f_obmf_test *t = data;

	cancel_work_sync(&t->answer);
}

/* As configfs does: the channels' groups go before the instance */
static void f_obmf_test_free_inst(void *fi)
{
	struct f_obmf_opts *opts =
		container_of(fi, struct f_obmf_opts, func_inst);
	struct f_obmf_ch *ch, *n;

	flush_work(&opts->work);
	scoped_guard(mutex, &opts->lock)
		f_obmf_table_free(opts);
	list_for_each_entry_safe(ch, n, &opts->channels, list) {
		list_del(&ch->list);
		config_item_put(&ch->group.cg_item);
	}
	f_obmf_free_inst(fi);
}

/* mkdir @name in the instance's directory */
static struct f_obmf_ch *f_obmf_test_mkdir(struct kunit *test,
					   struct f_obmf_opts *opts,
					   const char *name)
{
	struct config_group *g;

	g = f_obmf_ch_make(&opts->func_inst.group, name);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, g);
	return container_of(g, struct f_obmf_ch, group);
}

/* The channels by number, as the first bind leaves them */
static void f_obmf_test_table(struct kunit *test, struct f_obmf_opts *opts)
{
	guard(mutex)(&opts->lock);
	KUNIT_ASSERT_EQ(test, f_obmf_table_build(opts), 0);
}

/* The memory device of the channel's auxiliary device */
static struct f_obmf_memdev *f_obmf_test_md(struct f_obmf_ch *ch)
{
	return container_of(ch->adev, struct f_obmf_memdev, adev);
}

/* The table and registers again, as a bind with the options as they are */
static void f_obmf_test_rebuild(struct kunit *test, struct f_obmf_opts *opts)
{
	guard(mutex)(&opts->lock);
	f_obmf_table_free(opts);
	KUNIT_ASSERT_EQ(test, f_obmf_table_build(opts), 0);
}

/*
 * A second memory device channel, "cart", 8 KiB read 64 bytes at a time,
 * made as memdev.<number>; the instance bound again
 */
static struct f_obmf_ch *f_obmf_test_add_ch(struct kunit *test,
					    struct f_obmf_test *t, u8 number)
{
	struct f_obmf_ch *ch;
	char name[16];

	snprintf(name, sizeof(name), "memdev.%u", number);
	ch = f_obmf_test_mkdir(test, t->opts, name);
	ch->device_size = SZ_8K;
	ch->erase_size = SZ_1K;
	ch->max_read_size = 64;
	strscpy(ch->channel_name, "cart");
	f_obmf_test_rebuild(test, t->opts);
	/* Its IN request, as a bind with two channels allocates it */
	t->obmf->in_req[F_OBMF_IN_REQS + 1] = &t->in_req[F_OBMF_IN_REQS + 1];
	scoped_guard(spinlock_irqsave, &t->opts->read_spinlock)
		f_obmf_in_put(t->obmf, &t->in_req[F_OBMF_IN_REQS + 1]);
	return ch;
}

/* The host enables @ch; no gadget device, so no auxiliary device */
static void f_obmf_test_enable(struct f_obmf_ch *ch)
{
	guard(spinlock_irqsave)(&ch->opts->read_spinlock);
	f_obmf_control(ch, F_OBMF_TEST_EN);
}

static int f_obmf_test_ep_enable(struct usb_ep *ep,
				 const struct usb_endpoint_descriptor *desc)
{
	struct f_obmf_test *t = ep->driver_data;

	return ep == &t->out_ep ? t->out_enable_err : 0;
}

/*
 * As a UDC gives the queued requests back before usb_ep_disable() returns;
 * a kept OUT request stays, its completion to be run by the case, and so
 * do the kept IN requests with @in_kept_flush
 */
static int f_obmf_test_ep_disable(struct usb_ep *ep)
{
	struct f_obmf_test *t = ep->driver_data;
	struct usb_request *req;
	int i, pass = 0;

	if (t->opts->active)
		t->disabled_selected++;
	if (ep == &t->in_ep) {
		if (t->in_kept_flush)
			return 0;
		for (i = 0; i < t->nkept; i++) {
			req = t->in_kept[i];
			req->status = -ESHUTDOWN;
			req->actual = 0;
			f_obmf_in_complete(ep, req);
		}
		t->nkept = 0;
		return 0;
	}
	for (i = 0; i < F_OBMF_OUT_REQS; i++) {
		if (!t->out_queued[i] || t->out_kept[i])
			continue;
		t->out_queued[i] = false;
		req = &t->out_req[i];
		req->status = -ESHUTDOWN;
		req->actual = 0;
		if (t->out_disable_msg) {
			memcpy(req->buf, t->out_disable_msg,
			       t->out_disable_len);
			req->status = 0;
			req->actual = t->out_disable_len;
		}
		f_obmf_out_complete(ep, req);
	}
	if (!t->drain_loop)
		return 0;
	for (i = 0; i < F_OBMF_OUT_REQS; i++) {
		if (!t->out_queued[i] || t->out_kept[i])
			continue;
		if (++pass > 2 * F_OBMF_OUT_REQS) {
			KUNIT_FAIL(t->test, "disable livelock");
			return 0;
		}
		t->out_queued[i] = false;
		req = &t->out_req[i];
		req->status = -ESHUTDOWN;
		req->actual = 0;
		f_obmf_out_complete(ep, req);
		i = -1;
	}
	return 0;
}

static struct usb_request *f_obmf_test_alloc_request(struct usb_ep *ep,
						     gfp_t gfp)
{
	struct f_obmf_test *t = ep->driver_data;

	if (++t->nalloc == t->alloc_fail_at)
		return NULL;
	return kzalloc(sizeof(struct usb_request), gfp);
}

static void f_obmf_test_free_request(struct usb_ep *ep, struct usb_request *req)
{
	kfree(req);
}

static int f_obmf_test_ep_queue(struct usb_ep *ep, struct usb_request *req,
				gfp_t gfp)
{
	return f_obmf_test_queue(ep, req);
}

/*
 * Counts the flushes; one of a disabled endpoint fails the case. With
 * @flush_gives_back, each flush ends its endpoint's kept requests with
 * -EINVAL from within the call, as a UDC may. Their completions take
 * read_spinlock: a flush under it fails the case instead of recursing,
 * where the lock shows it is held (CONFIG_SMP or CONFIG_DEBUG_SPINLOCK).
 */
static void f_obmf_test_fifo_flush(struct usb_ep *ep)
{
	struct f_obmf_test *t = ep->driver_data;
	struct usb_request *req;
	int i;

	if (!ep->enabled)
		KUNIT_FAIL(t->test, "%s flushed while disabled", ep->name);
	if (ep == &t->in_ep)
		t->flushed_in++;
	else
		t->flushed_out++;
	t->flush_requeued = t->requeued;
	if (!t->flush_gives_back)
		return;
	if (!spin_trylock(&t->opts->read_spinlock)) {
		KUNIT_FAIL(t->test, "%s flushed under read_spinlock", ep->name);
		return;
	}
	if (t->opts->active)
		t->flush_selected++;
	spin_unlock(&t->opts->read_spinlock);
	if (ep == &t->in_ep) {
		for (i = 0; i < t->nkept; i++) {
			req = t->in_kept[i];
			req->status = -EINVAL;
			req->actual = 0;
			t->flush_given++;
			f_obmf_in_complete(ep, req);
		}
		t->nkept = 0;
		return;
	}
	for (i = 0; i < F_OBMF_OUT_REQS; i++) {
		if (!t->out_kept[i])
			continue;
		t->out_queued[i] = false;
		t->out_kept[i] = false;
		req = &t->out_req[i];
		req->status = -EINVAL;
		req->actual = 0;
		t->flush_given++;
		f_obmf_out_complete(ep, req);
	}
}

static const struct usb_ep_ops f_obmf_test_ep_ops = {
	.enable = f_obmf_test_ep_enable,
	.disable = f_obmf_test_ep_disable,
	.alloc_request = f_obmf_test_alloc_request,
	.free_request = f_obmf_test_free_request,
	.queue = f_obmf_test_ep_queue,
	.fifo_flush = f_obmf_test_fifo_flush,
};

/*
 * The UDC ends OUT request @i: with @status, and @msg as its data. The
 * request is no longer at the UDC.
 */
static void f_obmf_test_out_done(struct f_obmf_test *t, int i, int status,
				 const void *msg, size_t len)
{
	struct usb_request *req = &t->out_req[i];

	t->out_queued[i] = false;
	t->out_kept[i] = false;
	if (len)
		memcpy(req->buf, msg, len);
	req->actual = len;
	req->status = status;
	f_obmf_out_complete(&t->out_ep, req);
}

/*
 * Each OUT request is in one place: at the UDC, on out_free, out_held or
 * out_cancelled
 */
static void f_obmf_test_out_places(struct kunit *test, struct f_obmf_test *t)
{
	int n[F_OBMF_OUT_REQS] = {};
	struct usb_request *req;
	int i;

	scoped_guard(spinlock_irqsave, &t->opts->read_spinlock) {
		list_for_each_entry(req, &t->obmf->out_free, list) {
			i = f_obmf_test_out_idx(t, req);
			if (i >= 0)
				n[i]++;
		}
		list_for_each_entry(req, &t->obmf->out_held, list) {
			i = f_obmf_test_out_idx(t, req);
			if (i >= 0)
				n[i]++;
		}
		list_for_each_entry(req, &t->obmf->out_cancelled, list) {
			i = f_obmf_test_out_idx(t, req);
			if (i >= 0)
				n[i]++;
		}
	}
	for (i = 0; i < F_OBMF_OUT_REQS; i++)
		KUNIT_EXPECT_EQ_MSG(test, n[i] + t->out_queued[i], 1,
				    "OUT request %d", i);
}

/*
 * As a UDC that empties the OUT endpoint by giving back its first queued
 * request with @status until none is left, taking new ones meanwhile
 * (ast_vhub_nuke() at a pull-down). After the first completion, @nuke_in
 * ends with @nuke_in_status, as an IN completion may come in the window
 * the UDC drops its lock for each completion. Returns the completions;
 * more than @bound fails the case: the UDC would never stop.
 */
static int f_obmf_test_nuke_out(struct f_obmf_test *t, int status, int bound)
{
	struct usb_request *in;
	int n = 0, i, first;

	for (;;) {
		first = -1;
		for (i = 0; i < F_OBMF_OUT_REQS; i++) {
			if (t->out_queued[i] &&
			    (first < 0 || t->out_seq[i] < t->out_seq[first]))
				first = i;
		}
		if (first < 0)
			return n;
		if (++n > bound) {
			KUNIT_FAIL(t->test,
				   "nuke livelock after %d completions", bound);
			return n;
		}
		f_obmf_test_out_done(t, first, status, NULL, 0);
		in = t->nuke_in;
		if (in) {
			t->nuke_in = NULL;
			in->status = t->nuke_in_status;
			in->actual = 0;
			f_obmf_in_complete(&t->in_ep, in);
		}
	}
}

/* No retry runs once the case's function is gone */
static void f_obmf_test_retry_end(void *data)
{
	struct f_obmf *obmf = data;

	disable_delayed_work_sync(&obmf->out_retry);
}

static struct f_obmf_test *f_obmf_test_init(struct kunit *test)
{
	struct usb_function_instance *fi;
	size_t len = F_OBMF_READ_SIZE_MAX + OBMF_HDR_LEN;
	struct f_obmf_test *t;
	int i;

	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);
	fi = f_obmf_alloc_inst();
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fi);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, f_obmf_test_free_inst,
						  fi));
	t->opts = container_of(fi, struct f_obmf_opts, func_inst);
	t->ch = f_obmf_test_mkdir(test, t->opts, "memdev.1");
	f_obmf_test_table(test, t->opts);
	t->obmf = kunit_kzalloc(test, sizeof(*t->obmf), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t->obmf);
	t->obmf->opts = t->opts;
	t->test = test;
	t->in_ep.name = "ep-in";
	t->out_ep.name = "ep-out";
	t->in_ep.ops = &f_obmf_test_ep_ops;
	t->out_ep.ops = &f_obmf_test_ep_ops;
	t->in_ep.driver_data = t;
	t->out_ep.driver_data = t;
	t->obmf->in_ep = &t->in_ep;
	t->obmf->out_ep = &t->out_ep;
	INIT_LIST_HEAD(&t->obmf->in_free);
	INIT_LIST_HEAD(&t->obmf->rd_free);
	INIT_LIST_HEAD(&t->obmf->in_ready);
	INIT_LIST_HEAD(&t->obmf->out_held);
	INIT_LIST_HEAD(&t->obmf->out_free);
	INIT_LIST_HEAD(&t->obmf->out_cancelled);
	/* As a bind leaves it: enabled */
	INIT_DELAYED_WORK(&t->obmf->out_retry, f_obmf_out_retry);
	t->obmf->retry_ms = F_OBMF_RETRY_MS;
	t->obmf->msg_len = f_obmf_transfer_size(t->opts);
	t->obmf->out_len = t->obmf->msg_len;
	for (i = 0; i < ARRAY_SIZE(t->in_req); i++) {
		t->in_req[i].buf = kunit_kzalloc(test, len, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, t->in_req[i].buf);
		t->in_req[i].context = t->obmf;
	}
	/* As the bind allocates them for the one channel */
	for (i = 0; i < F_OBMF_IN_REQS + 1; i++) {
		t->obmf->in_req[i] = &t->in_req[i];
		f_obmf_in_put(t->obmf, &t->in_req[i]);
	}
	for (i = 0; i < F_OBMF_OUT_REQS; i++) {
		t->out_req[i].buf = kunit_kzalloc(test, len, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, t->out_req[i].buf);
		t->out_req[i].context = t->obmf;
		t->obmf->out_req[i] = &t->out_req[i];
		list_add_tail(&t->out_req[i].list, &t->obmf->out_free);
	}
	t->opts->active = t->obmf;
	t->ans = kunit_kzalloc(test, len, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t->ans);
	INIT_WORK(&t->answer, f_obmf_test_answer);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test,
						  f_obmf_test_stop_answers, t));
	/* After the case's allocations: its cleanup runs before theirs */
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, f_obmf_test_retry_end,
						  t->obmf));
	test->priv = t;
	kunit_activate_static_stub(test, f_obmf_ep_queue, f_obmf_test_queue);
	return t;
}

/* A message from the host, as an OUT completion hands it over */
static int f_obmf_test_rx(struct f_obmf_test *t, u8 channel, u8 status,
			  const void *payload, size_t len)
{
	u8 buf[64];
	struct obmf_hdr *h = (void *)buf;
	int ret;

	if (WARN_ON(len > sizeof(buf) - OBMF_HDR_LEN))
		return -EINVAL;
	h->channel = channel;
	h->status = status;
	h->size = cpu_to_le16(len);
	memcpy(buf + OBMF_HDR_LEN, payload, len);
	guard(spinlock_irqsave)(&t->opts->read_spinlock);
	ret = f_obmf_rx(t->obmf, buf, OBMF_HDR_LEN + len);
	f_obmf_in_kick(t->obmf);
	return ret;
}

static void f_obmf_test_mmio_read(struct f_obmf_test *t, u8 trans, u32 addr,
				  u16 n)
{
	u8 p[8] = { trans };
	struct obmf_mmio_short_read_req *rd = (void *)(p + 1);

	rd->address = cpu_to_le32(addr);
	rd->read_length = cpu_to_le16(n);
	f_obmf_test_rx(t, 0, 0, p, sizeof(p));
}

static void f_obmf_test_mmio_write(struct f_obmf_test *t, u32 addr,
				   const u8 *data, size_t n)
{
	u8 p[64] = { OBMF_MMIO_SHORT_WRITE };
	struct obmf_mmio_short_write_req *wr = (void *)(p + 1);

	wr->address = cpu_to_le32(addr);
	memcpy(wr->data, data, n);
	f_obmf_test_rx(t, 0, 0, p, 1 + sizeof(*wr) + n);
}

/*
 * The last message is a channel 0 answer of @status: the MMIO head, with
 * transaction @trans and the reserved bits 0 (OBMF-ICP 1.0.0, 5.3, Table
 * 5), then @n bytes
 */
static void f_obmf_test_ch0_ans(struct f_obmf_test *t, u8 trans, u8 status,
				size_t n)
{
	struct kunit *test = t->test;

	KUNIT_EXPECT_EQ(test, SENT_CH(t), 0);
	KUNIT_EXPECT_EQ(test, SENT_STATUS(t), OBMF_HDR_RQRESP | status);
	KUNIT_EXPECT_EQ(test, SENT_SIZE(t), 2 + n);
	KUNIT_EXPECT_EQ(test, t->sent_len, OBMF_HDR_LEN + 2 + n);
	KUNIT_EXPECT_EQ(test, SENT_DATA(t)[0], trans);
	KUNIT_EXPECT_EQ(test, SENT_DATA(t)[1], 0);
}

#define F_OBMF_TEST_LOG_LINES 16
#define F_OBMF_TEST_LOG_LINE 160

/*
 * The kernel log lines of one device name in the running case, as the
 * console tracepoint passes them (the host suite's test_log, obmf-test.c):
 * works log too, and a static stub sees only the case's own thread. The
 * fake gadget's device is named f_obmf_test_gadget, and the stand-in
 * parent of the memory devices <case>.f_obmf_test_gadget: a line is kept
 * when it contains "@name: " anywhere, which both names give.
 */
struct f_obmf_test_log {
	raw_spinlock_t lock;
	int reg;
	char dev[48];
	unsigned int n;
	unsigned int lost;
	char line[F_OBMF_TEST_LOG_LINES][F_OBMF_TEST_LOG_LINE];
};

/* Called with interrupts off, from every printk */
static void f_obmf_test_log_probe(void *data, const char *buf, size_t len)
{
	struct f_obmf_test_log *log = data;
	unsigned long flags;

	/* No line of ours comes from NMI, which could find the lock held */
	if (in_nmi())
		return;
	raw_spin_lock_irqsave(&log->lock, flags);
	if (strnstr(buf, log->dev, len)) {
		/* @buf is not NUL-terminated */
		if (log->n < F_OBMF_TEST_LOG_LINES)
			strscpy(log->line[log->n++], buf,
				min(len + 1, sizeof(log->line[0])));
		else
			log->lost++;
	}
	raw_spin_unlock_irqrestore(&log->lock, flags);
}

static void f_obmf_test_log_end(void *data)
{
	struct f_obmf_test_log *log = data;

	unregister_trace_console(f_obmf_test_log_probe, log);
	tracepoint_synchronize_unregister();
}

/*
 * From now on, keep the lines that contain "@name: ". Without printk or
 * tracepoints there are none, and the case is skipped here, before it
 * acts: a skip later would hide its failures. A skipped case fails a
 * layout run (the scorer counts it so).
 */
static struct f_obmf_test_log *f_obmf_test_log_start(struct kunit *test,
						     const char *name)
{
	struct f_obmf_test_log *log;
	int ret;

	log = kunit_kzalloc(test, sizeof(*log), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, log);
	raw_spin_lock_init(&log->lock);
	snprintf(log->dev, sizeof(log->dev), "%s: ", name);
	if (!IS_ENABLED(CONFIG_PRINTK))
		kunit_skip(test, "needs CONFIG_PRINTK and CONFIG_TRACEPOINTS");
	log->reg = register_trace_console(f_obmf_test_log_probe, log);
	if (log->reg)
		kunit_skip(test, "needs CONFIG_PRINTK and CONFIG_TRACEPOINTS");
	ret = kunit_add_action_or_reset(test, f_obmf_test_log_end, log);
	KUNIT_ASSERT_EQ(test, ret, 0);
	return log;
}

/* Lines in @log, since f_obmf_test_log_start(), that contain @text */
static int f_obmf_test_log_lines(struct kunit *test,
				 struct f_obmf_test_log *log, const char *text)
{
	unsigned int i, lost;
	int n = 0;

	scoped_guard(raw_spinlock_irqsave, &log->lock) {
		for (i = 0; i < log->n; i++)
			if (strstr(log->line[i], text))
				n++;
		lost = log->lost;
	}
	KUNIT_ASSERT_EQ_MSG(test, lost, 0, "log lines not kept");
	return n;
}

/*
 * OBMF-ICP 1.0.0, Tables 64, 65, 74 and 87, at the text's offsets for the
 * build's layout (F_OBMF_TEST_T_*). Channel 1's header follows the table's one
 * entry. In Errata 1 (3 Dec 2026) RUNTIME_CONFIG_SUPPORTED and
 * CONFIGURATION_VALID are set at bind, and the reserved bytes read 0.
 */
static void f_obmf_test_regs(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	u32 h = F_OBMF_TEST_T_TABLE + F_OBMF_TEST_T_TABLE_ENTRY;
	u32 cfg = h + F_OBMF_TEST_T_CH_HDR_LEN;
	u32 lim = F_OBMF_TEST_T_LIMIT_HDR, vc = F_OBMF_TEST_T_VENDOR_CONFIG;
	u8 *r = t->opts->image, *hr = r + h, *cr = r + cfg;
	u32 v;

	KUNIT_ASSERT_EQ(test, t->opts->image_len, cfg + F_OBMF_TEST_T_MD_LEN);
	KUNIT_EXPECT_EQ(test, r[F_OBMF_TEST_T_VERSION_MINOR], 0x00);
	KUNIT_EXPECT_EQ(test, r[F_OBMF_TEST_T_VERSION_MAJOR], 0x01);
	v = get_unaligned_le16(r + F_OBMF_TEST_T_VENDOR_ID);
	KUNIT_EXPECT_EQ(test, v, 0xffff);
	v = get_unaligned_le16(r + F_OBMF_TEST_T_DEVICE_ID);
	KUNIT_EXPECT_EQ(test, v, 0);
	KUNIT_EXPECT_STREQ(test, (char *)r + F_OBMF_TEST_T_DEVICE_NAME,
			   "OBMF gadget");
	KUNIT_EXPECT_EQ(test, r[F_OBMF_TEST_T_NUM_OF_CHANNELS], 1);
	if (IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0)) {
		KUNIT_EXPECT_EQ(test, r[F_OBMF_TEST_T_CONFIG_STATUS], 0);
	} else {
		KUNIT_EXPECT_EQ(test, r[F_OBMF_TEST_T_E1_CH0_RESERVED], 0);
		v = get_unaligned_le16(r + F_OBMF_TEST_T_CONFIG_STATUS);
		KUNIT_EXPECT_EQ(test, v,
				F_OBMF_TEST_T_CH0_STATUS_RUNTIME_SUPPORTED |
					F_OBMF_TEST_T_CH0_STATUS_CONFIG_VALID);
		v = get_unaligned_le16(r + F_OBMF_TEST_T_CONFIG_CONTROL);
		KUNIT_EXPECT_EQ(test, v, 0);
	}
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(r + vc), 0);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(r + F_OBMF_TEST_T_TABLE), h);
	KUNIT_EXPECT_EQ(test, hr[F_OBMF_TEST_T_CHANNEL_TYPE], OBMF_TYPE_MEMDEV);
	KUNIT_EXPECT_EQ(test, hr[F_OBMF_TEST_T_CHANNEL_NUMBER], 1);
	KUNIT_EXPECT_STREQ(test, (char *)hr + F_OBMF_TEST_T_CHANNEL_NAME,
			   "memdev.1");
	KUNIT_EXPECT_EQ(test, hr[F_OBMF_TEST_T_DEVICE_ROLE],
			OBMF_ROLE_CONSUMER);
	/* HEALTH_STATUS 1 and CONFIGURATION_VALID */
	KUNIT_EXPECT_EQ(test, hr[F_OBMF_TEST_T_CH_STATUS], 0x21);
	/* Disabled until the host enables it (OBMF-ICP 1.0.0, 4.3 step 2a) */
	KUNIT_EXPECT_EQ(test, hr[F_OBMF_TEST_T_CH_CONTROL], 0);
	if (!IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0)) {
		KUNIT_EXPECT_EQ(test, hr[F_OBMF_TEST_T_E1_CH_PREFIX_RESERVED],
				0);
		/* RUNTIME_CONFIG_SUPPORTED; CHANNEL_ENABLED 0 */
		KUNIT_EXPECT_EQ(test, hr[F_OBMF_TEST_T_CH_STATUS + 1],
				F_OBMF_TEST_T_CH_STATUS_RUNTIME_SUPPORTED >> 8);
		KUNIT_EXPECT_EQ(test, hr[F_OBMF_TEST_T_CH_CONTROL + 1], 0);
		v = get_unaligned_le16(hr + F_OBMF_TEST_T_CH_RESERVED);
		KUNIT_EXPECT_EQ(test, v, 0);
	}
	KUNIT_EXPECT_EQ(test, hr[F_OBMF_TEST_T_CH_SPECIFIC_STATUS], 0x01);
	KUNIT_EXPECT_EQ(test, hr[F_OBMF_TEST_T_CH_SPECIFIC_CONTROL], 0);
	v = get_unaligned_le16(hr + F_OBMF_TEST_T_CH_MAX_REQUEST);
	KUNIT_EXPECT_EQ(test, v, 512 + lim);
	v = get_unaligned_le16(hr + F_OBMF_TEST_T_CH_MAX_RESPONSE);
	KUNIT_EXPECT_EQ(test, v, 512 + lim);
	v = get_unaligned_le32(hr + F_OBMF_TEST_T_CH_CONFIG_SIZE);
	KUNIT_EXPECT_EQ(test, v, 16);
	v = get_unaligned_le32(cr + F_OBMF_TEST_T_MD_CAPABILITIES);
	KUNIT_EXPECT_EQ(test, v, 0);
	v = get_unaligned_le32(cr + F_OBMF_TEST_T_MD_DEVICE_SIZE);
	KUNIT_EXPECT_EQ(test, v, 65536);
	v = get_unaligned_le16(cr + F_OBMF_TEST_T_MD_ERASE_SIZE);
	KUNIT_EXPECT_EQ(test, v, 4);
	v = get_unaligned_le16(cr + F_OBMF_TEST_T_MD_MAX_READ_SIZE);
	KUNIT_EXPECT_EQ(test, v, 512);
	v = get_unaligned_le16(cr + F_OBMF_TEST_T_MD_MAX_WRITE_SIZE);
	KUNIT_EXPECT_EQ(test, v, 0);
	v = get_unaligned_le16(cr + F_OBMF_TEST_T_MD_RESERVED);
	KUNIT_EXPECT_EQ(test, v, 0);

	/* Sizes in bytes; ERASE_SIZE in KB on the wire */
	t->ch->device_size = SZ_1M;
	t->ch->erase_size = SZ_1K;
	t->ch->max_read_size = 64;
	t->opts->vendor_id = 0xabcd;
	t->opts->device_id = 0x1234;
	strscpy(t->ch->channel_name, "fru");
	f_obmf_test_rebuild(test, t->opts);
	r = t->opts->image;
	hr = r + h;
	cr = r + cfg;
	v = get_unaligned_le16(r + F_OBMF_TEST_T_VENDOR_ID);
	KUNIT_EXPECT_EQ(test, v, 0xabcd);
	v = get_unaligned_le16(r + F_OBMF_TEST_T_DEVICE_ID);
	KUNIT_EXPECT_EQ(test, v, 0x1234);
	KUNIT_EXPECT_STREQ(test, (char *)hr + F_OBMF_TEST_T_CHANNEL_NAME,
			   "fru");
	v = get_unaligned_le16(hr + F_OBMF_TEST_T_CH_MAX_REQUEST);
	KUNIT_EXPECT_EQ(test, v, 64 + lim);
	v = get_unaligned_le32(cr + F_OBMF_TEST_T_MD_DEVICE_SIZE);
	KUNIT_EXPECT_EQ(test, v, SZ_1M);
	v = get_unaligned_le16(cr + F_OBMF_TEST_T_MD_ERASE_SIZE);
	KUNIT_EXPECT_EQ(test, v, 1);
	v = get_unaligned_le16(cr + F_OBMF_TEST_T_MD_MAX_READ_SIZE);
	KUNIT_EXPECT_EQ(test, v, 64);
}

static void f_obmf_test_opts_limits(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	char why[64];

	KUNIT_EXPECT_FALSE(test, f_obmf_device_size_ok(1023));
	KUNIT_EXPECT_TRUE(test, f_obmf_device_size_ok(1024));
	KUNIT_EXPECT_TRUE(test, f_obmf_device_size_ok(SZ_1M));
	KUNIT_EXPECT_FALSE(test, f_obmf_device_size_ok(SZ_1M + 1));
	KUNIT_EXPECT_FALSE(test, f_obmf_erase_size_ok(512));
	KUNIT_EXPECT_TRUE(test, f_obmf_erase_size_ok(1024));
	KUNIT_EXPECT_FALSE(test, f_obmf_erase_size_ok(3072));
	KUNIT_EXPECT_TRUE(test, f_obmf_erase_size_ok(SZ_1M));
	KUNIT_EXPECT_FALSE(test, f_obmf_erase_size_ok(SZ_2M));
	KUNIT_EXPECT_FALSE(test, f_obmf_max_read_size_ok(63));
	KUNIT_EXPECT_TRUE(test, f_obmf_max_read_size_ok(64));
	KUNIT_EXPECT_TRUE(test, f_obmf_max_read_size_ok(4096));
	KUNIT_EXPECT_FALSE(test, f_obmf_max_read_size_ok(4097));
	KUNIT_EXPECT_TRUE(test, f_obmf_id_ok(0xffff));
	KUNIT_EXPECT_FALSE(test, f_obmf_id_ok(0x10000));

	scoped_guard(mutex, &t->opts->lock) {
		KUNIT_EXPECT_NULL(test, f_obmf_opts_conflict(t->opts, why,
							     sizeof(why)));
		t->ch->device_size = 5 * SZ_1K;
		KUNIT_EXPECT_NOT_NULL(test, f_obmf_opts_conflict(t->opts, why,
								 sizeof(why)));
		t->ch->device_size = SZ_4K;
		t->ch->erase_size = SZ_8K;
		KUNIT_EXPECT_NOT_NULL(test, f_obmf_opts_conflict(t->opts, why,
								 sizeof(why)));
	}

	/* The smallest still fits a 64-byte channel 0 read, head included */
	t->ch->max_read_size = F_OBMF_READ_SIZE_MIN;
	KUNIT_EXPECT_EQ(test, f_obmf_transfer_size(t->opts), 4 + 2 + 64);
}

/* An OBMF_DEVICE_NAME of 31 bytes, the most it holds */
#define F_OBMF_TEST_N31 "0123456789abcdef0123456789abcde"

static void f_obmf_test_opts_store(struct kunit *test)
{
	static const char name31[] = F_OBMF_TEST_N31 "\n";
	static const char name32[] = F_OBMF_TEST_N31 "f";
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct config_item *item = &t->opts->func_inst.group.cg_item;
	struct config_item *ci = &t->ch->group.cg_item;
	/* A configfs page: sysfs_emit() wants one */
	char *page = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);
	struct usb_function *f;
	ssize_t ret;

	KUNIT_ASSERT_NOT_NULL(test, page);

	KUNIT_EXPECT_EQ(test, f_obmf_ch_device_size_store(ci, "2048\n", 5), 5);
	KUNIT_EXPECT_EQ(test, t->ch->device_size, 2048);
	KUNIT_EXPECT_EQ(test, f_obmf_ch_device_size_show(ci, page), 5);
	KUNIT_EXPECT_STREQ(test, page, "2048\n");
	KUNIT_EXPECT_EQ(test, f_obmf_ch_device_size_store(ci, "1000", 4),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, f_obmf_ch_erase_size_store(ci, "1536", 4),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, f_obmf_opts_vendor_id_store(item, "0xabcd", 6),
			6);
	KUNIT_EXPECT_EQ(test, f_obmf_opts_vendor_id_show(item, page), 7);
	KUNIT_EXPECT_STREQ(test, page, "0xabcd\n");
	ret = f_obmf_ch_channel_name_store(ci, "0123456789abcde\n", 16);
	KUNIT_EXPECT_EQ(test, ret, 16);
	KUNIT_EXPECT_STREQ(test, t->ch->channel_name, "0123456789abcde");
	ret = f_obmf_ch_channel_name_store(ci, "0123456789abcdef", 16);
	KUNIT_EXPECT_EQ(test, ret, -EOVERFLOW);
	KUNIT_EXPECT_EQ(test, f_obmf_opts_obmf_device_name_store(item, "x", 1),
			1);
	KUNIT_EXPECT_STREQ(test, t->opts->obmf_device_name, "x");
	/* OBMF_DEVICE_NAME holds 31 bytes and its NUL */
	ret = f_obmf_opts_obmf_device_name_store(item, name31, 32);
	KUNIT_EXPECT_EQ(test, ret, 32);
	KUNIT_EXPECT_STREQ(test, t->opts->obmf_device_name, F_OBMF_TEST_N31);
	ret = f_obmf_opts_obmf_device_name_store(item, name32, 32);
	KUNIT_EXPECT_EQ(test, ret, -EOVERFLOW);
	KUNIT_EXPECT_STREQ(test, t->opts->obmf_device_name, F_OBMF_TEST_N31);

	/* Fixed while a function of the instance exists */
	f = f_obmf_alloc(&t->opts->func_inst);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, f);
	KUNIT_EXPECT_EQ(test, t->opts->refcnt, 1);
	KUNIT_EXPECT_EQ(test, f_obmf_ch_max_read_size_store(ci, "64", 2),
			-EBUSY);
	KUNIT_EXPECT_EQ(test, f_obmf_ch_channel_name_store(ci, "y", 1), -EBUSY);
	f->free_func(f);
	KUNIT_EXPECT_EQ(test, t->opts->refcnt, 0);
	KUNIT_EXPECT_EQ(test, f_obmf_ch_max_read_size_store(ci, "64", 2), 2);
}

/* No gadget: a configuration's unbind of the instance stands in for it */
static void f_obmf_test_unregister(struct config_group *group)
{
	struct f_obmf_test *t = kunit_get_current_test()->priv;

	t->unregistered++;
	if (!t->opts->bind_count)
		return;
	scoped_guard(spinlock_irqsave, &t->opts->read_spinlock) {
		t->opts->active = NULL;
		f_obmf_reset(t->opts);
	}
	f_obmf_instance_unbind(t->opts);
}

/*
 * The groups <type>.<number>; the type one built in, the number
 * 1 to 16 and not taken, neither while the instance is in a configuration;
 * rmdir unbinds a gadget that has it in one
 */
static void f_obmf_test_groups(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct config_group *g = &t->opts->func_inst.group;
	static const struct {
		const char *name;
		int err;
	} bad[] = {
		{ "memdev", -EINVAL },
		{ "foo.1", -EINVAL },
		{ "memdev1.1", -EINVAL },
		{ "memdev.x", -EINVAL },
		{ "memdev.0", -ERANGE },
		{ "memdev.17", -ERANGE },
		{ "memdev.300", -ERANGE },
		{ "rtc.3", -EINVAL },
		{ "memdev.1", -EBUSY },
		/* Two would cut to one default name */
		{ "memdev.000000002", -EINVAL },
		{ "memdev.0000000002", -EINVAL },
	};
	struct f_obmf_ch *ch;
	struct usb_function *f;
	struct config_group *r;
	int i;

	KUNIT_EXPECT_EQ(test, t->ch->number, 1);
	KUNIT_EXPECT_PTR_EQ(test, t->ch->type, &f_obmf_memdev_type);
	KUNIT_EXPECT_STREQ(test, t->ch->channel_name, "memdev.1");
	KUNIT_EXPECT_STREQ(test, config_item_name(&t->ch->group.cg_item),
			   "memdev.1");
	for (i = 0; i < ARRAY_SIZE(bad); i++) {
		r = f_obmf_ch_make(g, bad[i].name);
		KUNIT_EXPECT_EQ_MSG(test, PTR_ERR_OR_ZERO(r), bad[i].err, "%s",
				    bad[i].name);
	}
	ch = f_obmf_test_mkdir(test, t->opts, "memdev.16");
	KUNIT_EXPECT_EQ(test, ch->number, 16);
	KUNIT_EXPECT_EQ(test, ch->device_size, F_OBMF_DEVICE_SIZE);
	KUNIT_EXPECT_EQ(test, ch->erase_size, F_OBMF_ERASE_SIZE);
	KUNIT_EXPECT_EQ(test, ch->max_read_size, F_OBMF_MAX_READ_SIZE);
	ch = f_obmf_test_mkdir(test, t->opts, "memdev.3");
	/* In number order */
	KUNIT_EXPECT_PTR_EQ(test, list_next_entry(t->ch, list), ch);

	/* rmdir with no configuration: the channel goes, nothing unbound */
	kunit_activate_static_stub(test, f_obmf_gadget_unregister,
				   f_obmf_test_unregister);
	f_obmf_ch_drop(g, &ch->group.cg_item);
	/* The longest name, the default CHANNEL_NAME whole */
	ch = f_obmf_test_mkdir(test, t->opts, "memdev.00000004");
	KUNIT_EXPECT_EQ(test, ch->number, 4);
	KUNIT_EXPECT_STREQ(test, ch->channel_name, "memdev.00000004");
	f_obmf_ch_drop(g, &ch->group.cg_item);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&t->opts->channels), 2);
	KUNIT_EXPECT_EQ(test, t->unregistered, 0);
	ch = f_obmf_test_mkdir(test, t->opts, "memdev.3");

	/* In a configuration: no mkdir; rmdir unbinds the gadget first */
	f = f_obmf_alloc(&t->opts->func_inst);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, f);
	r = f_obmf_ch_make(g, "memdev.4");
	KUNIT_EXPECT_EQ(test, PTR_ERR_OR_ZERO(r), -EBUSY);
	f_obmf_ch_drop(g, &ch->group.cg_item);
	KUNIT_EXPECT_EQ(test, t->unregistered, 1);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&t->opts->channels), 2);
	f->free_func(f);
}

/*
 * Each channel's attributes, none named role; CHANNEL_NAME
 * valid UTF-8 without control characters, as a host takes it
 */
static void f_obmf_test_ch_attrs(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct config_item *ci = &t->ch->group.cg_item;
	static const char *const names[] = { "channel_name", "device_size",
					     "erase_size", "max_read_size" };
	static const char *const refused[] = { "a\tb", "a\x7f", "\xff", "\xc3",
					       "z\xc5" };
	struct configfs_attribute **a = f_obmf_memdev_cfs_type.ct_attrs;
	ssize_t ret;
	int i;

	for (i = 0; a[i]; i++) {
		KUNIT_ASSERT_LT(test, i, ARRAY_SIZE(names));
		KUNIT_EXPECT_STREQ(test, a[i]->ca_name, names[i]);
	}
	KUNIT_EXPECT_EQ(test, i, ARRAY_SIZE(names));
	for (a = f_obmf_func_type.ct_attrs; *a; a++) {
		KUNIT_EXPECT_STRNEQ(test, (*a)->ca_name, "role");
		KUNIT_EXPECT_STRNEQ(test, (*a)->ca_name, "channel_name");
	}

	for (i = 0; i < ARRAY_SIZE(refused); i++) {
		ret = f_obmf_ch_channel_name_store(ci, refused[i],
						   strlen(refused[i]));
		KUNIT_EXPECT_EQ_MSG(test, ret, -EINVAL, "%d", i);
	}
	KUNIT_EXPECT_EQ(test, f_obmf_ch_channel_name_store(ci, "a\0b", 3),
			-EINVAL);
	KUNIT_EXPECT_STREQ(test, t->ch->channel_name, "memdev.1");
	KUNIT_EXPECT_EQ(test,
			f_obmf_ch_channel_name_store(ci, "z\xc5\xbc\n", 4), 4);
	KUNIT_EXPECT_STREQ(test, t->ch->channel_name, "z\xc5\xbc");
	KUNIT_EXPECT_EQ(test, f_obmf_ch_channel_name_store(ci, "\n", 1), 1);
	KUNIT_EXPECT_STREQ(test, t->ch->channel_name, "");
}

/* OBMF-ICP over USB 1.0, 5.1 and 5.2 */
static void f_obmf_test_descs(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, f_obmf_intf_desc.bInterfaceClass, 0xef);
	KUNIT_EXPECT_EQ(test, f_obmf_intf_desc.bInterfaceSubClass, 0x09);
	KUNIT_EXPECT_EQ(test, f_obmf_intf_desc.bInterfaceProtocol, 0x01);
	KUNIT_EXPECT_EQ(test, f_obmf_intf_desc.bNumEndpoints, 2);
	KUNIT_EXPECT_EQ(test, f_obmf_func_desc.length, 14);
	KUNIT_EXPECT_EQ(test, f_obmf_func_desc.descriptor_type, 0x24);
	KUNIT_EXPECT_EQ(test, f_obmf_func_desc.descriptor_subtype, 0x01);
	KUNIT_EXPECT_EQ(test, f_obmf_func_desc.multimessage_support, 0);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(f_obmf_func_desc.bcd_obmf_version),
			0x0100);
	KUNIT_EXPECT_EQ(test, f_obmf_func_desc.max_wr_interrupt_size, 0);
	KUNIT_EXPECT_EQ(test, f_obmf_func_desc.max_rd_interrupt_size, 0);
	KUNIT_EXPECT_EQ(test, f_obmf_fs_in_desc.bmAttributes,
			USB_ENDPOINT_XFER_BULK);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(f_obmf_ss_out_desc.wMaxPacketSize),
			1024);
}

/* Stand-ins for a gadget with three configurations */
struct f_obmf_test_cfg {
	struct usb_composite_dev cdev;
	struct usb_gadget gadget;
	struct usb_configuration c[3];
};

static struct f_obmf_test_cfg *f_obmf_test_cfg(struct kunit *test)
{
	struct f_obmf_test_cfg *g;
	int i;

	g = kunit_kzalloc(test, sizeof(*g), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, g);
	g->gadget.dev.init_name = "f_obmf_test_gadget";
	g->gadget.speed = USB_SPEED_FULL;
	g->cdev.gadget = &g->gadget;
	INIT_LIST_HEAD(&g->cdev.configs);
	for (i = 0; i < ARRAY_SIZE(g->c); i++) {
		g->c[i].cdev = &g->cdev;
		INIT_LIST_HEAD(&g->c[i].functions);
		list_add_tail(&g->c[i].list, &g->cdev.configs);
	}
	return g;
}

/* A function of @opts on @c's list, where bind finds it */
static struct usb_function *f_obmf_test_func(struct kunit *test,
					     struct f_obmf_opts *opts,
					     struct usb_configuration *c)
{
	struct f_obmf *o;

	o = kunit_kzalloc(test, sizeof(*o), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, o);
	o->opts = opts;
	o->func.bind = f_obmf_bind;
	list_add_tail(&o->func.list, &c->functions);
	return &o->func;
}

/* OBMF-ICP over USB 1.0, 5.4: one obmf function per gadget */
static void f_obmf_test_bind_check(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_test_cfg *g = f_obmf_test_cfg(test);
	struct usb_function_instance *fi;
	struct usb_function *f0, *f1, *x, *other;
	const char *why;

	/* Another kind of function beside it */
	other = kunit_kzalloc(test, sizeof(*other), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, other);
	list_add_tail(&other->list, &g->c[0].functions);
	f0 = f_obmf_test_func(test, t->opts, &g->c[0]);
	KUNIT_EXPECT_NULL(test, f_obmf_other(&g->c[0], f0));

	/* The same instance in a second configuration */
	f1 = f_obmf_test_func(test, t->opts, &g->c[1]);
	KUNIT_EXPECT_NULL(test, f_obmf_other(&g->c[1], f1));
	KUNIT_EXPECT_NULL(test, f_obmf_other(&g->c[0], f0));

	/* Another instance in a third: refused before any gadget call */
	fi = f_obmf_alloc_inst();
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fi);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, f_obmf_test_free_inst,
						  fi));
	x = f_obmf_test_func(test,
			     container_of(fi, struct f_obmf_opts, func_inst),
			     &g->c[2]);
	why = f_obmf_other(&g->c[2], x);
	KUNIT_ASSERT_NOT_NULL(test, why);
	KUNIT_EXPECT_STREQ(test, why, "one obmf instance per gadget");
	KUNIT_EXPECT_EQ(test, f_obmf_bind(&g->c[2], x), -EINVAL);
	list_del(&x->list);

	/* Two in one configuration */
	f_obmf_test_func(test, t->opts, &g->c[0]);
	why = f_obmf_other(&g->c[0], f0);
	KUNIT_ASSERT_NOT_NULL(test, why);
	KUNIT_EXPECT_STREQ(test, why, "one obmf function per configuration");
}

/*
 * A bind is refused with one line for no channel, a name two
 * channels share, and each channel's own conflict
 */
static void f_obmf_test_bind_channels(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_test_cfg *g = f_obmf_test_cfg(test);
	struct usb_function_instance *fi;
	struct f_obmf_opts *o;
	struct f_obmf_ch *ch;
	struct usb_function *f;
	const char *w;
	char why[64];

	fi = f_obmf_alloc_inst();
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fi);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, f_obmf_test_free_inst,
						  fi));
	o = container_of(fi, struct f_obmf_opts, func_inst);
	f = f_obmf_test_func(test, o, &g->c[0]);
	KUNIT_EXPECT_EQ(test, f_obmf_bind(&g->c[0], f), -EINVAL);
	scoped_guard(mutex, &o->lock)
		KUNIT_EXPECT_STREQ(test,
				   f_obmf_opts_conflict(o, why, sizeof(why)),
				   "no channel");

	ch = f_obmf_test_mkdir(test, t->opts, "memdev.2");
	guard(mutex)(&t->opts->lock);
	KUNIT_EXPECT_NULL(test,
			  f_obmf_opts_conflict(t->opts, why, sizeof(why)));
	strscpy(ch->channel_name, "memdev.1");
	KUNIT_EXPECT_STREQ(test,
			   f_obmf_opts_conflict(t->opts, why, sizeof(why)),
			   "channel name 'memdev.1' used twice");
	/* No name is no name: two of them do not clash */
	ch->channel_name[0] = 0;
	t->ch->channel_name[0] = 0;
	KUNIT_EXPECT_NULL(test,
			  f_obmf_opts_conflict(t->opts, why, sizeof(why)));
	ch->device_size = 5 * SZ_1K;
	w = f_obmf_opts_conflict(t->opts, why, sizeof(why));
	KUNIT_EXPECT_TRUE(test, str_has_prefix(w, "memdev.2: device_size "));
}

/* OBMF-ICP 1.0.0, 5.3, Tables 5, 8 and 9: the head, then the data */
static void f_obmf_test_ch0_read(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	u8 *regs = t->opts->image;

	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, 0, 64);
	KUNIT_ASSERT_EQ(test, t->nsent, 1);
	f_obmf_test_ch0_ans(t, OBMF_MMIO_SHORT_READ, 0, 64);
	KUNIT_EXPECT_MEMEQ(test, SENT_MMIO(t), regs, 64);

	/* The reserved bits [7:3] are not looked at, and answered 0 */
	f_obmf_test_mmio_read(t, 0xf8 | OBMF_MMIO_SHORT_READ,
			      F_OBMF_TEST_ST1 - 3, 32);
	f_obmf_test_ch0_ans(t, OBMF_MMIO_SHORT_READ, 0, 32);
	KUNIT_EXPECT_MEMEQ(test, SENT_MMIO(t), regs + F_OBMF_TEST_ST1 - 3, 32);

	/* Refused: the head alone */
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, F_OBMF_TEST_CFG1, 17);
	f_obmf_test_ch0_ans(t, OBMF_MMIO_SHORT_READ, OBMF_STATUS_INVALID, 0);
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, F_OBMF_TEST_END1, 1);
	f_obmf_test_ch0_ans(t, OBMF_MMIO_SHORT_READ, OBMF_STATUS_INVALID, 0);
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, 0x1000, 1);
	f_obmf_test_ch0_ans(t, OBMF_MMIO_SHORT_READ, OBMF_STATUS_INVALID, 0);
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, 0, 0);
	f_obmf_test_ch0_ans(t, OBMF_MMIO_SHORT_READ, OBMF_STATUS_INVALID, 0);
	/*
	 * The 516-byte message holds the head and 510 bytes of data: 510
	 * passes the size check and is refused 0x01 only because the space
	 * is smaller; 511 is refused 0x06
	 */
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, 0, 510);
	f_obmf_test_ch0_ans(t, OBMF_MMIO_SHORT_READ, OBMF_STATUS_INVALID, 0);
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, 0, 511);
	f_obmf_test_ch0_ans(t, OBMF_MMIO_SHORT_READ,
			    OBMF_STATUS_SIZE_UNSUPPORTED, 0);
	/* Long Read is not offered */
	f_obmf_test_mmio_read(t, 2, 0, 4);
	f_obmf_test_ch0_ans(t, 2, OBMF_STATUS_INVALID, 0);
	KUNIT_EXPECT_EQ(test, t->nsent, 9);
	KUNIT_EXPECT_EQ(test, t->opts->stats.ch0_requests, 9);
}

static u8 f_obmf_test_reg(struct f_obmf_test *t, u32 addr)
{
	guard(spinlock_irqsave)(&t->opts->read_spinlock);
	return t->opts->image[addr];
}

/* A 2-byte register of the image, as the host reads it */
static u16 f_obmf_test_reg16(struct f_obmf_test *t, u32 addr)
{
	guard(spinlock_irqsave)(&t->opts->read_spinlock);
	return get_unaligned_le16(t->opts->image + addr);
}

/* A 2-byte write of @v at @addr, little endian */
static void f_obmf_test_put16(struct f_obmf_test *t, u32 addr, u16 v)
{
	u8 b[2];

	put_unaligned_le16(v, b);
	f_obmf_test_mmio_write(t, addr, b, sizeof(b));
}

/* OBMF-ICP 1.0.0, 5.3, Tables 5, 10 and 11; 5.15, Table 65 */
static void f_obmf_test_ch0_write(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	u8 on = OBMF_CH_CONTROL_ENABLE, all = 0x1f, zero = 0;
	u8 span[8] = { 0xaa, 0xaa, 0xaa, 0xaa, 0x01, 0xaa, 0xaa, 0xaa };
	u8 before[F_OBMF_TEST_END1];

	f_obmf_test_mmio_write(t, F_OBMF_TEST_CTL1, &on, 1);
	KUNIT_ASSERT_EQ(test, t->nsent, 1);
	/* The head alone */
	f_obmf_test_ch0_ans(t, OBMF_MMIO_SHORT_WRITE, 0, 0);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CTL1), 0x01);

	/*
	 * Only CHANNEL_ENABLE reads back, cleared in Errata 1 (3 Dec 2026) by
	 * the apply or reset of the same write; a reset reports its completion
	 */
	f_obmf_test_mmio_write(t, F_OBMF_TEST_CTL1, &all, 1);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CTL1),
			F_OBMF_TEST_EN_KEPT);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x31);
	f_obmf_test_mmio_write(t, F_OBMF_TEST_CTL1, &zero, 1);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CTL1), 0);

	/* A write across CHANNEL_CONTROL changes only it */
	memcpy(before, t->opts->image, sizeof(before));
	f_obmf_test_mmio_write(t, F_OBMF_TEST_CTL1 - 4, span, sizeof(span));
	KUNIT_EXPECT_EQ(test, SENT_STATUS(t), OBMF_HDR_RQRESP);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CTL1), 0x01);
	before[F_OBMF_TEST_CTL1] = 0x01;
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CTL1 - 4),
			before[F_OBMF_TEST_CTL1 - 4]);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_SPC1), 0);

	/* MEM_DEV_CONTROL and read-only registers: taken, no effect */
	f_obmf_test_mmio_write(t, F_OBMF_TEST_H1 + OBMF_CH_SPECIFIC_CONTROL,
			       &all, 1);
	KUNIT_EXPECT_EQ(test, SENT_STATUS(t), OBMF_HDR_RQRESP);
	f_obmf_test_mmio_write(t, F_OBMF_TEST_T_DEVICE_NAME + 10, span, 4);
	KUNIT_EXPECT_EQ(test, SENT_STATUS(t), OBMF_HDR_RQRESP);
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_reg(t, F_OBMF_TEST_T_DEVICE_NAME + 10),
			before[F_OBMF_TEST_T_DEVICE_NAME + 10]);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_SPS1), 0x01);

	/* Past the end, or no data */
	f_obmf_test_mmio_write(t, F_OBMF_TEST_END1 - 4, span, 5);
	f_obmf_test_ch0_ans(t, OBMF_MMIO_SHORT_WRITE, OBMF_STATUS_INVALID, 0);
	f_obmf_test_mmio_write(t, 0x1000, span, 1);
	f_obmf_test_ch0_ans(t, OBMF_MMIO_SHORT_WRITE, OBMF_STATUS_INVALID, 0);
	f_obmf_test_mmio_write(t, F_OBMF_TEST_CTL1, span, 0);
	f_obmf_test_ch0_ans(t, OBMF_MMIO_SHORT_WRITE, OBMF_STATUS_INVALID, 0);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CTL1), 0x01);
}

/*
 * OBMF-ICP 1.0.0, 5.3, Table 5: each channel 0 answer echoes the request's
 * transaction, its reserved bits 0. Short Read: the data; Short Write
 * (here 2 read-only bytes at 0): no data; the others refused
 */
static void f_obmf_test_ch0_head(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	u8 p[5] = { OBMF_MMIO_SHORT_READ };
	u8 i;

	for (i = 0; i < 8; i++) {
		f_obmf_test_mmio_read(t, 0xf8 | i, 0, 4);
		KUNIT_ASSERT_EQ(test, t->nsent, i + 1);
		if (i == OBMF_MMIO_SHORT_READ)
			f_obmf_test_ch0_ans(t, i, 0, 4);
		else if (i == OBMF_MMIO_SHORT_WRITE)
			f_obmf_test_ch0_ans(t, i, 0, 0);
		else
			f_obmf_test_ch0_ans(t, i, OBMF_STATUS_INVALID, 0);
	}
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, 0), 0);

	/* Too short for its transaction: the transaction still echoed */
	f_obmf_test_rx(t, 0, 0, p, sizeof(p));
	f_obmf_test_ch0_ans(t, OBMF_MMIO_SHORT_READ, OBMF_STATUS_INVALID, 0);
	p[0] = OBMF_MMIO_SHORT_WRITE;
	f_obmf_test_rx(t, 0, 0, p, sizeof(p));
	f_obmf_test_ch0_ans(t, OBMF_MMIO_SHORT_WRITE, OBMF_STATUS_INVALID, 0);
	/* No transaction at all: answered with 0 */
	f_obmf_test_rx(t, 0, 0, NULL, 0);
	f_obmf_test_ch0_ans(t, 0, OBMF_STATUS_INVALID, 0);
	KUNIT_EXPECT_EQ(test, t->nsent, 11);
}

/*
 * A Short Read is answered up to the longest message, head included, and
 * a 64-byte one in every setup (OBMF-ICP 1.0.0, 3.2 item 30)
 */
static void f_obmf_test_ch0_limit(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	u8 *regs = t->opts->image;

	/* Channel 1's 84-byte messages set the limit */
	t->ch->max_read_size = 80;
	t->obmf->msg_len = f_obmf_transfer_size(t->opts);
	KUNIT_EXPECT_EQ(test, t->obmf->msg_len, 84);
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, 0, 78);
	f_obmf_test_ch0_ans(t, OBMF_MMIO_SHORT_READ, 0, 78);
	KUNIT_EXPECT_MEMEQ(test, SENT_MMIO(t), regs, 78);
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, 0, 79);
	f_obmf_test_ch0_ans(t, OBMF_MMIO_SHORT_READ,
			    OBMF_STATUS_SIZE_UNSUPPORTED, 0);

	/* Its smallest, 68-byte messages: channel 0 sets it */
	t->ch->max_read_size = F_OBMF_READ_SIZE_MIN;
	t->obmf->msg_len = f_obmf_transfer_size(t->opts);
	KUNIT_EXPECT_EQ(test, t->obmf->msg_len, 70);
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, 0, 64);
	f_obmf_test_ch0_ans(t, OBMF_MMIO_SHORT_READ, 0, 64);
	KUNIT_EXPECT_MEMEQ(test, SENT_MMIO(t), regs, 64);
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, 0, 65);
	f_obmf_test_ch0_ans(t, OBMF_MMIO_SHORT_READ,
			    OBMF_STATUS_SIZE_UNSUPPORTED, 0);
	KUNIT_EXPECT_EQ(test, t->nsent, 4);
}

/* OBMF-ICP 1.0.0, 5.1, Table 4; over USB 1.0, 6.1 */
static void f_obmf_test_rx_parse(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	u8 buf[8] = { 0, 0, 5, 0 };
	u8 cmd = OBMF_MEMDEV_READ;
	u8 on = OBMF_CH_CONTROL_ENABLE;

	/* The header's Size against the transfer */
	scoped_guard(spinlock_irqsave, &t->opts->read_spinlock) {
		KUNIT_EXPECT_EQ(test, f_obmf_rx(t->obmf, buf, 8), 0);
		KUNIT_EXPECT_EQ(test, f_obmf_rx(t->obmf, buf, 3), 0);
	}
	KUNIT_EXPECT_EQ(test, t->opts->stats.rx_malformed, 2);
	KUNIT_EXPECT_EQ(test, t->nsent, 0);

	/* A request on the consumed channel: Table 59, never answered */
	f_obmf_test_rx(t, F_OBMF_CH, 0, &cmd, 1);
	KUNIT_EXPECT_EQ(test, SENT_CH(t), F_OBMF_CH);
	KUNIT_EXPECT_EQ(test, SENT_STATUS(t),
			OBMF_HDR_RQRESP | OBMF_STATUS_INVALID);
	f_obmf_test_rx(t, 7, 0, &cmd, 1);
	KUNIT_EXPECT_EQ(test, SENT_CH(t), 7);
	KUNIT_EXPECT_EQ(test, SENT_STATUS(t),
			OBMF_HDR_RQRESP | OBMF_STATUS_UNKNOWN_CHANNEL);
	KUNIT_EXPECT_EQ(test, t->nsent, 2);

	/* Responses: none expected on channel 0 or another channel */
	f_obmf_test_rx(t, 0, OBMF_HDR_RQRESP, NULL, 0);
	f_obmf_test_rx(t, 7, OBMF_HDR_RQRESP, NULL, 0);
	KUNIT_EXPECT_EQ(test, t->opts->stats.rx_malformed, 4);
	f_obmf_test_rx(t, F_OBMF_CH, OBMF_HDR_RQRESP, NULL, 0);
	KUNIT_EXPECT_EQ(test, t->ch->stats.rx_late, 1);
	KUNIT_EXPECT_EQ(test, t->nsent, 2);

	/* No IN request free: nothing done, the caller keeps the message */
	INIT_LIST_HEAD(&t->obmf->in_free);
	KUNIT_EXPECT_EQ(test, f_obmf_test_rx(t, 0, 0, NULL, 0), -EAGAIN);
	f_obmf_test_mmio_write(t, F_OBMF_TEST_CTL1, &on, 1);
	KUNIT_EXPECT_EQ(test, t->ch->ch_control, 0);
	KUNIT_EXPECT_EQ(test, t->nsent, 2);

	/* The UDC refuses the answer: request kept, counted unless disconnected */
	list_add_tail(&t->in_req[0].list, &t->obmf->in_free);
	t->queue_err = -ESHUTDOWN;
	f_obmf_test_rx(t, 0, 0, NULL, 0);
	KUNIT_EXPECT_EQ(test, t->opts->stats.tx_errors, 0);
	t->queue_err = -EINVAL;
	f_obmf_test_rx(t, 0, 0, NULL, 0);
	KUNIT_EXPECT_EQ(test, t->opts->stats.tx_errors, 1);
	KUNIT_EXPECT_FALSE(test, list_empty(&t->obmf->in_free));
}

/* An OUT message waits for an IN request; transfer errors */
static void f_obmf_test_out_held(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct usb_request *in = &t->in_req[0];
	u8 buf[16] = { 0, 0, 8, 0, OBMF_MMIO_SHORT_READ, 0, 0, 0, 0, 0, 2, 0 };

	/*
	 * Request 0 at the UDC, request 1 refused by it, on out_free; the
	 * UDC refuses it again from request 0's completion
	 */
	scoped_guard(spinlock_irqsave, &t->opts->read_spinlock)
		list_del_init(&t->out_req[0].list);
	t->out_queued[0] = true;
	INIT_LIST_HEAD(&t->obmf->in_free);
	t->out_queue_err = -EINVAL;
	f_obmf_test_out_done(t, 0, 0, buf, 12);
	t->out_queue_err = 0;
	/* The refusal armed the retry; this case has the IN completion requeue */
	cancel_delayed_work_sync(&t->obmf->out_retry);
	KUNIT_EXPECT_EQ(test, t->opts->stats.rx_requeue_fail, 1);
	KUNIT_EXPECT_EQ(test, t->nsent, 0);
	KUNIT_EXPECT_EQ(test, t->requeued, 0);
	KUNIT_EXPECT_FALSE(test, list_empty(&t->obmf->out_held));
	f_obmf_test_out_places(test, t);

	in->status = 0;
	f_obmf_in_complete(&t->in_ep, in);
	KUNIT_EXPECT_EQ(test, t->nsent, 1);
	f_obmf_test_ch0_ans(t, OBMF_MMIO_SHORT_READ, 0, 2);
	/* The parked one, and the one the UDC had refused */
	KUNIT_EXPECT_EQ(test, t->requeued, 2);
	KUNIT_EXPECT_EQ(test, t->opts->stats.rx_requeue, 1);
	KUNIT_EXPECT_TRUE(test, list_empty(&t->obmf->out_held));
	f_obmf_test_out_places(test, t);

	/* OBMF-ICP over USB 1.0, 8.1: a broken transfer is discarded */
	f_obmf_test_out_done(t, 0, -EOVERFLOW, NULL, 0);
	KUNIT_EXPECT_EQ(test, t->opts->stats.rx_malformed, 1);
	KUNIT_EXPECT_EQ(test, t->requeued, 3);
	KUNIT_EXPECT_EQ(test, t->nsent, 1);
	/* Disabled endpoint: not queued again, kept */
	f_obmf_test_out_done(t, 0, -ESHUTDOWN, NULL, 0);
	KUNIT_EXPECT_EQ(test, t->requeued, 3);
	f_obmf_test_out_places(test, t);
	/* Not the selected interface: no data taken, kept */
	t->opts->active = NULL;
	f_obmf_test_out_done(t, 1, 0, buf, 12);
	KUNIT_EXPECT_EQ(test, t->requeued, 3);
	KUNIT_EXPECT_EQ(test, t->nsent, 1);
	f_obmf_test_out_places(test, t);
}

/*
 * The UDC completes each IN request from within the queue call: the
 * answers to the held messages go out in order through one request, and
 * no queue call is made inside another
 */
static void f_obmf_test_complete_in_queue(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf *obmf = t->obmf;
	struct usb_request *in = &t->in_req[0];
	u8 buf[2][16] = {
		{ 0, 0, 8, 0, OBMF_MMIO_SHORT_READ, 0, 0, 0, 0, 0, 2, 0 },
		{ 0, 0, 8, 0, OBMF_MMIO_SHORT_READ, 0, 0, 0, 0, 0, 3, 0 },
	};
	int i;

	/* Both OUT requests at the UDC */
	scoped_guard(spinlock_irqsave, &t->opts->read_spinlock)
		INIT_LIST_HEAD(&obmf->out_free);
	INIT_LIST_HEAD(&obmf->in_free);
	for (i = 0; i < F_OBMF_OUT_REQS; i++) {
		t->out_queued[i] = true;
		f_obmf_test_out_done(t, i, 0, buf[i], 12);
	}
	KUNIT_EXPECT_EQ(test, list_count_nodes(&obmf->out_held), 2);
	KUNIT_EXPECT_EQ(test, t->nsent, 0);

	in->status = 0;
	f_obmf_in_complete(&t->in_ep, in);
	KUNIT_EXPECT_EQ(test, t->nsent, 2);
	/* Each answer: the head and the bytes read */
	KUNIT_EXPECT_EQ(test, t->sent_size[0], 2 + 2);
	KUNIT_EXPECT_EQ(test, t->sent_size[1], 2 + 3);
	KUNIT_EXPECT_EQ(test, t->nested, 0);
	KUNIT_EXPECT_EQ(test, t->requeued, 2);
	KUNIT_EXPECT_TRUE(test, list_empty(&obmf->out_held));
	KUNIT_EXPECT_TRUE(test, list_empty(&obmf->in_ready));
	KUNIT_EXPECT_FALSE(test, obmf->in_busy);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&obmf->in_free), 1);

	/* Not the selected interface: a message waiting is not queued */
	scoped_guard(spinlock_irqsave, &t->opts->read_spinlock) {
		f_obmf_reply(obmf, 0, OBMF_STATUS_SUCCESS, NULL, 0);
		t->opts->active = NULL;
		f_obmf_in_kick(obmf);
	}
	KUNIT_EXPECT_EQ(test, t->nsent, 2);
	KUNIT_EXPECT_TRUE(test, list_empty(&obmf->in_ready));
	KUNIT_EXPECT_EQ(test, list_count_nodes(&obmf->in_free), 1);
	KUNIT_EXPECT_TRUE(test, f_obmf_in_idle(obmf));
}

static void f_obmf_test_say_parked(struct f_obmf *obmf)
{
	struct f_obmf_test *t = kunit_get_current_test()->priv;

	t->said_parked++;
}

/*
 * Host requests that wait for an IN request, as the host reads no answer:
 * each is counted, and the first to wait after none did is reported. Once
 * the host reads, they are answered; the next one to wait is reported
 * again.
 */
static void f_obmf_test_rx_parked(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_stats *s = &t->opts->stats;
	struct f_obmf *obmf = t->obmf;
	struct usb_request *in = &t->in_req[0];
	u8 buf[16] = { 0, 0, 8, 0, OBMF_MMIO_SHORT_READ, 0, 0, 0, 0, 0, 2, 0 };
	int i;

	kunit_activate_static_stub(test, f_obmf_say_parked,
				   f_obmf_test_say_parked);
	/* Both OUT requests at the UDC, no IN request free for an answer */
	scoped_guard(spinlock_irqsave, &t->opts->read_spinlock)
		INIT_LIST_HEAD(&obmf->out_free);
	INIT_LIST_HEAD(&obmf->in_free);
	for (i = 0; i < F_OBMF_OUT_REQS; i++) {
		t->out_queued[i] = true;
		f_obmf_test_out_done(t, i, 0, buf, 12);
	}
	KUNIT_EXPECT_EQ(test, list_count_nodes(&obmf->out_held), 2);
	KUNIT_EXPECT_EQ(test, t->nsent, 0);
	KUNIT_EXPECT_EQ(test, s->rx_parked, 2);
	KUNIT_EXPECT_EQ(test, t->said_parked, 1);

	in->status = 0;
	f_obmf_in_complete(&t->in_ep, in);
	KUNIT_EXPECT_TRUE(test, list_empty(&obmf->out_held));
	KUNIT_EXPECT_EQ(test, t->nsent, 2);
	KUNIT_EXPECT_EQ(test, s->rx_parked, 2);
	KUNIT_EXPECT_EQ(test, t->said_parked, 1);

	INIT_LIST_HEAD(&obmf->in_free);
	f_obmf_test_out_done(t, 0, 0, buf, 12);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&obmf->out_held), 1);
	KUNIT_EXPECT_EQ(test, s->rx_parked, 3);
	KUNIT_EXPECT_EQ(test, t->said_parked, 2);
	f_obmf_test_out_places(test, t);
}

/*
 * The interface selected at full speed: the endpoints, the OUT requests, the
 * interface reset (OBMF-ICP 1.0.0, 5.15 (p60) item 6)
 */
static void f_obmf_test_set_alt(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_test_cfg *g = f_obmf_test_cfg(test);
	struct f_obmf *obmf = t->obmf;
	u8 all = 0x1f;

	obmf->func.config = &g->c[0];
	obmf->func.fs_descriptors = f_obmf_fs_descs;
	t->in_ep.ops = &f_obmf_test_ep_ops;
	t->out_ep.ops = &f_obmf_test_ep_ops;
	t->in_ep.address = USB_DIR_IN;
	t->out_ep.address = USB_DIR_OUT;
	/* A message of a whole number of packets */
	t->ch->max_read_size = 508;
	obmf->msg_len = f_obmf_transfer_size(t->opts);
	KUNIT_ASSERT_EQ(test, obmf->msg_len, 512);

	/*
	 * The answer stays at the UDC: its completion would queue the free
	 * OUT requests, which set_alt() is to queue here
	 */
	t->hold_in = true;
	f_obmf_test_mmio_write(t, F_OBMF_TEST_CTL1, &all, 1);
	KUNIT_ASSERT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CTL1),
			F_OBMF_TEST_EN_KEPT);
	KUNIT_ASSERT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x31);
	KUNIT_EXPECT_EQ(test, f_obmf_set_alt(&obmf->func, 0, 0), 0);
	KUNIT_EXPECT_PTR_EQ(test, t->opts->active, obmf);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CTL1), 0);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x21);
	KUNIT_EXPECT_TRUE(test, t->in_ep.enabled);
	KUNIT_EXPECT_TRUE(test, t->out_ep.enabled);
	KUNIT_EXPECT_EQ(test, t->requeued, F_OBMF_OUT_REQS);

	/* Room for the zero-length packet after a full message */
	KUNIT_EXPECT_EQ(test, obmf->out_len, 576);
	KUNIT_EXPECT_EQ(test, t->out_req[0].length, 576);
	KUNIT_EXPECT_LE(test, obmf->out_len,
			round_up(obmf->msg_len + 1, SZ_1K));

	/* An alternate setting the interface lacks: refused, the interface up */
	KUNIT_EXPECT_EQ(test, f_obmf_set_alt(&obmf->func, 0, 1), -EINVAL);
	KUNIT_EXPECT_PTR_EQ(test, t->opts->active, obmf);
	KUNIT_EXPECT_TRUE(test, t->in_ep.enabled);
	KUNIT_EXPECT_TRUE(test, t->out_ep.enabled);
}

/* The channel's online count as it is now */
static unsigned int f_obmf_test_gen(struct f_obmf_ch *ch)
{
	guard(spinlock_irqsave)(&ch->opts->read_spinlock);
	return ch->gen;
}

/* One read on @ch, as by a device added at the channel's count now */
static int f_obmf_test_chunk(struct f_obmf_ch *ch, u32 addr, void *buf,
			     size_t n)
{
	return f_obmf_memdev_chunk(ch, f_obmf_test_gen(ch), addr, buf, n);
}

/* A request sent on @ch, as by a device added at the channel's count now */
static int f_obmf_test_send(struct f_obmf_ch *ch, const void *msg, size_t len,
			    void *buf, size_t n)
{
	return f_obmf_ch_send(ch, f_obmf_test_gen(ch), msg, len, buf, n);
}

/* The function selected at full speed, with the case's endpoints */
static void f_obmf_test_alt(struct kunit *test, struct f_obmf_test *t)
{
	struct f_obmf_test_cfg *g = f_obmf_test_cfg(test);

	t->obmf->func.config = &g->c[0];
	t->obmf->func.fs_descriptors = f_obmf_fs_descs;
	t->in_ep.address = USB_DIR_IN;
	t->out_ep.address = USB_DIR_OUT;
	KUNIT_ASSERT_EQ(test, f_obmf_set_alt(&t->obmf->func, 0, 0), 0);
}

static void f_obmf_test_say_set_alt(struct f_obmf *obmf, int err)
{
	struct f_obmf_test *t = kunit_get_current_test()->priv;

	t->said_set_alt++;
	t->said_set_alt_err = err;
}

/*
 * A selection whose endpoint enable fails leaves the interface down, and
 * is counted and reported once; an alternate setting the interface lacks
 * is refused before anything goes down, and is neither. The next
 * selection that works brings the interface back.
 */
static void f_obmf_test_set_alt_fails(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_stats *s = &t->opts->stats;
	struct f_obmf *obmf = t->obmf;

	kunit_activate_static_stub(test, f_obmf_say_set_alt,
				   f_obmf_test_say_set_alt);
	f_obmf_test_alt(test, t);
	KUNIT_EXPECT_EQ(test, s->set_alt_errors, 0);
	KUNIT_EXPECT_EQ(test, t->said_set_alt, 0);

	t->out_enable_err = -EBUSY;
	KUNIT_EXPECT_EQ(test, f_obmf_set_alt(&obmf->func, 0, 0), -EBUSY);
	KUNIT_EXPECT_NULL(test, t->opts->active);
	KUNIT_EXPECT_FALSE(test, t->in_ep.enabled);
	KUNIT_EXPECT_FALSE(test, t->out_ep.enabled);
	KUNIT_EXPECT_EQ(test, s->set_alt_errors, 1);
	KUNIT_EXPECT_EQ(test, t->said_set_alt, 1);
	KUNIT_EXPECT_EQ(test, t->said_set_alt_err, -EBUSY);

	KUNIT_EXPECT_EQ(test, f_obmf_set_alt(&obmf->func, 0, 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, s->set_alt_errors, 1);
	KUNIT_EXPECT_EQ(test, t->said_set_alt, 1);

	t->out_enable_err = 0;
	KUNIT_EXPECT_EQ(test, f_obmf_set_alt(&obmf->func, 0, 0), 0);
	KUNIT_EXPECT_PTR_EQ(test, t->opts->active, obmf);
	KUNIT_EXPECT_TRUE(test, t->in_ep.enabled);
	KUNIT_EXPECT_TRUE(test, t->out_ep.enabled);
	KUNIT_EXPECT_EQ(test, s->set_alt_errors, 1);
	KUNIT_EXPECT_EQ(test, t->said_set_alt, 1);
	f_obmf_test_out_places(test, t);
}

/*
 * Each OUT request is in one place. A selection while one
 * request's completion has not run queues only the other; a message parked
 * for want of an IN request at a selection is dropped and its request
 * queued once. The stand-in fails a request queued twice, and the case one
 * left in no place.
 */
static void f_obmf_test_out_owner(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf *obmf = t->obmf;
	u8 msg[12] = { 0, 0, 8, 0, OBMF_MMIO_SHORT_READ, 0, 0, 0, 0, 0, 2, 0 };

	f_obmf_test_alt(test, t);
	KUNIT_EXPECT_EQ(test, t->requeued, F_OBMF_OUT_REQS);
	f_obmf_test_out_places(test, t);

	/*
	 * Request 0's completion has not run at the next selection; it
	 * runs then, given back, and queues its request on the new setting
	 */
	t->out_kept[0] = true;
	KUNIT_ASSERT_EQ(test, f_obmf_set_alt(&obmf->func, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, t->requeued, F_OBMF_OUT_REQS + 1);
	f_obmf_test_out_places(test, t);
	f_obmf_test_out_done(t, 0, -ESHUTDOWN, NULL, 0);
	KUNIT_EXPECT_EQ(test, t->requeued, F_OBMF_OUT_REQS + 2);
	KUNIT_EXPECT_EQ(test, t->opts->stats.rx_stale, 0);
	f_obmf_test_out_places(test, t);

	/* A message waits for an IN request at a selection */
	scoped_guard(spinlock_irqsave, &t->opts->read_spinlock)
		INIT_LIST_HEAD(&obmf->in_free);
	f_obmf_test_out_done(t, 1, 0, msg, sizeof(msg));
	KUNIT_EXPECT_EQ(test, list_count_nodes(&obmf->out_held), 1);
	f_obmf_test_out_places(test, t);
	KUNIT_ASSERT_EQ(test, f_obmf_set_alt(&obmf->func, 0, 0), 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&obmf->out_held));
	KUNIT_EXPECT_TRUE(test, t->out_queued[0]);
	KUNIT_EXPECT_TRUE(test, t->out_queued[1]);
	KUNIT_EXPECT_EQ(test, t->requeued, F_OBMF_OUT_REQS + 4);
	KUNIT_EXPECT_EQ(test, t->nsent, 0);
	f_obmf_test_out_places(test, t);
}

/* The bound of f_obmf_test_nuke_out(): each request given back twice */
#define F_OBMF_TEST_NUKE_BOUND (2 * F_OBMF_OUT_REQS)

/*
 * The UDC empties the OUT endpoint with @status while the interface is
 * selected: each request comes back once and waits on out_cancelled; no
 * send, retry or IN completion queues one, and the next selection queues
 * both
 */
static void f_obmf_test_nuke_status(struct kunit *test, int status)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf *obmf = t->obmf;
	struct usb_request *in = &t->in_req[0];
	int calls;

	f_obmf_test_alt(test, t);
	KUNIT_ASSERT_EQ(test, t->requeued, F_OBMF_OUT_REQS);
	calls = t->out_calls;
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_nuke_out(t, status, F_OBMF_TEST_NUKE_BOUND),
			F_OBMF_OUT_REQS);
	KUNIT_EXPECT_EQ(test, t->out_calls, calls);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&obmf->out_cancelled),
			F_OBMF_OUT_REQS);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&obmf->out_retry));
	f_obmf_test_out_places(test, t);

	/* A send's refill, the retry and an IN completion leave them */
	scoped_guard(spinlock_irqsave, &t->opts->read_spinlock)
		f_obmf_out_refill(obmf);
	f_obmf_out_retry(&obmf->out_retry.work);
	scoped_guard(spinlock_irqsave, &t->opts->read_spinlock)
		list_del_init(&in->list);
	in->status = 0;
	f_obmf_in_complete(&t->in_ep, in);
	KUNIT_EXPECT_EQ(test, t->out_calls, calls);
	f_obmf_test_out_places(test, t);

	KUNIT_ASSERT_EQ(test, f_obmf_set_alt(&obmf->func, 0, 0), 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&obmf->out_cancelled));
	KUNIT_EXPECT_TRUE(test, t->out_queued[0]);
	KUNIT_EXPECT_TRUE(test, t->out_queued[1]);
	KUNIT_EXPECT_EQ(test, t->requeued, 2 * F_OBMF_OUT_REQS);
	f_obmf_test_out_places(test, t);
}

static void f_obmf_test_nuke_shutdown(struct kunit *test)
{
	f_obmf_test_nuke_status(test, -ESHUTDOWN);
}

static void f_obmf_test_nuke_reset(struct kunit *test)
{
	f_obmf_test_nuke_status(test, -ECONNRESET);
}

static void f_obmf_test_nuke_aborted(struct kunit *test)
{
	f_obmf_test_nuke_status(test, -ECONNABORTED);
}

/*
 * An answer's IN transfer ends with @in_status during the nuke: it queues
 * no OUT request
 */
static void f_obmf_test_nuke_in_status(struct kunit *test, int in_status)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf *obmf = t->obmf;
	int calls;

	f_obmf_test_alt(test, t);
	/* The host has not read a channel 0 answer: at the UDC */
	t->hold_in = true;
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, 0, 2);
	KUNIT_ASSERT_EQ(test, t->nkept, 1);
	t->nkept = 0;
	t->nuke_in = t->in_kept[0];
	t->nuke_in_status = in_status;
	calls = t->out_calls;
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_nuke_out(t, -ESHUTDOWN,
					     F_OBMF_TEST_NUKE_BOUND),
			F_OBMF_OUT_REQS);
	KUNIT_EXPECT_NULL(test, t->nuke_in);
	KUNIT_EXPECT_EQ(test, t->out_calls, calls);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&obmf->out_cancelled),
			F_OBMF_OUT_REQS);
	f_obmf_test_out_places(test, t);
}

static void f_obmf_test_nuke_in_reset(struct kunit *test)
{
	f_obmf_test_nuke_in_status(test, -ECONNRESET);
}

static void f_obmf_test_nuke_in_shutdown(struct kunit *test)
{
	f_obmf_test_nuke_in_status(test, -ESHUTDOWN);
}

/*
 * Request 0 is still at the UDC from the setting before when the UDC
 * empties the endpoint: it is queued again once, under the new count, and
 * comes back with the other
 */
static void f_obmf_test_nuke_stale(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf *obmf = t->obmf;
	int calls;

	f_obmf_test_alt(test, t);
	t->out_kept[0] = true;
	KUNIT_ASSERT_EQ(test, f_obmf_set_alt(&obmf->func, 0, 0), 0);
	KUNIT_ASSERT_TRUE(test, t->out_queued[0]);
	KUNIT_ASSERT_TRUE(test, t->out_queued[1]);
	KUNIT_ASSERT_NE(test, *f_obmf_out_stamp(obmf, &t->out_req[0]),
			t->opts->setting);
	calls = t->out_calls;
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_nuke_out(t, -ESHUTDOWN,
					     F_OBMF_TEST_NUKE_BOUND),
			F_OBMF_OUT_REQS + 1);
	KUNIT_EXPECT_EQ(test, t->out_calls, calls + 1);
	KUNIT_EXPECT_EQ(test, t->opts->stats.rx_stale, 0);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&obmf->out_cancelled),
			F_OBMF_OUT_REQS);
	f_obmf_test_out_places(test, t);
}

/*
 * One transfer cancelled on a selected interface: its request waits for
 * the next selection, while the other's normal completions queue it
 * again each time
 */
static void f_obmf_test_cancel_one(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf *obmf = t->obmf;
	u8 msg[12] = { 0, 0, 8, 0, OBMF_MMIO_SHORT_READ, 0, 0, 0, 0, 0, 2, 0 };
	int i;

	f_obmf_test_alt(test, t);
	f_obmf_test_out_done(t, 0, -ECONNRESET, NULL, 0);
	for (i = 0; i < 3; i++) {
		f_obmf_test_out_done(t, 1, 0, msg, sizeof(msg));
		KUNIT_EXPECT_TRUE(test, t->out_queued[1]);
	}
	KUNIT_EXPECT_EQ(test, t->nsent, 3);
	f_obmf_test_ch0_ans(t, OBMF_MMIO_SHORT_READ, 0, 2);
	f_obmf_out_retry(&obmf->out_retry.work);
	KUNIT_EXPECT_FALSE(test, t->out_queued[0]);
	KUNIT_EXPECT_EQ(test, t->requeued, F_OBMF_OUT_REQS + 3);
	f_obmf_test_out_places(test, t);

	KUNIT_ASSERT_EQ(test, f_obmf_set_alt(&obmf->func, 0, 0), 0);
	KUNIT_EXPECT_TRUE(test, t->out_queued[0]);
	KUNIT_EXPECT_TRUE(test, t->out_queued[1]);
	KUNIT_EXPECT_TRUE(test, list_empty(&obmf->out_cancelled));
	f_obmf_test_out_places(test, t);
}

/*
 * A cancelled IN transfer does not queue the OUT request the UDC refused;
 * the next IN completion that is not cancelled does
 */
static void f_obmf_test_in_cancel_refill(struct kunit *test)
{
	static const int st[] = { -ESHUTDOWN, -ECONNRESET, -ECONNABORTED };
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf *obmf = t->obmf;
	u8 msg[12] = { 0, 0, 8, 0, OBMF_MMIO_SHORT_READ, 0, 0, 0, 0, 0, 2, 0 };
	struct usb_request *in;
	int calls, i;

	f_obmf_test_alt(test, t);
	/* The answer stays at the UDC until the case ends it */
	t->hold_in = true;
	t->out_queue_err = -EINVAL;
	f_obmf_test_out_done(t, 1, 0, msg, sizeof(msg));
	t->out_queue_err = 0;
	cancel_delayed_work_sync(&obmf->out_retry);
	KUNIT_ASSERT_FALSE(test, t->out_queued[1]);
	KUNIT_ASSERT_EQ(test, list_count_nodes(&obmf->out_free), 1);
	KUNIT_ASSERT_EQ(test, t->nkept, 1);
	in = t->in_kept[0];
	t->nkept = 0;
	calls = t->out_calls;
	for (i = 0; i < ARRAY_SIZE(st); i++) {
		in->status = st[i];
		f_obmf_in_complete(&t->in_ep, in);
		KUNIT_EXPECT_EQ_MSG(test, t->out_calls, calls, "IN status %d",
				    st[i]);
		scoped_guard(spinlock_irqsave, &t->opts->read_spinlock)
			list_del_init(&in->list);
	}
	f_obmf_test_out_places(test, t);
	in->status = 0;
	f_obmf_in_complete(&t->in_ep, in);
	KUNIT_EXPECT_EQ(test, t->out_calls, calls + 1);
	KUNIT_EXPECT_TRUE(test, t->out_queued[1]);
	f_obmf_test_out_places(test, t);
}

/*
 * A selection and a disable deselect the interface before they disable
 * the endpoints, so that the completions the disables run queue nothing,
 * on a UDC that keeps taking requests until its endpoint is empty
 */
static void f_obmf_test_disable_order(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf *obmf = t->obmf;

	f_obmf_test_alt(test, t);
	t->drain_loop = true;
	/* An answer the host has not read: at the UDC */
	t->hold_in = true;
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, 0, 2);
	KUNIT_ASSERT_EQ(test, t->nkept, 1);
	KUNIT_ASSERT_EQ(test, f_obmf_set_alt(&obmf->func, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, t->disabled_selected, 0);
	KUNIT_EXPECT_EQ(test, t->nkept, 0);
	KUNIT_EXPECT_TRUE(test, t->out_queued[0]);
	KUNIT_EXPECT_TRUE(test, t->out_queued[1]);
	KUNIT_EXPECT_EQ(test, t->requeued, 2 * F_OBMF_OUT_REQS);
	f_obmf_test_out_places(test, t);

	f_obmf_disable(&obmf->func);
	KUNIT_EXPECT_EQ(test, t->disabled_selected, 0);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&obmf->out_free),
			F_OBMF_OUT_REQS);
	KUNIT_EXPECT_EQ(test, t->requeued, 2 * F_OBMF_OUT_REQS);
	f_obmf_test_out_places(test, t);
	KUNIT_ASSERT_EQ(test, f_obmf_set_alt(&obmf->func, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, t->requeued, 3 * F_OBMF_OUT_REQS);
	f_obmf_test_out_places(test, t);
}

/* In for f_obmf_in_queue(), once: a selection in the sender's window */
static int f_obmf_test_in_window(struct f_obmf *obmf, struct usb_request *req,
				 unsigned int setting)
{
	struct kunit *test = kunit_get_current_test();

	kunit_deactivate_static_stub(test, f_obmf_in_queue);
	KUNIT_EXPECT_EQ(test, f_obmf_set_alt(&obmf->func, 0, 0), 0);
	return f_obmf_in_queue(obmf, req, setting);
}

/*
 * A message is queued only on the interface setting it was built
 * for, and only data of the current setting is answered. A selection in
 * the window between a message's build and its queue call: neither a read
 * nor a channel 0 answer is queued, the read ends -ENODEV, and the next goes
 * out on the new setting. One after the queue call: the UDC gives the read
 * back. An OUT completion of the setting before, run once the new one is
 * up: no data taken, its request queued again. The FIFOs are flushed after
 * the enable, before the OUT requests are queued.
 */
static void f_obmf_test_queue_window(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf *obmf = t->obmf;
	struct f_obmf_ch *ch = t->ch;
	u8 msg[12] = { 0, 0, 8, 0, OBMF_MMIO_SHORT_READ, 0, 0, 0, 0, 0, 2, 0 };
	u8 rd[1 + sizeof(struct obmf_memdev_req)] = { OBMF_MEMDEV_READ };
	u8 buf[4];
	int nsent;

	f_obmf_test_alt(test, t);
	KUNIT_EXPECT_EQ(test, t->flushed_in, 1);
	KUNIT_EXPECT_EQ(test, t->flushed_out, 1);
	KUNIT_EXPECT_EQ(test, t->flush_requeued, 0);
	KUNIT_EXPECT_EQ(test, t->requeued, F_OBMF_OUT_REQS);

	f_obmf_test_enable(ch);
	t->mode = F_OBMF_TEST_DATA;
	nsent = t->nsent;
	kunit_activate_static_stub(test, f_obmf_in_queue,
				   f_obmf_test_in_window);
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 0, buf, 4), -ENODEV);
	KUNIT_EXPECT_EQ(test, t->nsent, nsent);
	KUNIT_EXPECT_FALSE(test, ch->held);
	KUNIT_EXPECT_EQ(test, t->flushed_out, 2);
	f_obmf_test_enable(ch);
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 8, buf, 4), 0);
	KUNIT_EXPECT_EQ(test, buf[0], 8);
	KUNIT_EXPECT_EQ(test, t->nsent, nsent + 1);

	nsent = t->nsent;
	kunit_activate_static_stub(test, f_obmf_in_queue,
				   f_obmf_test_in_window);
	f_obmf_test_out_done(t, 0, 0, msg, sizeof(msg));
	KUNIT_EXPECT_EQ(test, t->nsent, nsent);
	KUNIT_EXPECT_EQ(test, t->opts->stats.ch0_requests, 1);
	f_obmf_test_out_places(test, t);
	f_obmf_test_out_done(t, 1, 0, msg, sizeof(msg));
	KUNIT_EXPECT_EQ(test, t->nsent, nsent + 1);

	/* The reset after the queue call */
	t->hold_in = true;
	t->mode = F_OBMF_TEST_SILENT;
	f_obmf_test_enable(ch);
	KUNIT_ASSERT_EQ(test, f_obmf_test_send(ch, rd, sizeof(rd), buf, 4), 0);
	KUNIT_EXPECT_EQ(test, t->nkept, 1);
	KUNIT_ASSERT_EQ(test, f_obmf_set_alt(&obmf->func, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, t->nkept, 0);
	KUNIT_EXPECT_TRUE(test, ch->rd_done);
	KUNIT_EXPECT_EQ(test, ch->rd_err, -ENODEV);
	KUNIT_EXPECT_NULL(test, ch->rd_req);
	KUNIT_EXPECT_FALSE(test, ch->held);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&obmf->rd_free), 1);
	t->hold_in = false;

	/* An OUT completion of the setting before, after the new one is up */
	t->out_kept[0] = true;
	KUNIT_ASSERT_EQ(test, f_obmf_set_alt(&obmf->func, 0, 0), 0);
	nsent = t->nsent;
	f_obmf_test_out_done(t, 0, 0, msg, sizeof(msg));
	KUNIT_EXPECT_EQ(test, t->opts->stats.rx_stale, 1);
	KUNIT_EXPECT_EQ(test, t->opts->stats.ch0_requests, 2);
	KUNIT_EXPECT_EQ(test, t->nsent, nsent);
	KUNIT_EXPECT_TRUE(test, t->out_queued[0]);
	f_obmf_test_out_places(test, t);
	KUNIT_EXPECT_EQ(test, t->flushed_in, t->flushed_out);
}

/* Waits up to @ms for *@v to reach @n; false if it did not */
static bool f_obmf_test_reach(unsigned long *v, unsigned long n, int ms)
{
	for (; ms > 0; ms -= 5) {
		if (READ_ONCE(*v) >= n)
			return true;
		usleep_range(5000, 6000);
	}
	return READ_ONCE(*v) >= n;
}

static void f_obmf_test_say_retry(struct f_obmf *obmf)
{
	struct f_obmf_test *t = kunit_get_current_test()->priv;

	t->said_retry++;
}

/*
 * The OUT retry: both OUT requests refused, no channel online, no
 * traffic. The retry queues them once the UDC takes them, with no
 * selection; the refusals meanwhile are counted. Its delay doubles from
 * 10 ms to 1 s, where it reports once, then to 60 s. A run that starts
 * after a disable does nothing and does not arm again.
 */
static void f_obmf_test_out_retry(struct kunit *test)
{
	static const unsigned int next[] = { 20,    40,	   80,	  160,	320,
					     640,   1000,  2000,  4000, 8000,
					     16000, 32000, 60000, 60000 };
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_opts *opts = t->opts;
	struct f_obmf *obmf = t->obmf;
	unsigned long fails;
	int i, n;

	kunit_activate_static_stub(test, f_obmf_say_retry,
				   f_obmf_test_say_retry);
	t->out_queue_err = -EIO;
	f_obmf_test_alt(test, t);
	KUNIT_EXPECT_EQ(test, opts->stats.tx_errors, 2);
	KUNIT_EXPECT_TRUE(test, f_obmf_test_reach(&opts->stats.rx_requeue_fail,
						  4, 2000));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(obmf->retry_said));
	t->out_queue_err = 0;
	KUNIT_EXPECT_TRUE(test,
			  f_obmf_test_reach(&opts->stats.rx_requeue, 2, 3000));
	cancel_delayed_work_sync(&obmf->out_retry);
	KUNIT_EXPECT_EQ(test, t->requeued, 2);
	KUNIT_EXPECT_EQ(test, obmf->retry_ms, F_OBMF_RETRY_MS);
	f_obmf_test_out_places(test, t);

	/* The delays, the runs made by hand */
	t->out_queue_err = -EIO;
	f_obmf_test_out_done(t, 0, -EPROTO, NULL, 0);
	cancel_delayed_work_sync(&obmf->out_retry);
	f_obmf_test_out_done(t, 1, -EPROTO, NULL, 0);
	cancel_delayed_work_sync(&obmf->out_retry);
	KUNIT_EXPECT_EQ(test, obmf->retry_ms, F_OBMF_RETRY_MS);
	fails = opts->stats.rx_requeue_fail;
	for (i = 0; i < ARRAY_SIZE(next); i++) {
		f_obmf_out_retry(&obmf->out_retry.work);
		KUNIT_EXPECT_TRUE(test, delayed_work_pending(&obmf->out_retry));
		cancel_delayed_work_sync(&obmf->out_retry);
		KUNIT_EXPECT_EQ(test, obmf->retry_ms, next[i]);
		KUNIT_EXPECT_EQ(test, obmf->retry_said, next[i] >= 1000);
		KUNIT_EXPECT_EQ(test, t->said_retry, next[i] >= 1000);
	}
	KUNIT_EXPECT_EQ(test, opts->stats.rx_requeue_fail,
			fails + 2 * ARRAY_SIZE(next));

	/* Armed, then a disable; a run started then does nothing */
	f_obmf_out_retry(&obmf->out_retry.work);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&obmf->out_retry));
	f_obmf_disable(&obmf->func);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&obmf->out_retry));
	t->out_queue_err = 0;
	n = t->out_calls;
	f_obmf_out_retry(&obmf->out_retry.work);
	KUNIT_EXPECT_EQ(test, t->out_calls, n);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&obmf->out_retry));
}

static const struct usb_gadget_ops f_obmf_test_gadget_ops = {};

/* @g's gadget with the case's two endpoints, for a bind */
static void f_obmf_test_eps(struct f_obmf_test *t, struct f_obmf_test_cfg *g)
{
	g->gadget.ops = &f_obmf_test_gadget_ops;
	INIT_LIST_HEAD(&g->gadget.ep_list);
	INIT_LIST_HEAD(&g->cdev.gstrings);
	t->in_ep.caps.type_bulk = true;
	t->in_ep.caps.dir_in = true;
	t->in_ep.maxpacket_limit = 512;
	t->out_ep.caps.type_bulk = true;
	t->out_ep.caps.dir_out = true;
	t->out_ep.maxpacket_limit = 512;
	list_add_tail(&t->in_ep.ep_list, &g->gadget.ep_list);
	list_add_tail(&t->out_ep.ep_list, &g->gadget.ep_list);
}

/*
 * As the composite layer before each configuration's binds. The reset
 * clears the endpoints' driver_data, through which the stand-ins find the
 * case.
 */
static void f_obmf_test_rebind(struct f_obmf_test *t, struct f_obmf_test_cfg *g)
{
	usb_ep_autoconfig_reset(&g->gadget);
	t->in_ep.driver_data = t;
	t->out_ep.driver_data = t;
	g->c[0].next_interface_id = 0;
}

/* The strings each bind attached, as the composite layer frees them */
static void f_obmf_test_strings_free(void *data)
{
	struct usb_composite_dev *cdev = data;
	struct usb_gadget_string_container *uc, *n;

	list_for_each_entry_safe(uc, n, &cdev->gstrings, list) {
		list_del(&uc->list);
		kfree(uc);
	}
}

static void f_obmf_test_free_func(void *data)
{
	struct usb_function *f = data;

	f->free_func(f);
}

static void f_obmf_test_retry_on(struct f_obmf *obmf)
{
	struct f_obmf_test *t = kunit_get_current_test()->priv;

	t->retry_on++;
	enable_delayed_work(&obmf->out_retry);
}

static void f_obmf_test_retry_off(struct f_obmf *obmf)
{
	struct f_obmf_test *t = kunit_get_current_test()->priv;

	t->retry_off++;
	disable_delayed_work_sync(&obmf->out_retry);
}

/*
 * OUT requests the UDC ends with data inside set_alt's disable hold
 * messages of the setting before. None is read, and none is queued before
 * the FIFOs are flushed.
 */
static void f_obmf_test_out_disable_data(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	u8 msg[12] = { 0, 0, 8, 0, OBMF_MMIO_SHORT_READ, 0, 0, 0, 0, 0, 2, 0 };
	int requeued, nsent;

	f_obmf_test_alt(test, t);
	KUNIT_ASSERT_EQ(test, t->requeued, F_OBMF_OUT_REQS);
	t->out_disable_msg = msg;
	t->out_disable_len = sizeof(msg);
	requeued = t->requeued;
	nsent = t->nsent;
	KUNIT_ASSERT_EQ(test, f_obmf_set_alt(&t->obmf->func, 0, 0), 0);
	t->out_disable_msg = NULL;
	KUNIT_EXPECT_EQ(test, t->flush_requeued, requeued);
	KUNIT_EXPECT_EQ(test, t->requeued, requeued + F_OBMF_OUT_REQS);
	KUNIT_EXPECT_EQ(test, t->opts->stats.ch0_requests, 0);
	KUNIT_EXPECT_EQ(test, t->nsent, nsent);
}

/*
 * A UDC that gives a request back from within its flush: the OUT request
 * kept across the disable ends -EINVAL there. The flush runs outside
 * read_spinlock with the interface not selected, so the completion puts
 * the request back on its list uncounted, as a cancelled one, and
 * set_alt() queues it once on the new setting.
 */
static void f_obmf_test_flush_gives_back(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_opts *opts = t->opts;
	int requeued;

	f_obmf_test_alt(test, t);
	KUNIT_ASSERT_EQ(test, t->requeued, F_OBMF_OUT_REQS);
	t->out_kept[0] = true;
	t->flush_gives_back = true;
	requeued = t->requeued;
	KUNIT_ASSERT_EQ(test, f_obmf_set_alt(&t->obmf->func, 0, 0), 0);
	t->flush_gives_back = false;
	KUNIT_EXPECT_EQ(test, t->flush_given, 1);
	KUNIT_EXPECT_EQ(test, t->flush_selected, 0);
	KUNIT_EXPECT_EQ(test, t->flush_requeued, requeued);
	KUNIT_EXPECT_EQ(test, t->requeued, requeued + F_OBMF_OUT_REQS);
	KUNIT_EXPECT_TRUE(test, t->out_queued[0]);
	KUNIT_EXPECT_EQ(test, *f_obmf_out_stamp(t->obmf, &t->out_req[0]),
			opts->setting);
	KUNIT_EXPECT_EQ(test, opts->stats.rx_malformed, 0);
	KUNIT_EXPECT_EQ(test, opts->stats.rx_stale, 0);
	f_obmf_test_out_places(test, t);
}

/*
 * The same with an IN request: a channel 0 answer the UDC kept across the
 * disable ends -EINVAL in the flush. Its completion puts it back on its
 * list and counts it in tx_errors, as any transfer that did not finish;
 * nothing is sent.
 */
static void f_obmf_test_flush_gives_back_in(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_opts *opts = t->opts;
	size_t nfree;
	int nsent;

	f_obmf_test_alt(test, t);
	nfree = list_count_nodes(&t->obmf->in_free);
	t->hold_in = true;
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, 0, 4);
	KUNIT_ASSERT_EQ(test, t->nkept, 1);
	KUNIT_ASSERT_EQ(test, list_count_nodes(&t->obmf->in_free), nfree - 1);
	nsent = t->nsent;
	t->in_kept_flush = true;
	t->flush_gives_back = true;
	KUNIT_ASSERT_EQ(test, f_obmf_set_alt(&t->obmf->func, 0, 0), 0);
	t->flush_gives_back = false;
	t->in_kept_flush = false;
	t->hold_in = false;
	KUNIT_EXPECT_EQ(test, t->flush_given, 1);
	KUNIT_EXPECT_EQ(test, t->flush_selected, 0);
	KUNIT_EXPECT_EQ(test, t->nkept, 0);
	KUNIT_EXPECT_EQ(test, opts->stats.tx_errors, 1);
	KUNIT_EXPECT_EQ(test, opts->stats.tx_cancels, 0);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&t->obmf->in_free), nfree);
	KUNIT_EXPECT_EQ(test, t->nsent, nsent);
	f_obmf_test_out_places(test, t);
}

/*
 * The back-off starts again once the pool is whole, whoever heals it: here
 * the refill every completion and send runs, not a retry run. A refusal
 * after it arms the retry at F_OBMF_RETRY_MS, not at the cap.
 */
static void f_obmf_test_retry_heal(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf *obmf = t->obmf;
	unsigned long left;
	int i;

	t->out_queue_err = -EIO;
	f_obmf_test_alt(test, t);
	cancel_delayed_work_sync(&obmf->out_retry);
	for (i = 0; i < 16; i++) {
		f_obmf_out_retry(&obmf->out_retry.work);
		cancel_delayed_work_sync(&obmf->out_retry);
	}
	KUNIT_EXPECT_EQ(test, obmf->retry_ms, F_OBMF_RETRY_MAX_MS);

	/* The UDC takes requests again; a completion's refill heals the pool */
	t->out_queue_err = 0;
	scoped_guard(spinlock_irqsave, &t->opts->read_spinlock)
		f_obmf_out_refill(obmf);
	KUNIT_EXPECT_TRUE(test, list_empty(&obmf->out_free));
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&obmf->out_retry));

	/* A later refusal of one request */
	t->out_queue_err = -EIO;
	f_obmf_test_out_done(t, 0, -EPROTO, NULL, 0);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&obmf->out_retry));
	left = obmf->out_retry.timer.expires - jiffies;
	KUNIT_EXPECT_EQ(test, obmf->retry_ms, F_OBMF_RETRY_MS);
	KUNIT_EXPECT_LE(test, left, msecs_to_jiffies(100));
	cancel_delayed_work_sync(&obmf->out_retry);
	t->out_queue_err = 0;
}

/*
 * The OUT retry's life: bind, unbind, bind again, a bind that fails
 * with its request pool allocated in part, then a bind; the retry's enables
 * and disables are counted at each step: one more enable while bound, as
 * many once unbound or after the failed bind. An unbind with the retry
 * pending leaves nothing pending, and no queue call follows it.
 */
static void f_obmf_test_retry_pair(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_test_cfg *g = f_obmf_test_cfg(test);
	struct usb_composite_dev *cdev = &g->cdev;
	struct usb_function_instance *fi;
	struct f_obmf_opts *o;
	struct usb_function *f;
	struct f_obmf *obmf;
	int i, n;

	f_obmf_test_eps(t, g);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, f_obmf_test_strings_free,
						  cdev));
	fi = f_obmf_alloc_inst();
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fi);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, f_obmf_test_free_inst,
						  fi));
	o = container_of(fi, struct f_obmf_opts, func_inst);
	f_obmf_test_mkdir(test, o, "memdev.1");
	f = f_obmf_alloc(fi);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, f);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, f_obmf_test_free_func,
						  f));
	obmf = func_to_obmf(f);
	kunit_activate_static_stub(test, f_obmf_retry_on, f_obmf_test_retry_on);
	kunit_activate_static_stub(test, f_obmf_retry_off,
				   f_obmf_test_retry_off);

	for (i = 0; i < 2; i++) {
		f_obmf_test_rebind(t, g);
		KUNIT_ASSERT_EQ(test, f_obmf_bind(&g->c[0], f), 0);
		KUNIT_EXPECT_EQ(test, t->retry_on, t->retry_off + 1);
		f_obmf_unbind(&g->c[0], f);
		KUNIT_EXPECT_EQ(test, t->retry_on, t->retry_off);
	}

	f_obmf_test_rebind(t, g);
	t->alloc_fail_at = t->nalloc + F_OBMF_IN_REQS + 2;
	KUNIT_EXPECT_EQ(test, f_obmf_bind(&g->c[0], f), -ENOMEM);
	t->alloc_fail_at = 0;
	KUNIT_EXPECT_EQ(test, t->retry_on, 2);
	KUNIT_EXPECT_EQ(test, t->retry_on, t->retry_off);

	f_obmf_test_rebind(t, g);
	KUNIT_ASSERT_EQ(test, f_obmf_bind(&g->c[0], f), 0);
	KUNIT_EXPECT_EQ(test, t->retry_on, t->retry_off + 1);
	f->config = &g->c[0];
	t->out_queue_err = -EIO;
	KUNIT_ASSERT_EQ(test, f_obmf_set_alt(f, 0, 0), 0);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&obmf->out_retry));
	f_obmf_unbind(&g->c[0], f);
	KUNIT_EXPECT_EQ(test, t->retry_on, t->retry_off);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&obmf->out_retry));
	t->out_queue_err = 0;
	n = t->out_calls;
	msleep(5 * F_OBMF_RETRY_MS);
	KUNIT_EXPECT_EQ(test, t->out_calls, n);
}

/*
 * OBMF-ICP over USB 1.0, 5.2: each bind writes both transfer sizes of
 * the functional descriptor, the largest channel's message, header
 * included, and at least 4 + 2 + 64 bytes, on each side of that floor and
 * at the largest max_read_size; with three channels, the largest one's
 * whether it comes first, in the middle or last
 */
static void f_obmf_test_bind_sizes(struct kunit *test)
{
	static const u16 read_size[] = { 64, 65, 66, 67, 512, 4096 };
	static const u16 want[] = { 70, 70, 70, 71, 516, 4100 };
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_test_cfg *g = f_obmf_test_cfg(test);
	struct usb_composite_dev *cdev = &g->cdev;
	struct usb_function_instance *fi;
	struct f_obmf_opts *o;
	struct usb_function *f;
	struct f_obmf_ch *ch, *ch2, *ch3;
	u16 wr, rd;
	int i, ret;

	f_obmf_test_eps(t, g);
	ret = kunit_add_action_or_reset(test, f_obmf_test_strings_free, cdev);
	KUNIT_ASSERT_EQ(test, ret, 0);
	fi = f_obmf_alloc_inst();
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fi);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, f_obmf_test_free_inst,
						  fi));
	o = container_of(fi, struct f_obmf_opts, func_inst);
	ch = f_obmf_test_mkdir(test, o, "memdev.1");
	/* Below the floor: the sizes are channel 1's until the last rows */
	ch2 = f_obmf_test_mkdir(test, o, "memdev.2");
	ch2->max_read_size = 64;
	ch3 = f_obmf_test_mkdir(test, o, "memdev.3");
	ch3->max_read_size = 64;
	f = f_obmf_alloc(fi);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, f);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, f_obmf_test_free_func,
						  f));
	kunit_activate_static_stub(test, f_obmf_retry_on, f_obmf_test_retry_on);
	kunit_activate_static_stub(test, f_obmf_retry_off,
				   f_obmf_test_retry_off);

	for (i = 0; i < ARRAY_SIZE(read_size); i++) {
		ch->max_read_size = read_size[i];
		f_obmf_func_desc.max_wr_transfer_size = 0;
		f_obmf_func_desc.max_rd_transfer_size = 0;
		f_obmf_test_rebind(t, g);
		KUNIT_ASSERT_EQ(test, f_obmf_bind(&g->c[0], f), 0);
		wr = le16_to_cpu(f_obmf_func_desc.max_wr_transfer_size);
		rd = le16_to_cpu(f_obmf_func_desc.max_rd_transfer_size);
		KUNIT_EXPECT_EQ_MSG(test, wr, want[i], "max_read_size %u",
				    read_size[i]);
		KUNIT_EXPECT_EQ_MSG(test, rd, want[i], "max_read_size %u",
				    read_size[i]);
		f_obmf_unbind(&g->c[0], f);
	}

	for (i = 0; i < 3; i++) {
		ch->max_read_size = i == 0 ? 4096 : 64;
		ch2->max_read_size = i == 1 ? 4096 : 64;
		ch3->max_read_size = i == 2 ? 4096 : 64;
		f_obmf_func_desc.max_wr_transfer_size = 0;
		f_obmf_func_desc.max_rd_transfer_size = 0;
		f_obmf_test_rebind(t, g);
		KUNIT_ASSERT_EQ(test, f_obmf_bind(&g->c[0], f), 0);
		wr = le16_to_cpu(f_obmf_func_desc.max_wr_transfer_size);
		rd = le16_to_cpu(f_obmf_func_desc.max_rd_transfer_size);
		KUNIT_EXPECT_EQ_MSG(test, wr, 4100, "4096 on channel %d",
				    i + 1);
		KUNIT_EXPECT_EQ_MSG(test, rd, 4100, "4096 on channel %d",
				    i + 1);
		f_obmf_unbind(&g->c[0], f);
	}
}

/* The OUT buffers hold the OUT request at every bulk packet size */
static void f_obmf_test_out_bufs(struct kunit *test)
{
	static const u16 mps[] = { 8, 64, 512, 1024 };
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct usb_endpoint_descriptor desc = f_obmf_fs_out_desc;
	struct f_obmf *obmf = t->obmf;
	int i;

	t->in_ep.ops = &f_obmf_test_ep_ops;
	t->out_ep.ops = &f_obmf_test_ep_ops;
	t->out_ep.desc = &desc;
	/* A message of a whole number of packets at every size */
	t->ch->max_read_size = 1020;
	obmf->msg_len = f_obmf_transfer_size(t->opts);
	KUNIT_EXPECT_EQ(test, f_obmf_alloc_reqs(obmf), 0);
	for (i = 0; i < ARRAY_SIZE(mps) && obmf->out_req[1]; i++) {
		desc.wMaxPacketSize = cpu_to_le16(mps[i]);
		KUNIT_EXPECT_GE(test, ksize(obmf->out_req[1]->buf),
				usb_ep_align(&t->out_ep, obmf->msg_len + 1));
	}
	f_obmf_free_reqs(obmf);
}

/* OBMF-ICP 1.0.0, 5.15 (p60) item 6: a reset discards the host's writes */
static void f_obmf_test_disable(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	u8 all = 0x1f;

	f_obmf_test_mmio_write(t, F_OBMF_TEST_CTL1, &all, 1);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CTL1),
			F_OBMF_TEST_EN_KEPT);
	/* The endpoints were never enabled: usb_ep_disable() returns at once */
	f_obmf_disable(&t->obmf->func);
	KUNIT_EXPECT_NULL(test, t->opts->active);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CTL1), 0);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x21);
}

/* The host disables the channel, if it is still bound */
static void f_obmf_test_offline(void *data)
{
	struct f_obmf_test *t = data;

	scoped_guard(spinlock_irqsave, &t->opts->read_spinlock) {
		if (f_obmf_ch_get(t->opts, t->ch->number))
			f_obmf_control(t->ch, F_OBMF_TEST_OFF);
	}
	flush_work(&t->opts->work);
}

static void f_obmf_test_put_md(void *data)
{
	struct f_obmf_memdev *md = data;

	put_device(&md->adev.dev);
}

/*
 * The host enables the channel; a gadget's device stands for the parent.
 * The case holds the memory device, as its driver would until its remove.
 */
static void f_obmf_test_online(struct kunit *test, struct f_obmf_test *t)
{
	struct device *parent;

	parent = kunit_device_register(test, "f_obmf_test_gadget");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);
	t->opts->parent = parent;
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, f_obmf_test_offline,
						  t));
	scoped_guard(spinlock_irqsave, &t->opts->read_spinlock)
		f_obmf_control(t->ch, F_OBMF_TEST_EN);
	flush_work(&t->opts->work);
	KUNIT_ASSERT_NOT_NULL(test, t->ch->adev);
	t->md = f_obmf_test_md(t->ch);
	get_device(&t->md->adev.dev);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, f_obmf_test_put_md,
						  t->md));
}

static int f_obmf_test_read(struct f_obmf_test *t, int mode, u32 off, void *buf,
			    size_t n)
{
	t->mode = mode;
	return f_obmf_memdev_read(t->md, off, buf, n);
}

static int f_obmf_test_is_md(struct device *dev, const void *data)
{
	return str_has_prefix(dev_name(dev), "usb_f_obmf.memdev.");
}

/* A memory device's auxiliary device under the gadget's, if one exists */
static struct device *f_obmf_test_find_md(struct device *parent)
{
	return device_find_child(parent, NULL, f_obmf_test_is_md);
}

/*
 * The memory device while online: its auxiliary device and what it
 * carries, the read op and its errnos; gone offline, back online
 */
static void f_obmf_test_memdev(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_opts *opts = t->opts;
	struct f_obmf_ch *ch = t->ch;
	u8 *buf = kunit_kzalloc(test, 1000, GFP_KERNEL);
	struct device *dev;
	int i, ret;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	f_obmf_test_online(test, t);
	/* "usb_f_obmf.memdev.<n>" under the gadget's device "gadget.<n>" */
	dev = f_obmf_test_find_md(opts->parent);
	KUNIT_ASSERT_NOT_NULL(test, dev);
	KUNIT_EXPECT_PTR_EQ(test, dev, &t->md->adev.dev);
	put_device(dev);
	KUNIT_EXPECT_STREQ(test, t->md->adev.name, "memdev");
	KUNIT_EXPECT_STREQ(test, t->md->name, "memdev.1");
	KUNIT_EXPECT_EQ(test, t->md->size, SZ_64K);
	KUNIT_EXPECT_EQ(test, t->md->erase_size, SZ_4K);
	KUNIT_EXPECT_EQ(test, t->md->max_read_size, ch->max_read_size);
	/* Table 87: as channel 0 shows it, neither WRITEABLE nor NO_ERASE */
	KUNIT_EXPECT_EQ(test, t->md->capabilities, 0);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CFG1), 0);

	/* Split at MAX_READ_SIZE, every byte from the host */
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_read(t, F_OBMF_TEST_DATA, 0, buf, 1000), 0);
	for (i = 0; i < 1000; i++)
		KUNIT_ASSERT_EQ_MSG(test, buf[i], i & 0xff, "byte %d", i);
	KUNIT_EXPECT_EQ(test, t->nreads, 2);
	KUNIT_EXPECT_EQ(test, t->rd_addr, 512);
	KUNIT_EXPECT_EQ(test, t->rd_size, 488);
	KUNIT_EXPECT_EQ(test, ch->stats.tx_requests, 2);
	KUNIT_EXPECT_EQ(test, ch->stats.rx_answers, 2);
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_read(t, F_OBMF_TEST_DATA,
					 ch->device_size - 1, buf, 2),
			-EINVAL);

	/* Table 4 0x03: the host has no image yet */
	KUNIT_EXPECT_EQ(test, f_obmf_test_read(t, F_OBMF_TEST_BUSY, 0, buf, 4),
			-EBUSY);
	/* Table 60 0x40, and a short answer */
	ret = f_obmf_test_read(t, F_OBMF_TEST_DENIED, 0, buf, 4);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_EQ(test, ch->stats.status_errors, 1);
	KUNIT_EXPECT_EQ(test, f_obmf_test_read(t, F_OBMF_TEST_SHORT, 0, buf, 4),
			-EIO);
	KUNIT_EXPECT_EQ(test, opts->stats.rx_malformed, 1);

	/* Offline: the device is deleted; reads end, a late one too */
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_read(t, F_OBMF_TEST_OFFLINE, 0, buf, 4),
			-ENODEV);
	KUNIT_EXPECT_FALSE(test, ch->online);
	flush_work(&opts->work);
	KUNIT_EXPECT_NULL(test, ch->adev);
	dev = f_obmf_test_find_md(opts->parent);
	KUNIT_EXPECT_NULL(test, dev);
	put_device(dev);
	KUNIT_EXPECT_EQ(test, f_obmf_test_read(t, F_OBMF_TEST_DATA, 0, buf, 4),
			-ENODEV);

	/* Online again: a new device of the same name */
	scoped_guard(spinlock_irqsave, &opts->read_spinlock)
		f_obmf_control(ch, F_OBMF_TEST_EN);
	flush_work(&opts->work);
	KUNIT_ASSERT_NOT_NULL(test, ch->adev);
	KUNIT_EXPECT_PTR_NE(test, f_obmf_test_md(ch), t->md);
	dev = f_obmf_test_find_md(opts->parent);
	KUNIT_EXPECT_PTR_EQ(test, dev, &ch->adev->dev);
	put_device(dev);
	/* The read the off ended is still owed: its late answer ends the hold */
	KUNIT_EXPECT_TRUE(test, ch->held);
	f_obmf_test_rx(t, F_OBMF_CH, OBMF_HDR_RQRESP, NULL, 0);
	KUNIT_EXPECT_FALSE(test, ch->held);
	t->mode = F_OBMF_TEST_DATA;
	KUNIT_EXPECT_EQ(test, f_obmf_memdev_read(f_obmf_test_md(ch), 4, buf, 4),
			0);
	KUNIT_EXPECT_EQ(test, buf[0], 4);

	/* An interface reset takes it offline */
	f_obmf_disable(&t->obmf->func);
	flush_work(&opts->work);
	KUNIT_EXPECT_NULL(test, ch->adev);
}

static struct f_obmf_test *f_obmf_test_now(void)
{
	return kunit_get_current_test()->priv;
}

static void f_obmf_test_say_refused(struct f_obmf_ch *ch, u32 addr)
{
	f_obmf_test_now()->said_refused++;
}

static void f_obmf_test_say_held(struct f_obmf_ch *ch, u32 addr)
{
	f_obmf_test_now()->said_held++;
}

static void f_obmf_test_say_reset(struct f_obmf_ch *ch, u32 addr)
{
	f_obmf_test_now()->said_reset++;
}

static void f_obmf_test_say_timeout(struct f_obmf_ch *ch, u32 addr)
{
	f_obmf_test_now()->said_timeout++;
}

static void f_obmf_test_say_cut(struct f_obmf_ch *ch, size_t n, size_t size)
{
	f_obmf_test_now()->said_cut++;
}

static void f_obmf_test_say_add(struct f_obmf_ch *ch, int err)
{
	f_obmf_test_now()->said_add++;
}

static void f_obmf_test_say_rejected(struct f_obmf_ch *ch)
{
	f_obmf_test_now()->said_rejected++;
}

static void f_obmf_test_say_unasked(struct f_obmf_opts *opts, u8 channel)
{
	f_obmf_test_now()->said_unasked++;
}

static void f_obmf_test_say_no_channel(struct f_obmf_opts *opts, u8 channel)
{
	f_obmf_test_now()->said_no_channel++;
}

static void f_obmf_test_say_request(struct f_obmf_ch *ch)
{
	f_obmf_test_now()->said_request++;
}

/*
 * The case counts the reports of the read path, of devices not added and
 * of the host's requests and applies refused
 */
static void f_obmf_test_count_says(struct kunit *test)
{
	kunit_activate_static_stub(test, f_obmf_say_rejected,
				   f_obmf_test_say_rejected);
	kunit_activate_static_stub(test, f_obmf_say_unasked,
				   f_obmf_test_say_unasked);
	kunit_activate_static_stub(test, f_obmf_say_no_channel,
				   f_obmf_test_say_no_channel);
	kunit_activate_static_stub(test, f_obmf_say_request,
				   f_obmf_test_say_request);
	kunit_activate_static_stub(test, f_obmf_rd_warn,
				   f_obmf_test_say_refused);
	kunit_activate_static_stub(test, f_obmf_say_held, f_obmf_test_say_held);
	kunit_activate_static_stub(test, f_obmf_say_reset,
				   f_obmf_test_say_reset);
	kunit_activate_static_stub(test, f_obmf_say_timeout,
				   f_obmf_test_say_timeout);
	kunit_activate_static_stub(test, f_obmf_say_cut, f_obmf_test_say_cut);
	kunit_activate_static_stub(test, f_obmf_say_add, f_obmf_test_say_add);
}

static int f_obmf_test_aux_add_fails(struct auxiliary_device *adev)
{
	return -ENOMEM;
}

/*
 * A memory device that cannot be added: the channel stays online without
 * it, and the next time the work runs online the device is added. The
 * work runs in the case's thread, which the stand-in needs; queued, it
 * finds no parent yet and adds nothing.
 */
static void f_obmf_test_memdev_add_fails(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_opts *opts = t->opts;
	struct f_obmf_ch *ch = t->ch;
	struct device *parent, *dev;

	parent = kunit_device_register(test, "f_obmf_test_gadget");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, f_obmf_test_offline,
						  t));
	scoped_guard(spinlock_irqsave, &opts->read_spinlock)
		f_obmf_control(ch, F_OBMF_TEST_EN);
	flush_work(&opts->work);
	KUNIT_ASSERT_NULL(test, ch->adev);

	opts->parent = parent;
	f_obmf_test_count_says(test);
	kunit_activate_static_stub(test, f_obmf_aux_dev_add,
				   f_obmf_test_aux_add_fails);
	f_obmf_work(&opts->work);
	KUNIT_EXPECT_TRUE(test, ch->online);
	KUNIT_EXPECT_NULL(test, ch->adev);
	KUNIT_EXPECT_EQ(test, ch->stats.add_errors, 1);
	KUNIT_EXPECT_EQ(test, t->said_add, 1);
	dev = f_obmf_test_find_md(parent);
	KUNIT_EXPECT_NULL(test, dev);
	put_device(dev);

	kunit_deactivate_static_stub(test, f_obmf_aux_dev_add);
	f_obmf_work(&opts->work);
	KUNIT_ASSERT_NOT_NULL(test, ch->adev);
	KUNIT_EXPECT_EQ(test, t->said_add, 1);
	dev = f_obmf_test_find_md(parent);
	KUNIT_EXPECT_PTR_EQ(test, dev, &ch->adev->dev);
	put_device(dev);
}

/*
 * The instance's channel: set up by the first bind, taken down by the
 * last unbind, which deletes the memory device of a channel still online
 */
static void f_obmf_test_instance(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_opts *opts = t->opts;
	struct f_obmf_ch *ch = t->ch;
	struct device *parent, *dev;

	parent = kunit_device_register(test, "f_obmf_test_gadget");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, f_obmf_test_offline,
						  t));
	/* Two configurations; the first bind builds the table again */
	scoped_guard(mutex, &opts->lock)
		f_obmf_table_free(opts);
	f_obmf_instance_bind(opts, parent);
	f_obmf_instance_bind(opts, parent);
	KUNIT_EXPECT_EQ(test, opts->bind_count, 2);
	KUNIT_EXPECT_PTR_EQ(test, opts->parent, parent);
	scoped_guard(spinlock_irqsave, &opts->read_spinlock)
		f_obmf_control(ch, F_OBMF_TEST_EN);
	flush_work(&opts->work);
	KUNIT_ASSERT_NOT_NULL(test, ch->adev);
	dev = f_obmf_test_find_md(parent);
	KUNIT_EXPECT_NOT_NULL(test, dev);
	put_device(dev);

	/* One configuration unbound: kept */
	f_obmf_instance_unbind(opts);
	KUNIT_EXPECT_NOT_NULL(test, ch->adev);
	KUNIT_EXPECT_PTR_EQ(test, opts->parent, parent);

	/* The last, while online: the device goes */
	f_obmf_instance_unbind(opts);
	KUNIT_EXPECT_EQ(test, opts->bind_count, 0);
	KUNIT_EXPECT_NULL(test, ch->adev);
	KUNIT_EXPECT_NULL(test, opts->parent);
	dev = f_obmf_test_find_md(parent);
	KUNIT_EXPECT_NULL(test, dev);
	put_device(dev);
}

/* A longer answer is taken; one past the message size is refused */
static void f_obmf_test_longer(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_opts *opts = t->opts;
	struct f_obmf_ch *ch = t->ch;
	u8 buf[8] = {};

	f_obmf_test_online(test, t);
	buf[4] = 0xee;
	KUNIT_EXPECT_EQ(test, f_obmf_test_read(t, F_OBMF_TEST_LONG, 8, buf, 4),
			0);
	KUNIT_EXPECT_EQ(test, buf[0], 8);
	KUNIT_EXPECT_EQ(test, buf[3], 11);
	KUNIT_EXPECT_EQ(test, buf[4], 0xee);
	KUNIT_EXPECT_EQ(test, ch->stats.rx_answers, 1);
	KUNIT_EXPECT_EQ(test, opts->stats.rx_malformed, 0);

	KUNIT_EXPECT_EQ(test,
			f_obmf_test_read(t, F_OBMF_TEST_TOO_LONG, 0, buf, 4),
			-EIO);
	KUNIT_EXPECT_EQ(test, opts->stats.rx_malformed, 1);
}

/*
 * A host whose read limit is below MAX_READ_SIZE refuses the larger reads
 * with 0x41 (Table 60): each is sent again at half the size, down to 64
 * bytes, and the smaller size stays until the channel next goes online
 */
static void f_obmf_test_size_cut(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_opts *opts = t->opts;
	struct f_obmf_ch *ch = t->ch;
	u8 *buf = kunit_kzalloc(test, 1000, GFP_KERNEL);
	int i;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	f_obmf_test_count_says(test);
	f_obmf_test_online(test, t);
	KUNIT_ASSERT_EQ(test, ch->max_read_size, 512);
	/* 512, 256 and 128 refused, then 16 reads of 64 */
	t->host_limit = 100;
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_read(t, F_OBMF_TEST_DATA, 0, buf, 1000), 0);
	for (i = 0; i < 1000; i++)
		KUNIT_ASSERT_EQ_MSG(test, buf[i], i & 0xff, "byte %d", i);
	KUNIT_EXPECT_EQ(test, t->nreads, 3 + 16);
	KUNIT_EXPECT_EQ(test, t->rd_addr, 960);
	KUNIT_EXPECT_EQ(test, t->rd_size, 40);
	KUNIT_EXPECT_EQ(test, ch->stats.size_cuts, 3);
	KUNIT_EXPECT_EQ(test, t->said_cut, 3);
	KUNIT_EXPECT_EQ(test, t->said_refused, 0);
	KUNIT_EXPECT_EQ(test, ch->stats.status_errors, 3);
	KUNIT_EXPECT_EQ(test, ch->rd_size, 64);

	/* The next read starts at 64 */
	memset(buf, 0, 1000);
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_read(t, F_OBMF_TEST_DATA, 8, buf, 100), 0);
	KUNIT_EXPECT_EQ(test, t->nreads, 19 + 2);
	KUNIT_EXPECT_EQ(test, buf[99], 107);
	KUNIT_EXPECT_EQ(test, ch->stats.size_cuts, 3);

	/*
	 * Online again: MAX_READ_SIZE first; a limit of 300 takes 256. The
	 * device held since the first time online serves no read: the new
	 * one reads.
	 */
	scoped_guard(spinlock_irqsave, &opts->read_spinlock) {
		f_obmf_control(ch, F_OBMF_TEST_OFF);
		f_obmf_control(ch, F_OBMF_TEST_EN);
	}
	flush_work(&opts->work);
	KUNIT_EXPECT_EQ(test, ch->rd_size, 512);
	t->host_limit = 300;
	t->nreads = 0;
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_read(t, F_OBMF_TEST_DATA, 0, buf, 600),
			-ENODEV);
	KUNIT_EXPECT_EQ(test, t->nreads, 0);
	KUNIT_ASSERT_NOT_NULL(test, ch->adev);
	KUNIT_EXPECT_EQ(test,
			f_obmf_memdev_read(f_obmf_test_md(ch), 0, buf, 600), 0);
	KUNIT_EXPECT_EQ(test, buf[599], 599 & 0xff);
	KUNIT_EXPECT_EQ(test, t->nreads, 1 + 3);
	KUNIT_EXPECT_EQ(test, ch->rd_size, 256);
	KUNIT_EXPECT_EQ(test, ch->stats.size_cuts, 4);
	KUNIT_EXPECT_EQ(test, t->said_cut, 4);
}

/* 0x41 for a read of 64 bytes or less fails the read, -EIO, as any status */
static void f_obmf_test_size_cut_floor(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_ch *ch = t->ch;
	u8 buf[200];

	f_obmf_test_count_says(test);
	f_obmf_test_online(test, t);
	t->host_limit = 32;
	KUNIT_EXPECT_EQ(test, f_obmf_test_read(t, F_OBMF_TEST_DATA, 0, buf, 64),
			-EIO);
	KUNIT_EXPECT_EQ(test, t->nreads, 1);
	KUNIT_EXPECT_EQ(test, t->said_refused, 1);
	KUNIT_EXPECT_EQ(test, ch->stats.size_cuts, 0);
	KUNIT_EXPECT_EQ(test, t->said_cut, 0);
	KUNIT_EXPECT_EQ(test, ch->rd_size, 512);
	/* 200, then 100, then 64: refused */
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_read(t, F_OBMF_TEST_DATA, 0, buf,
					 sizeof(buf)),
			-EIO);
	KUNIT_EXPECT_EQ(test, t->nreads, 1 + 3);
	KUNIT_EXPECT_EQ(test, t->rd_size, 64);
	KUNIT_EXPECT_EQ(test, ch->stats.size_cuts, 2);
	KUNIT_EXPECT_EQ(test, t->said_cut, 2);
	KUNIT_EXPECT_EQ(test, ch->rd_size, 64);
	KUNIT_EXPECT_EQ(test, ch->stats.status_errors, 4);
	KUNIT_EXPECT_EQ(test, t->said_refused, 2);
	KUNIT_EXPECT_FALSE(test, ch->held);
}

/*
 * A reset during the smaller read sent after a 0x41 drops that read, as
 * any reset does, and it is sent again, still of the smaller size: the
 * 0x41 answer to the read before is not this read's
 */
static void f_obmf_test_size_cut_reset(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_ch *ch = t->ch;
	u8 *buf = kunit_kzalloc(test, 512, GFP_KERNEL);
	int ret;

	/* Errata 1 (3 Dec 2026): a reset disables the channel: no resend */
	if (!IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "the 1.0.0 layout's rule");

	KUNIT_ASSERT_NOT_NULL(test, buf);
	f_obmf_test_online(test, t);
	/* 512 refused, then a reset during the read of 256 */
	t->host_limit = 300;
	ret = f_obmf_test_read(t, F_OBMF_TEST_RESET_SECOND, 0, buf, 512);
	KUNIT_EXPECT_EQ(test, ret, 0);
	/* 512 refused, 256 reset, 256 again, the second 256 */
	KUNIT_EXPECT_EQ(test, t->nreads, 4);
	KUNIT_EXPECT_EQ(test, buf[0], 0);
	KUNIT_EXPECT_EQ(test, buf[511], 511 & 0xff);
	KUNIT_EXPECT_EQ(test, t->rd_size, 256);
	KUNIT_EXPECT_EQ(test, ch->stats.size_cuts, 1);
	KUNIT_EXPECT_EQ(test, ch->rd_size, 256);
	KUNIT_EXPECT_FALSE(test, ch->held);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x31);

	/*
	 * An answer after the reset finds no request: dropped and counted;
	 * the next read is of 256
	 */
	f_obmf_test_rx(t, F_OBMF_CH, OBMF_HDR_RQRESP, buf, 4);
	KUNIT_EXPECT_EQ(test, ch->stats.rx_late, 1);
	KUNIT_EXPECT_FALSE(test, ch->held);
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_read(t, F_OBMF_TEST_DATA, 0, buf, 256), 0);
	KUNIT_EXPECT_EQ(test, t->nreads, 5);
	KUNIT_EXPECT_EQ(test, buf[255], 255);
}

/*
 * A lost answer holds the channel until it comes, however late: a read
 * meanwhile waits one timeout, then fails -EBUSY with nothing sent, and
 * the first such read of each hold is logged
 */
static void f_obmf_test_hold(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_opts *opts = t->opts;
	struct f_obmf_ch *ch = t->ch;
	unsigned long start;
	int i, nsent, ret;
	u8 buf[8];

	f_obmf_test_count_says(test);
	f_obmf_test_online(test, t);
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_read(t, F_OBMF_TEST_SILENT, 0, buf, 4),
			-ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ch->stats.timeouts, 1);
	KUNIT_EXPECT_EQ(test, t->said_timeout, 1);
	KUNIT_EXPECT_TRUE(test, ch->held);

	/* The late answer is dropped and ends the hold */
	f_obmf_test_rx(t, F_OBMF_CH, OBMF_HDR_RQRESP, buf, 4);
	KUNIT_EXPECT_EQ(test, ch->stats.rx_late, 1);
	KUNIT_EXPECT_FALSE(test, ch->held);
	start = jiffies;
	KUNIT_EXPECT_EQ(test, f_obmf_test_read(t, F_OBMF_TEST_DATA, 8, buf, 4),
			0);
	KUNIT_EXPECT_EQ(test, buf[0], 8);
	KUNIT_EXPECT_LT(test, jiffies - start, msecs_to_jiffies(500));

	/* No late answer: each read waits one timeout and is not sent */
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_read(t, F_OBMF_TEST_SILENT, 0, buf, 4),
			-ETIMEDOUT);
	nsent = t->nsent;
	for (i = 0; i < 2; i++) {
		start = jiffies;
		ret = f_obmf_test_read(t, F_OBMF_TEST_DATA, 0, buf, 4);
		KUNIT_EXPECT_EQ(test, ret, -EBUSY);
		KUNIT_EXPECT_GE(test, jiffies - start, msecs_to_jiffies(900));
	}
	KUNIT_EXPECT_EQ(test, t->nsent, nsent);
	KUNIT_EXPECT_EQ(test, t->nreads, 3);
	KUNIT_EXPECT_EQ(test, ch->stats.held_reads, 2);
	KUNIT_EXPECT_EQ(test, t->said_held, 1);
	KUNIT_EXPECT_EQ(test, ch->stats.timeouts, 2);
	KUNIT_EXPECT_EQ(test, t->said_timeout, 2);
	KUNIT_EXPECT_TRUE(test, ch->held_said);
	/* No timer ends it */
	msleep(OBMF_DEFAULT_TIMEOUT_MS);
	KUNIT_EXPECT_TRUE(test, ch->held);

	/* The late answer ends it; the next hold is logged again */
	f_obmf_test_rx(t, F_OBMF_CH, OBMF_HDR_RQRESP, buf, 4);
	KUNIT_EXPECT_FALSE(test, ch->held);
	KUNIT_EXPECT_EQ(test, f_obmf_test_read(t, F_OBMF_TEST_DATA, 16, buf, 4),
			0);
	KUNIT_EXPECT_EQ(test, buf[0], 16);
	KUNIT_EXPECT_EQ(test, ch->stats.rx_late, 2);
	KUNIT_EXPECT_EQ(test, ch->stats.rx_answers, 2);
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_read(t, F_OBMF_TEST_SILENT, 0, buf, 4),
			-ETIMEDOUT);
	KUNIT_EXPECT_FALSE(test, ch->held_said);
	KUNIT_EXPECT_EQ(test, t->said_timeout, 3);
	KUNIT_EXPECT_EQ(test, t->said_held, 1);
	f_obmf_test_rx(t, F_OBMF_CH, OBMF_HDR_RQRESP, buf, 4);
	KUNIT_EXPECT_FALSE(test, ch->held);

	/* A request a disconnected UDC does not take: ENODEV, no hold */
	t->queue_err = -ESHUTDOWN;
	KUNIT_EXPECT_EQ(test, f_obmf_test_read(t, F_OBMF_TEST_DATA, 0, buf, 4),
			-ENODEV);
	KUNIT_EXPECT_EQ(test, opts->stats.tx_errors, 0);
	KUNIT_EXPECT_FALSE(test, ch->rd_armed);
	KUNIT_EXPECT_FALSE(test, ch->held);

	/* Refused for another reason: EIO, no hold */
	t->queue_err = -EINVAL;
	KUNIT_EXPECT_EQ(test, f_obmf_test_read(t, F_OBMF_TEST_DATA, 0, buf, 4),
			-EIO);
	KUNIT_EXPECT_EQ(test, opts->stats.tx_errors, 1);
	KUNIT_EXPECT_FALSE(test, ch->rd_armed);
	KUNIT_EXPECT_FALSE(test, ch->held);
	t->queue_err = 0;
}

/*
 * CHANNEL_RESET fails the read in flight and drops its request: nothing
 * holds the channel, and an answer that comes after the reset, with no
 * request outstanding, is dropped and counted. A read the host resets
 * every time it is sent fails -EIO once sent F_OBMF_RESET_RETRIES times
 * again, said once. CHANNEL_ENABLE cleared keeps
 * the hold: the answer to a read lost before the off, delivered after the
 * on, is late, and the new device's first read does not take it
 */
static void f_obmf_test_reset(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	u8 reset = OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_RESET;
	struct f_obmf_opts *opts = t->opts;
	struct f_obmf_ch *ch = t->ch;
	struct f_obmf_memdev *md;
	unsigned long start;
	int nsent;
	u8 buf[8];

	/* Errata 1 (3 Dec 2026): a reset disables the channel: no resend */
	if (!IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "the 1.0.0 layout's rule");

	f_obmf_test_count_says(test);
	f_obmf_test_online(test, t);
	KUNIT_EXPECT_EQ(test, f_obmf_test_read(t, F_OBMF_TEST_RESET, 0, buf, 4),
			-EIO);
	KUNIT_EXPECT_EQ(test, t->nreads, 1 + F_OBMF_RESET_RETRIES);
	KUNIT_EXPECT_EQ(test, t->said_reset, 1);
	KUNIT_EXPECT_FALSE(test, ch->held);
	KUNIT_EXPECT_TRUE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x31);

	/*
	 * RESET_DONE reads 1 once: a Short Read that covers CHANNEL_STATUS,
	 * starts at it or ends at it returns it and clears it, one that
	 * starts after it or ends before it leaves it; the next reset sets it
	 * again
	 */
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, F_OBMF_TEST_CTL1, 1);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x31);
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, F_OBMF_TEST_ST1 - 3, 3);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x31);
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, F_OBMF_TEST_ST1 - 3, 8);
	KUNIT_EXPECT_EQ(test, SENT_MMIO(t)[3], 0x31);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x21);
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, F_OBMF_TEST_ST1, 1);
	KUNIT_EXPECT_EQ(test, SENT_MMIO(t)[0], 0x21);
	f_obmf_test_mmio_write(t, F_OBMF_TEST_CTL1, &reset, 1);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x31);
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, F_OBMF_TEST_ST1, 1);
	KUNIT_EXPECT_EQ(test, SENT_MMIO(t)[0], 0x31);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x21);
	f_obmf_test_mmio_write(t, F_OBMF_TEST_CTL1, &reset, 1);
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, F_OBMF_TEST_ST1, 4);
	KUNIT_EXPECT_EQ(test, SENT_MMIO(t)[0], 0x31);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x21);
	f_obmf_test_mmio_write(t, F_OBMF_TEST_CTL1, &reset, 1);
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, F_OBMF_TEST_ST1 - 3, 4);
	KUNIT_EXPECT_EQ(test, SENT_MMIO(t)[3], 0x31);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x21);
	KUNIT_EXPECT_EQ(test, ch->stats.resets, 4 + F_OBMF_RESET_RETRIES);

	KUNIT_EXPECT_EQ(test, ch->stats.reset_reads, 1 + F_OBMF_RESET_RETRIES);
	memset(buf, 0xa0, sizeof(buf));
	f_obmf_test_rx(t, F_OBMF_CH, OBMF_HDR_RQRESP, buf, 4);
	KUNIT_EXPECT_EQ(test, ch->stats.rx_late, 1);
	KUNIT_EXPECT_EQ(test, ch->stats.rx_answers, 0);
	KUNIT_EXPECT_FALSE(test, ch->held);
	KUNIT_EXPECT_EQ(test, f_obmf_test_read(t, F_OBMF_TEST_DATA, 4, buf, 4),
			0);
	KUNIT_EXPECT_EQ(test, buf[0], 4);

	/* CHANNEL_ENABLE cleared, then set: the hold stays */
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_read(t, F_OBMF_TEST_SILENT, 0, buf, 4),
			-ETIMEDOUT);
	scoped_guard(spinlock_irqsave, &opts->read_spinlock)
		f_obmf_control(ch, F_OBMF_TEST_OFF);
	KUNIT_EXPECT_TRUE(test, ch->held);
	KUNIT_EXPECT_EQ(test, f_obmf_test_read(t, F_OBMF_TEST_DATA, 0, buf, 4),
			-ENODEV);
	flush_work(&opts->work);
	f_obmf_test_enable(ch);
	flush_work(&opts->work);
	KUNIT_ASSERT_NOT_NULL(test, ch->adev);
	md = f_obmf_test_md(ch);
	KUNIT_EXPECT_PTR_NE(test, md, t->md);
	KUNIT_EXPECT_TRUE(test, ch->held);
	/* The old device stays off; the new one's read is not sent */
	KUNIT_EXPECT_EQ(test, f_obmf_test_read(t, F_OBMF_TEST_DATA, 0, buf, 4),
			-ENODEV);
	nsent = t->nsent;
	start = jiffies;
	KUNIT_EXPECT_EQ(test, f_obmf_memdev_read(md, 0, buf, 4), -EBUSY);
	KUNIT_EXPECT_GE(test, jiffies - start, msecs_to_jiffies(900));
	KUNIT_EXPECT_EQ(test, t->nsent, nsent);
	/* The answer the host owed comes now: late, and it ends the hold */
	memset(buf, 0xa0, sizeof(buf));
	f_obmf_test_rx(t, F_OBMF_CH, OBMF_HDR_RQRESP, buf, 4);
	KUNIT_EXPECT_EQ(test, ch->stats.rx_late, 2);
	KUNIT_EXPECT_FALSE(test, ch->held);
	t->mode = F_OBMF_TEST_DATA;
	KUNIT_EXPECT_EQ(test, f_obmf_memdev_read(md, 8, buf, 4), 0);
	KUNIT_EXPECT_EQ(test, buf[0], 8);
}

/*
 * CHANNEL_RESET drops an answer that came and was not taken yet: its read
 * fails with EIO, as one in flight does, and a refusal for the read's size
 * is not taken for a smaller read. In Errata 1 (3 Dec 2026) the reset
 * leaves the channel disabled, so the host enables it before the next read.
 */
static void f_obmf_test_reset_untaken(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_opts *opts = t->opts;
	struct f_obmf_ch *ch = t->ch;
	u8 rd[1 + sizeof(struct obmf_memdev_req)] = { OBMF_MEMDEV_READ };
	u8 data[4] = { 1, 2, 3, 4 };
	u8 buf[4];

	f_obmf_test_enable(ch);
	t->mode = F_OBMF_TEST_SILENT;
	KUNIT_ASSERT_EQ(test, f_obmf_test_send(ch, rd, sizeof(rd), buf, 4), 0);
	f_obmf_test_rx(t, F_OBMF_CH, OBMF_HDR_RQRESP, data, sizeof(data));
	KUNIT_ASSERT_TRUE(test, ch->rd_done);
	KUNIT_EXPECT_EQ(test, ch->rd_err, 0);
	scoped_guard(spinlock_irqsave, &opts->read_spinlock)
		f_obmf_control(ch,
			       OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_EQ(test, ch->rd_err, -EIO);
	KUNIT_EXPECT_EQ(test, ch->rd_got, 0);
	KUNIT_EXPECT_FALSE(test, ch->held);
	KUNIT_EXPECT_EQ(test, ch->stats.rx_answers, 1);
	KUNIT_EXPECT_EQ(test, ch->online,
			IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0));

	if (!IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0))
		f_obmf_test_enable(ch);
	KUNIT_ASSERT_EQ(test, f_obmf_test_send(ch, rd, sizeof(rd), buf, 4), 0);
	f_obmf_test_rx(t, F_OBMF_CH,
		       OBMF_HDR_RQRESP | OBMF_STATUS_MEMDEV_SIZE_UNSUPPORTED,
		       NULL, 0);
	KUNIT_ASSERT_TRUE(test, ch->rd_done);
	KUNIT_EXPECT_EQ(test, ch->rd_status,
			OBMF_STATUS_MEMDEV_SIZE_UNSUPPORTED);
	scoped_guard(spinlock_irqsave, &opts->read_spinlock)
		f_obmf_control(ch,
			       OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_EQ(test, ch->rd_err, -EIO);
	KUNIT_EXPECT_EQ(test, ch->rd_status, 0);
	KUNIT_EXPECT_FALSE(test, ch->held);
	KUNIT_EXPECT_TRUE(test, ch->rd_reset);
	KUNIT_EXPECT_EQ(test, ch->stats.reset_reads, 2);

	/* With no read outstanding, a reset fails none */
	scoped_guard(spinlock_irqsave, &opts->read_spinlock)
		f_obmf_control(ch,
			       OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_EQ(test, ch->stats.reset_reads, 2);
}

/*
 * A reset after a read whose reader took its answer fails no read: none
 * is counted or marked
 */
static void f_obmf_test_reset_after_taken(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	u8 reset = OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_RESET;
	struct f_obmf_ch *ch = t->ch;
	u8 buf[8];

	f_obmf_test_online(test, t);
	KUNIT_ASSERT_EQ(test, f_obmf_test_read(t, F_OBMF_TEST_DATA, 0, buf, 4),
			0);
	f_obmf_test_mmio_write(t, F_OBMF_TEST_CTL1, &reset, 1);
	KUNIT_EXPECT_EQ(test, ch->stats.resets, 1);
	KUNIT_EXPECT_EQ(test, ch->stats.reset_reads, 0);
	KUNIT_EXPECT_FALSE(test, ch->rd_reset);
	KUNIT_EXPECT_EQ(test, ch->rd_err, 0);
}

/*
 * A read the host's CHANNEL_RESET drops is sent again and answered: the
 * reader gets the data, nothing is said, and the device stays, the same
 * auxiliary device and no new online count, as the reset leaves the
 * channel on
 */
static void f_obmf_test_reset_retried(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_opts *opts = t->opts;
	struct f_obmf_ch *ch = t->ch;
	struct auxiliary_device *adev;
	struct device *dev;
	unsigned int gen;
	u8 buf[8];

	/* Errata 1 (3 Dec 2026): a reset disables the channel: no resend */
	if (!IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "the 1.0.0 layout's rule");

	f_obmf_test_count_says(test);
	f_obmf_test_online(test, t);
	adev = ch->adev;
	gen = f_obmf_test_gen(ch);
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_read(t, F_OBMF_TEST_RESET_FIRST, 16, buf,
					 sizeof(buf)),
			0);
	KUNIT_EXPECT_EQ(test, buf[0], 16);
	KUNIT_EXPECT_EQ(test, buf[7], 23);
	KUNIT_EXPECT_EQ(test, t->nreads, 2);
	KUNIT_EXPECT_EQ(test, t->said_reset, 0);
	KUNIT_EXPECT_EQ(test, ch->stats.resets, 1);
	KUNIT_EXPECT_EQ(test, ch->stats.reset_reads, 1);
	KUNIT_EXPECT_FALSE(test, ch->held);
	/* no remove and no add */
	flush_work(&opts->work);
	KUNIT_EXPECT_TRUE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_gen(ch), gen);
	KUNIT_EXPECT_PTR_EQ(test, ch->adev, adev);
	dev = f_obmf_test_find_md(opts->parent);
	KUNIT_EXPECT_PTR_EQ(test, dev, &adev->dev);
	put_device(dev);
	KUNIT_EXPECT_EQ(test, f_obmf_test_read(t, F_OBMF_TEST_DATA, 4, buf, 4),
			0);
	KUNIT_EXPECT_EQ(test, buf[0], 4);
}

/*
 * A read the host resets and then takes the channel off and on, a new
 * image, is not sent again to the new image: it fails -ENODEV, as any
 * read of a device whose channel went offline, and the next device is a
 * new one
 */
static void f_obmf_test_reset_swap(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_opts *opts = t->opts;
	struct f_obmf_ch *ch = t->ch;
	u8 buf[8];

	f_obmf_test_count_says(test);
	f_obmf_test_online(test, t);
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_read(t, F_OBMF_TEST_RESET_SWAP, 0, buf, 4),
			-ENODEV);
	KUNIT_EXPECT_EQ(test, t->nreads, 1);
	KUNIT_EXPECT_EQ(test, t->said_reset, 0);
	KUNIT_EXPECT_EQ(test, ch->stats.reset_reads, 1);
	flush_work(&opts->work);
	KUNIT_ASSERT_NOT_NULL(test, ch->adev);
	KUNIT_EXPECT_PTR_NE(test, f_obmf_test_md(ch), t->md);
	t->mode = F_OBMF_TEST_DATA;
	KUNIT_EXPECT_EQ(test, f_obmf_memdev_read(f_obmf_test_md(ch), 8, buf, 4),
			0);
	KUNIT_EXPECT_EQ(test, buf[0], 8);
}

/*
 * The bound of the tries is per Memory Read: a read of two Memory Reads,
 * the first dropped by a reset at every try but its last, the second at
 * its first, gets its data, nothing said
 */
static void f_obmf_test_reset_bound_each(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_ch *ch = t->ch;
	size_t len;
	u8 *buf;
	int ret;

	/* Errata 1 (3 Dec 2026): a reset disables the channel: no resend */
	if (!IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "the 1.0.0 layout's rule");

	f_obmf_test_count_says(test);
	f_obmf_test_online(test, t);
	len = 2 * ch->rd_size;
	KUNIT_ASSERT_LE(test, len, t->md->size);
	buf = kunit_kzalloc(test, len, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	ret = f_obmf_test_read(t, F_OBMF_TEST_RESET_SPLIT, 0, buf, len);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, t->nreads, F_OBMF_RESET_RETRIES + 3);
	KUNIT_EXPECT_EQ(test, ch->stats.reset_reads, F_OBMF_RESET_RETRIES + 1);
	KUNIT_EXPECT_EQ(test, t->said_reset, 0);
	KUNIT_EXPECT_EQ(test, buf[1], 1);
	KUNIT_EXPECT_EQ(test, buf[len - 1], (len - 1) & 0xff);
}

/*
 * What ends a hold: CHANNEL_RESET, during the read (none is taken) or
 * after it, the late answer, the interface disabled and the function
 * unbound; CHANNEL_ENABLE cleared does not.
 */
static void f_obmf_test_hold_edges(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_opts *opts = t->opts;
	struct f_obmf_ch *ch = t->ch;
	u8 buf[4];
	int nsent;

	/* Errata 1 (3 Dec 2026): a reset disables the channel: no resend */
	if (!IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "the 1.0.0 layout's rule");

	f_obmf_test_enable(ch);
	t->mode = F_OBMF_TEST_RESET;
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 0, buf, 4), -EAGAIN);
	KUNIT_EXPECT_FALSE(test, ch->held);
	t->mode = F_OBMF_TEST_DATA;
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 4, buf, 4), 0);
	KUNIT_EXPECT_EQ(test, buf[0], 4);

	/* After the read: the next read is sent at once */
	t->mode = F_OBMF_TEST_SILENT;
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 0, buf, 4), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, ch->held);
	nsent = t->nsent;
	t->mode = F_OBMF_TEST_DATA;
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 0, buf, 4), -EBUSY);
	KUNIT_EXPECT_EQ(test, t->nsent, nsent);
	scoped_guard(spinlock_irqsave, &opts->read_spinlock)
		f_obmf_control(ch,
			       OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_FALSE(test, ch->held);
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 8, buf, 4), 0);
	KUNIT_EXPECT_EQ(test, buf[0], 8);
	KUNIT_EXPECT_EQ(test, t->nsent, nsent + 1);
	KUNIT_EXPECT_EQ(test, ch->stats.held_reads, 1);

	/*
	 * CHANNEL_ENABLE cleared keeps it, and set again too: the answer,
	 * late, ends it
	 */
	t->mode = F_OBMF_TEST_SILENT;
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 0, buf, 4), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, ch->held);
	scoped_guard(spinlock_irqsave, &opts->read_spinlock)
		f_obmf_control(ch, F_OBMF_TEST_OFF);
	KUNIT_EXPECT_TRUE(test, ch->held);
	f_obmf_test_enable(ch);
	KUNIT_EXPECT_TRUE(test, ch->held);
	f_obmf_test_rx(t, F_OBMF_CH, OBMF_HDR_RQRESP, buf, 4);
	KUNIT_EXPECT_EQ(test, ch->stats.rx_late, 1);
	KUNIT_EXPECT_FALSE(test, ch->held);
	t->mode = F_OBMF_TEST_DATA;
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 12, buf, 4), 0);
	KUNIT_EXPECT_EQ(test, buf[0], 12);

	/* The interface disabled */
	t->mode = F_OBMF_TEST_SILENT;
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 0, buf, 4), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, ch->held);
	f_obmf_disable(&t->obmf->func);
	KUNIT_EXPECT_FALSE(test, ch->held);
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 0, buf, 4), -ENODEV);
	scoped_guard(spinlock_irqsave, &opts->read_spinlock)
		opts->active = t->obmf;
	f_obmf_test_enable(ch);
	t->mode = F_OBMF_TEST_DATA;
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 16, buf, 4), 0);
	KUNIT_EXPECT_EQ(test, buf[0], 16);

	/* Unbound, with another configuration still bound */
	t->mode = F_OBMF_TEST_SILENT;
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 0, buf, 4), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, ch->held);
	opts->bind_count = 2;
	/* The requests are the case's: nothing for the unbind to free */
	memset(t->obmf->in_req, 0, sizeof(t->obmf->in_req));
	memset(t->obmf->out_req, 0, sizeof(t->obmf->out_req));
	f_obmf_unbind(NULL, &t->obmf->func);
	KUNIT_EXPECT_FALSE(test, ch->held);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_EQ(test, opts->bind_count, 1);
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 0, buf, 4), -ENODEV);
}

/* How long the case's helpers wait for a reader at most */
#define F_OBMF_TEST_READER_MS 3000

/* A second reader of a channel, in a thread of its own */
struct f_obmf_test_reader {
	struct kunit *test;
	struct f_obmf_ch *ch;
	u32 addr;
	struct task_struct *task;
	struct completion done;
	bool started;
	int ret;
	u8 buf[4];
};

static int f_obmf_test_reader_fn(void *data)
{
	struct f_obmf_test_reader *r = data;

	/* The queue's stand-in is the case's */
	current->kunit_test = r->test;
	allow_signal(SIGKILL);
	WRITE_ONCE(r->started, true);
	r->ret = f_obmf_test_chunk(r->ch, r->addr, r->buf, sizeof(r->buf));
	/* For every wait: a wait that ends uses up one complete() */
	complete_all(&r->done);
	return 0;
}

/*
 * The reader's end, waited for a bounded time so that a reader that does
 * not end fails its case instead of holding the suite; it is then killed.
 * One still running after that keeps @r.
 */
static void f_obmf_test_reader_end(void *data)
{
	unsigned long tmo = msecs_to_jiffies(F_OBMF_TEST_READER_MS);
	struct f_obmf_test_reader *r = data;

	if (!wait_for_completion_timeout(&r->done, tmo)) {
		KUNIT_FAIL(r->test, "reader at %#x did not end", r->addr);
		send_sig(SIGKILL, r->task, 1);
		if (!wait_for_completion_timeout(&r->done, tmo))
			return;
	}
	put_task_struct(r->task);
	kfree(r);
}

static struct f_obmf_test_reader *
f_obmf_test_reader(struct kunit *test, struct f_obmf_ch *ch, u32 addr)
{
	struct f_obmf_test_reader *r;
	struct task_struct *task;

	r = kzalloc_obj(*r, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, r);
	r->test = test;
	r->ch = ch;
	r->addr = addr;
	init_completion(&r->done);
	task = kthread_create(f_obmf_test_reader_fn, r, "f_obmf_test_rd");
	if (IS_ERR(task))
		kfree(r);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, task);
	r->task = task;
	get_task_struct(r->task);
	wake_up_process(r->task);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, f_obmf_test_reader_end,
						  r));
	return r;
}

/* The reader sleeps on its channel's queue; false if it ended first */
static bool f_obmf_test_parked(struct f_obmf_test_reader *r)
{
	int i;

	for (i = 0; i < 2000; i++) {
		if (wq_has_sleeper(&r->ch->queue))
			return true;
		if (completion_done(&r->done))
			return false;
		usleep_range(500, 1000);
	}
	return false;
}

/* The reader ended well within one timeout */
static bool f_obmf_test_prompt(struct f_obmf_test_reader *r)
{
	return wait_for_completion_timeout(&r->done, msecs_to_jiffies(500));
}

/* A read on @ch loses its answer: the channel is held */
static void f_obmf_test_held(struct kunit *test, struct f_obmf_test *t,
			     struct f_obmf_ch *ch)
{
	u8 buf[4];

	t->mode = F_OBMF_TEST_SILENT;
	KUNIT_ASSERT_EQ(test, f_obmf_test_chunk(ch, 0, buf, 4), -ETIMEDOUT);
	KUNIT_ASSERT_TRUE(test, ch->held);
}

/*
 * CHANNEL_RESET while the read's IN request is still at the UDC: it stays
 * there, and the reset ends at once (RESET_DONE in the register, the hold
 * ended). The host gets the old read before the answer to its reset
 * write, and a reader parked on the hold queues its read only after that
 * answer. One not queued yet is taken back.
 */
static void f_obmf_test_reset_at_udc(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_opts *opts = t->opts;
	struct f_obmf *obmf = t->obmf;
	struct f_obmf_ch *ch = t->ch;
	u8 rd[1 + sizeof(struct obmf_memdev_req)] = { OBMF_MEMDEV_READ };
	u8 reset = OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_RESET;
	struct f_obmf_test_reader *r;
	unsigned long left;
	const u8 *h;
	u8 buf[4];
	int i;

	/* Errata 1 (3 Dec 2026): a reset disables the channel: no resend */
	if (!IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "the 1.0.0 layout's rule");

	f_obmf_test_enable(ch);
	t->hold_in = true;
	t->mode = F_OBMF_TEST_SILENT;
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 0, buf, 4), -ETIMEDOUT);
	KUNIT_ASSERT_EQ(test, t->nkept, 1);
	KUNIT_EXPECT_PTR_EQ(test, ch->rd_req, t->in_kept[0]);
	KUNIT_EXPECT_TRUE(test, ch->held);
	t->mode = F_OBMF_TEST_DATA;
	r = f_obmf_test_reader(test, ch, 8);
	KUNIT_ASSERT_TRUE(test, f_obmf_test_parked(r));

	f_obmf_test_mmio_write(t, F_OBMF_TEST_CTL1, &reset, 1);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x31);
	KUNIT_EXPECT_NULL(test, ch->rd_req);
	left = wait_for_completion_timeout(&r->done, msecs_to_jiffies(3000));
	KUNIT_ASSERT_GT(test, left, 0);
	KUNIT_EXPECT_EQ(test, r->ret, 0);
	KUNIT_EXPECT_EQ(test, r->buf[0], 8);
	/* In order at the UDC: the old read, the write's answer, the new read */
	KUNIT_ASSERT_EQ(test, t->nkept, 3);
	for (i = 0; i < 3; i++) {
		h = t->in_kept[i]->buf;
		KUNIT_EXPECT_EQ(test, h[0], i == 1 ? 0 : F_OBMF_CH);
		KUNIT_EXPECT_EQ(test, h[1] & OBMF_HDR_RQRESP,
				i == 1 ? OBMF_HDR_RQRESP : 0);
	}
	/* The host reads them; the old read's answer is the host's to drop */
	t->hold_in = false;
	for (i = 0; i < t->nkept; i++) {
		t->in_kept[i]->status = 0;
		t->in_kept[i]->actual = t->in_kept[i]->length;
		f_obmf_in_complete(&t->in_ep, t->in_kept[i]);
	}
	t->nkept = 0;

	/* Not queued yet: taken back */
	t->mode = F_OBMF_TEST_SILENT;
	scoped_guard(spinlock_irqsave, &opts->read_spinlock)
		obmf->in_busy = true;
	KUNIT_ASSERT_EQ(test, f_obmf_test_send(ch, rd, sizeof(rd), buf, 4), 0);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&obmf->in_ready), 1);
	scoped_guard(spinlock_irqsave, &opts->read_spinlock) {
		f_obmf_control(ch, reset);
		obmf->in_busy = false;
	}
	KUNIT_EXPECT_TRUE(test, list_empty(&obmf->in_ready));
	KUNIT_EXPECT_NULL(test, ch->rd_req);
	KUNIT_EXPECT_FALSE(test, ch->held);
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_reg(t, F_OBMF_TEST_ST1) &
				OBMF_CH_STATUS_RESET_DONE,
			OBMF_CH_STATUS_RESET_DONE);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&obmf->rd_free), 1);
	KUNIT_EXPECT_EQ(test, ch->stats.resets, 2);
}

/*
 * A reader parked on a held channel is woken at once by whatever ends the
 * hold or the read: the late answer (it is then sent, its own answer
 * taken), CHANNEL_ENABLE cleared (-ENODEV, nothing sent, the channel still
 * held), the interface disabled, unbind (-ENODEV, nothing sent), a fatal
 * signal (-EINTR, nothing sent, the channel still held)
 */
static void f_obmf_test_hold_wakers(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_opts *opts = t->opts;
	struct f_obmf_ch *ch = t->ch;
	struct f_obmf_test_reader *r;
	int nsent;

	f_obmf_test_enable(ch);
	f_obmf_test_held(test, t, ch);
	t->mode = F_OBMF_TEST_DATA;
	r = f_obmf_test_reader(test, ch, 8);
	KUNIT_ASSERT_TRUE(test, f_obmf_test_parked(r));
	f_obmf_test_rx(t, F_OBMF_CH, OBMF_HDR_RQRESP, NULL, 0);
	KUNIT_EXPECT_TRUE(test, f_obmf_test_prompt(r));
	KUNIT_EXPECT_EQ(test, r->ret, 0);
	KUNIT_EXPECT_EQ(test, r->buf[0], 8);

	f_obmf_test_held(test, t, ch);
	nsent = t->nsent;
	r = f_obmf_test_reader(test, ch, 0);
	KUNIT_ASSERT_TRUE(test, f_obmf_test_parked(r));
	scoped_guard(spinlock_irqsave, &opts->read_spinlock)
		f_obmf_control(ch, F_OBMF_TEST_OFF);
	KUNIT_EXPECT_TRUE(test, f_obmf_test_prompt(r));
	KUNIT_EXPECT_EQ(test, r->ret, -ENODEV);
	KUNIT_EXPECT_EQ(test, t->nsent, nsent);
	KUNIT_EXPECT_TRUE(test, ch->held);
	f_obmf_test_enable(ch);
	f_obmf_test_rx(t, F_OBMF_CH, OBMF_HDR_RQRESP, NULL, 0);
	KUNIT_EXPECT_FALSE(test, ch->held);

	f_obmf_test_held(test, t, ch);
	nsent = t->nsent;
	r = f_obmf_test_reader(test, ch, 0);
	KUNIT_ASSERT_TRUE(test, f_obmf_test_parked(r));
	f_obmf_disable(&t->obmf->func);
	KUNIT_EXPECT_TRUE(test, f_obmf_test_prompt(r));
	KUNIT_EXPECT_EQ(test, r->ret, -ENODEV);
	KUNIT_EXPECT_EQ(test, t->nsent, nsent);
	scoped_guard(spinlock_irqsave, &opts->read_spinlock)
		opts->active = t->obmf;
	f_obmf_test_enable(ch);

	f_obmf_test_held(test, t, ch);
	nsent = t->nsent;
	r = f_obmf_test_reader(test, ch, 0);
	KUNIT_ASSERT_TRUE(test, f_obmf_test_parked(r));
	send_sig(SIGKILL, r->task, 1);
	KUNIT_EXPECT_TRUE(test, f_obmf_test_prompt(r));
	KUNIT_EXPECT_EQ(test, r->ret, -EINTR);
	KUNIT_EXPECT_EQ(test, t->nsent, nsent);
	KUNIT_EXPECT_TRUE(test, ch->held);

	/* Still held; unbound, with another configuration still bound */
	r = f_obmf_test_reader(test, ch, 0);
	KUNIT_ASSERT_TRUE(test, f_obmf_test_parked(r));
	opts->bind_count = 2;
	/* The requests are the case's: nothing for the unbind to free */
	memset(t->obmf->in_req, 0, sizeof(t->obmf->in_req));
	memset(t->obmf->out_req, 0, sizeof(t->obmf->out_req));
	f_obmf_unbind(NULL, &t->obmf->func);
	KUNIT_EXPECT_TRUE(test, f_obmf_test_prompt(r));
	KUNIT_EXPECT_EQ(test, r->ret, -ENODEV);
	KUNIT_EXPECT_EQ(test, t->nsent, nsent);
}

/*
 * The answer to a lost read comes later than one timeout: the read after
 * it is refused, never sent, and the late answer, when it comes, is not
 * taken as a read's; the read after that takes its own
 */
static void f_obmf_test_late_answer(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_ch *ch = t->ch;
	struct f_obmf_test_reader *r;
	u8 buf[4];
	int i;

	f_obmf_test_enable(ch);
	f_obmf_test_held(test, t, ch);
	r = f_obmf_test_reader(test, ch, 8);
	/* Until the reader has sent its request or ended */
	for (i = 0; i < 3000 && t->nreads < 2 && !completion_done(&r->done);
	     i++)
		usleep_range(1000, 2000);
	f_obmf_test_late(t);
	KUNIT_EXPECT_TRUE(test, f_obmf_test_prompt(r));
	KUNIT_EXPECT_EQ(test, r->ret, -EBUSY);
	KUNIT_EXPECT_NE(test, r->buf[0], 0xa0);
	KUNIT_EXPECT_FALSE(test, ch->held);
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 16, buf, 4), 0);
	KUNIT_EXPECT_EQ(test, buf[0], 16);
	KUNIT_EXPECT_EQ(test, t->nreads, 2);
	KUNIT_EXPECT_EQ(test, ch->stats.rx_late, 1);
	KUNIT_EXPECT_EQ(test, ch->stats.rx_answers, 1);
	KUNIT_EXPECT_EQ(test, ch->stats.held_reads, 1);
}

/*
 * A message goes to the channel its header names (OBMF-ICP 1.0.0, 5.1,
 * Table 3): a request to that channel's type, an answer to that channel's
 * request; a number with no channel is refused 0x05 (Table 4) and an
 * answer for it dropped
 */
static void f_obmf_test_dispatch(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_ch *ch3 = f_obmf_test_add_ch(test, t, 3);
	u8 cmd = OBMF_MEMDEV_READ;

	f_obmf_test_count_says(test);
	/* Table 59: the consumer only requests, on channel 3 as on 1 */
	f_obmf_test_rx(t, 3, 0, &cmd, 1);
	KUNIT_EXPECT_EQ(test, SENT_CH(t), 3);
	KUNIT_EXPECT_EQ(test, SENT_STATUS(t),
			OBMF_HDR_RQRESP | OBMF_STATUS_INVALID);
	f_obmf_test_rx(t, 2, 0, &cmd, 1);
	KUNIT_EXPECT_EQ(test, SENT_CH(t), 2);
	KUNIT_EXPECT_EQ(test, SENT_STATUS(t),
			OBMF_HDR_RQRESP | OBMF_STATUS_UNKNOWN_CHANNEL);
	f_obmf_test_rx(t, F_OBMF_MAX_CHANNELS + 1, 0, &cmd, 1);
	KUNIT_EXPECT_EQ(test, SENT_STATUS(t),
			OBMF_HDR_RQRESP | OBMF_STATUS_UNKNOWN_CHANNEL);
	KUNIT_EXPECT_EQ(test, t->nsent, 3);
	/* Each with its counter and its line */
	KUNIT_EXPECT_EQ(test, ch3->stats.rx_refused, 1);
	KUNIT_EXPECT_EQ(test, t->ch->stats.rx_refused, 0);
	KUNIT_EXPECT_EQ(test, t->said_request, 1);
	KUNIT_EXPECT_EQ(test, t->opts->stats.rx_no_channel, 2);
	KUNIT_EXPECT_EQ(test, t->said_no_channel, 2);
	f_obmf_test_rx(t, 1, 0, &cmd, 1);
	KUNIT_EXPECT_EQ(test, t->ch->stats.rx_refused, 1);
	KUNIT_EXPECT_EQ(test, t->said_request, 2);

	/* No request waiting: late on its own channel, else dropped */
	f_obmf_test_rx(t, 3, OBMF_HDR_RQRESP, NULL, 0);
	KUNIT_EXPECT_EQ(test, ch3->stats.rx_late, 1);
	KUNIT_EXPECT_EQ(test, t->ch->stats.rx_late, 0);
	KUNIT_EXPECT_EQ(test, t->said_unasked, 0);
	f_obmf_test_rx(t, 2, OBMF_HDR_RQRESP, NULL, 0);
	KUNIT_EXPECT_EQ(test, t->opts->stats.rx_malformed, 1);
	KUNIT_EXPECT_EQ(test, t->said_unasked, 1);
	KUNIT_EXPECT_EQ(test, t->nsent, 4);
}

/*
 * One request outstanding on each of two channels (OBMF-ICP 1.0.0, Table
 * 1 #15); answers in reverse order each reach their own request
 */
static void f_obmf_test_two_requests(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_ch *ch1 = t->ch, *ch3 = f_obmf_test_add_ch(test, t, 3);
	u8 msg[1 + sizeof(struct obmf_memdev_req)] = { OBMF_MEMDEV_READ };
	u8 d1[4] = { 1, 2, 3, 4 }, d3[4] = { 9, 8, 7, 6 };
	u8 a[4] = {}, b[4] = {};

	t->mode = F_OBMF_TEST_SILENT;
	f_obmf_test_enable(ch1);
	f_obmf_test_enable(ch3);
	KUNIT_ASSERT_EQ(test, f_obmf_test_send(ch1, msg, sizeof(msg), a, 4), 0);
	KUNIT_ASSERT_EQ(test, f_obmf_test_send(ch3, msg, sizeof(msg), b, 4), 0);
	KUNIT_EXPECT_EQ(test, t->nreads, 2);
	KUNIT_EXPECT_TRUE(test, ch1->rd_armed);
	KUNIT_EXPECT_TRUE(test, ch3->rd_armed);

	f_obmf_test_rx(t, 3, OBMF_HDR_RQRESP, d3, sizeof(d3));
	KUNIT_EXPECT_TRUE(test, ch3->rd_done);
	KUNIT_EXPECT_FALSE(test, ch1->rd_done);
	f_obmf_test_rx(t, 1, OBMF_HDR_RQRESP, d1, sizeof(d1));
	KUNIT_EXPECT_TRUE(test, ch1->rd_done);
	KUNIT_EXPECT_EQ(test, ch1->rd_err, 0);
	KUNIT_EXPECT_EQ(test, ch3->rd_err, 0);
	KUNIT_EXPECT_MEMEQ(test, a, d1, sizeof(d1));
	KUNIT_EXPECT_MEMEQ(test, b, d3, sizeof(d3));
	KUNIT_EXPECT_EQ(test, ch1->stats.tx_requests, 1);
	KUNIT_EXPECT_EQ(test, ch3->stats.tx_requests, 1);
	KUNIT_EXPECT_EQ(test, ch1->stats.rx_answers, 1);
	KUNIT_EXPECT_EQ(test, ch3->stats.rx_answers, 1);
	KUNIT_EXPECT_EQ(test, t->opts->stats.rx_malformed, 0);
}

/*
 * A channel that lost its answer holds; another channel reads meanwhile
 * without waiting (OBMF-ICP 1.0.0, Table 1 #14: "Delays in one
 * application shall not block communications in other channels")
 */
static void f_obmf_test_independent(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_ch *ch1 = t->ch, *ch3 = f_obmf_test_add_ch(test, t, 3);
	unsigned long start;
	u8 buf[4];

	f_obmf_test_enable(ch1);
	f_obmf_test_enable(ch3);
	t->mode = F_OBMF_TEST_SILENT;
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch1, 0, buf, 4), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, ch1->held);

	t->mode = F_OBMF_TEST_DATA;
	start = jiffies;
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch3, 8, buf, 4), 0);
	KUNIT_EXPECT_LT(test, jiffies - start, msecs_to_jiffies(500));
	KUNIT_EXPECT_EQ(test, buf[0], 8);
	KUNIT_EXPECT_EQ(test, t->rd_ch, 3);
	KUNIT_EXPECT_TRUE(test, ch1->held);
	KUNIT_EXPECT_EQ(test, ch1->stats.timeouts, 1);
	KUNIT_EXPECT_EQ(test, ch3->stats.timeouts, 0);
	KUNIT_EXPECT_FALSE(test, ch3->held);
}

/*
 * The channel 0 registers with channels 1 and 3 (OBMF-ICP 1.0.0, 5.15,
 * Tables 64 and 65): NUM_OF_CHANNELS the highest number, offset 0 for 2,
 * the blocks after the offsets in number order; a write of one channel's
 * CHANNEL_CONTROL changes only that channel, and reads back
 */
static void f_obmf_test_image(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_ch *ch1 = t->ch, *ch3 = f_obmf_test_add_ch(test, t, 3);
	u8 *r = t->opts->image, on = F_OBMF_TEST_EN, off = F_OBMF_TEST_OFF;
	u8 *h1 = r + F_OBMF_TEST_3H1, *h3 = r + F_OBMF_TEST_3H3;
	u8 w[F_OBMF_TEST_3CTL3 - F_OBMF_TEST_3CTL1 + 1] = {};

	KUNIT_ASSERT_EQ(test, t->opts->image_len, F_OBMF_TEST_3END);
	KUNIT_EXPECT_EQ(test, r[F_OBMF_TEST_T_NUM_OF_CHANNELS], 3);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(r + OBMF_CH0_TABLE),
			F_OBMF_TEST_3H1);
	KUNIT_EXPECT_EQ(test,
			get_unaligned_le32(r + OBMF_CH0_TABLE +
					   F_OBMF_TEST_T_TABLE_ENTRY),
			0);
	KUNIT_EXPECT_EQ(test,
			get_unaligned_le32(r + OBMF_CH0_TABLE +
					   2 * F_OBMF_TEST_T_TABLE_ENTRY),
			F_OBMF_TEST_3H3);
	KUNIT_EXPECT_EQ(test, r[F_OBMF_TEST_3H1], OBMF_TYPE_MEMDEV);
	KUNIT_EXPECT_EQ(test, h1[1], 1);
	KUNIT_EXPECT_STREQ(test, (char *)h1 + F_OBMF_TEST_T_CHANNEL_NAME,
			   "memdev.1");
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(h1 + OBMF_CH_MAX_REQUEST),
			512 + F_OBMF_TEST_T_LIMIT_HDR);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(h1 + OBMF_CH_CONFIG_SIZE), 16);
	KUNIT_EXPECT_EQ(test,
			get_unaligned_le32(h1 + OBMF_CH_HDR_LEN +
					   F_OBMF_TEST_T_MD_DEVICE_SIZE),
			SZ_64K);
	KUNIT_EXPECT_EQ(test, r[F_OBMF_TEST_3H3], OBMF_TYPE_MEMDEV);
	KUNIT_EXPECT_EQ(test, h3[1], 3);
	KUNIT_EXPECT_STREQ(test, (char *)h3 + F_OBMF_TEST_T_CHANNEL_NAME,
			   "cart");
	KUNIT_EXPECT_EQ(test, h3[F_OBMF_TEST_T_DEVICE_ROLE],
			OBMF_ROLE_CONSUMER);
	KUNIT_EXPECT_EQ(test, r[F_OBMF_TEST_3ST3], 0x21);
	KUNIT_EXPECT_EQ(test, r[F_OBMF_TEST_3CTL3], 0);
	KUNIT_EXPECT_EQ(test, h3[OBMF_CH_SPECIFIC_STATUS], 0x01);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(h3 + OBMF_CH_MAX_REQUEST),
			64 + F_OBMF_TEST_T_LIMIT_HDR);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(h3 + OBMF_CH_MAX_RESPONSE),
			64 + F_OBMF_TEST_T_LIMIT_HDR);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(h3 + OBMF_CH_CONFIG_SIZE), 16);
	KUNIT_EXPECT_EQ(test,
			get_unaligned_le32(h3 + OBMF_CH_HDR_LEN +
					   F_OBMF_TEST_T_MD_DEVICE_SIZE),
			SZ_8K);
	KUNIT_EXPECT_EQ(test,
			get_unaligned_le16(h3 + OBMF_CH_HDR_LEN +
					   F_OBMF_TEST_T_MD_ERASE_SIZE),
			1);
	KUNIT_EXPECT_EQ(test,
			get_unaligned_le16(h3 + OBMF_CH_HDR_LEN +
					   F_OBMF_TEST_T_MD_MAX_READ_SIZE),
			64);

	/* Short Reads across the blocks, to the end and past it */
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, OBMF_CH0_TABLE - 4, 64);
	KUNIT_EXPECT_EQ(test, SENT_STATUS(t), OBMF_HDR_RQRESP);
	KUNIT_EXPECT_MEMEQ(test, SENT_MMIO(t), r + OBMF_CH0_TABLE - 4, 64);
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, F_OBMF_TEST_3END - 0x38,
			      0x38);
	KUNIT_EXPECT_EQ(test, SENT_STATUS(t), OBMF_HDR_RQRESP);
	KUNIT_EXPECT_MEMEQ(test, SENT_MMIO(t), r + F_OBMF_TEST_3END - 0x38,
			   0x38);
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, F_OBMF_TEST_3END - 8, 9);
	KUNIT_EXPECT_EQ(test, SENT_STATUS(t),
			OBMF_HDR_RQRESP | OBMF_STATUS_INVALID);

	/* Channel 3's CHANNEL_CONTROL, then channel 1's at its place */
	f_obmf_test_mmio_write(t, F_OBMF_TEST_3CTL3, &on, 1);
	KUNIT_EXPECT_EQ(test, SENT_STATUS(t), OBMF_HDR_RQRESP);
	KUNIT_EXPECT_TRUE(test, ch3->online);
	KUNIT_EXPECT_FALSE(test, ch1->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_3CTL3),
			F_OBMF_TEST_EN_KEPT);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_3CTL1), 0);
	f_obmf_test_mmio_write(t, F_OBMF_TEST_3CTL1, &on, 1);
	KUNIT_EXPECT_TRUE(test, ch1->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_3CTL1),
			F_OBMF_TEST_EN_KEPT);

	/*
	 * One write over both CHANNEL_CONTROL bytes acts on each; the bytes
	 * between them are those in force, so that an apply takes them
	 */
	memcpy(w, r + F_OBMF_TEST_3CTL1, sizeof(w));
	w[0] = off;
	w[F_OBMF_TEST_3CTL3 - F_OBMF_TEST_3CTL1] = off;
	f_obmf_test_mmio_write(t, F_OBMF_TEST_3CTL1, w, sizeof(w));
	KUNIT_EXPECT_FALSE(test, ch1->online);
	KUNIT_EXPECT_FALSE(test, ch3->online);
	w[0] = on;
	w[F_OBMF_TEST_3CTL3 - F_OBMF_TEST_3CTL1] = on;
	f_obmf_test_mmio_write(t, F_OBMF_TEST_3CTL1, w, sizeof(w));
	KUNIT_EXPECT_EQ(test, SENT_STATUS(t), OBMF_HDR_RQRESP);
	KUNIT_EXPECT_TRUE(test, ch1->online);
	KUNIT_EXPECT_TRUE(test, ch3->online);
	w[0] = off;
	f_obmf_test_mmio_write(t, F_OBMF_TEST_3CTL1, w, sizeof(w));
	KUNIT_EXPECT_FALSE(test, ch1->online);
	KUNIT_EXPECT_TRUE(test, ch3->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_3CTL1), 0);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_3CTL3),
			F_OBMF_TEST_EN_KEPT);
	f_obmf_test_mmio_write(t, F_OBMF_TEST_3CTL1, &on, 1);
	KUNIT_EXPECT_TRUE(test, ch1->online);

	/* OBMF-ICP 1.0.0, 5.15 (p60) item 6: a reset takes both */
	f_obmf_disable(&t->obmf->func);
	KUNIT_EXPECT_FALSE(test, ch1->online);
	KUNIT_EXPECT_FALSE(test, ch3->online);
	KUNIT_EXPECT_EQ(test, r[F_OBMF_TEST_3CTL1], 0);
	KUNIT_EXPECT_EQ(test, r[F_OBMF_TEST_3CTL3], 0);
}

/*
 * The IN requests: four for answers and one for each channel the function
 * requests on. Answers the host leaves unread take the four; each channel
 * still sends its one request (OBMF-ICP 1.0.0, Table 1 #15)
 */
static void f_obmf_test_in_pool(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_ch *ch1 = t->ch, *ch3 = f_obmf_test_add_ch(test, t, 3);
	u8 msg[1 + sizeof(struct obmf_memdev_req)] = { OBMF_MEMDEV_READ };
	struct f_obmf *o;
	u8 a[4], b[4];
	int i;

	/* What a bind allocates with the two channels */
	o = kunit_kzalloc(test, sizeof(*o), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, o);
	o->opts = t->opts;
	o->in_ep = &t->in_ep;
	o->out_ep = &t->out_ep;
	t->in_ep.ops = &f_obmf_test_ep_ops;
	t->out_ep.ops = &f_obmf_test_ep_ops;
	INIT_LIST_HEAD(&o->in_free);
	INIT_LIST_HEAD(&o->rd_free);
	INIT_LIST_HEAD(&o->in_ready);
	INIT_LIST_HEAD(&o->out_held);
	INIT_LIST_HEAD(&o->out_free);
	INIT_LIST_HEAD(&o->out_cancelled);
	o->msg_len = f_obmf_transfer_size(t->opts);
	KUNIT_EXPECT_EQ(test, f_obmf_alloc_reqs(o), 0);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&o->in_free), F_OBMF_IN_REQS);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&o->rd_free), 2);
	f_obmf_free_reqs(o);

	/* The host reads nothing: four channel 0 answers wait in the UDC */
	t->hold_in = true;
	t->mode = F_OBMF_TEST_SILENT;
	f_obmf_test_enable(ch1);
	f_obmf_test_enable(ch3);
	for (i = 0; i < F_OBMF_IN_REQS; i++)
		f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, 0, 4);
	KUNIT_EXPECT_EQ(test, t->nsent, F_OBMF_IN_REQS);
	KUNIT_EXPECT_EQ(test, f_obmf_test_rx(t, 0, 0, NULL, 0), -EAGAIN);

	/* Each channel's request is still sent */
	KUNIT_EXPECT_EQ(test, f_obmf_test_send(ch1, msg, sizeof(msg), a, 4), 0);
	KUNIT_EXPECT_EQ(test, f_obmf_test_send(ch3, msg, sizeof(msg), b, 4), 0);
	KUNIT_EXPECT_EQ(test, t->nreads, 2);
	KUNIT_EXPECT_EQ(test, t->opts->stats.tx_errors, 0);
	KUNIT_EXPECT_EQ(test, ch1->stats.tx_requests, 1);
	KUNIT_EXPECT_EQ(test, ch3->stats.tx_requests, 1);
}

/*
 * The host reads no IN message: a read times out with its channel's IN
 * request still at the UDC. Once the late answer ends the hold, the next
 * read is sent with one of the answers' requests and times out too
 */
static void f_obmf_test_unread(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_ch *ch = t->ch;
	u8 buf[8];

	f_obmf_test_enable(ch);
	t->hold_in = true;
	t->mode = F_OBMF_TEST_SILENT;
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 0, buf, 4), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, list_empty(&t->obmf->rd_free));
	f_obmf_test_rx(t, F_OBMF_CH, OBMF_HDR_RQRESP, NULL, 0);
	KUNIT_EXPECT_FALSE(test, ch->held);
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 8, buf, 4), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, t->nreads, 2);
	KUNIT_EXPECT_EQ(test, ch->stats.timeouts, 2);
	KUNIT_EXPECT_EQ(test, ch->stats.tx_requests, 2);
	KUNIT_EXPECT_EQ(test, t->opts->stats.tx_errors, 0);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&t->obmf->in_free),
			F_OBMF_IN_REQS - 1);
}

static void f_obmf_test_say_unsent(struct f_obmf_ch *ch, u32 addr, int err)
{
	struct f_obmf_test *t = kunit_get_current_test()->priv;

	t->said_unsent++;
	t->said_unsent_addr = addr;
	t->said_unsent_err = err;
}

/*
 * A read that finds no IN request free is not sent: it fails at once, is
 * counted and reported, and holds nothing. The next read once a request is
 * free again is sent and answered.
 */
static void f_obmf_test_not_sent(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_ch *ch = t->ch;
	u8 buf[4];

	kunit_activate_static_stub(test, f_obmf_say_unsent,
				   f_obmf_test_say_unsent);
	f_obmf_test_enable(ch);
	scoped_guard(spinlock_irqsave, &t->opts->read_spinlock) {
		INIT_LIST_HEAD(&t->obmf->rd_free);
		INIT_LIST_HEAD(&t->obmf->in_free);
	}
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 8, buf, 4), -EIO);
	KUNIT_EXPECT_EQ(test, t->nreads, 0);
	KUNIT_EXPECT_FALSE(test, ch->held);
	KUNIT_EXPECT_EQ(test, ch->stats.unsent_reads, 1);
	KUNIT_EXPECT_EQ(test, ch->stats.tx_requests, 0);
	KUNIT_EXPECT_EQ(test, t->opts->stats.tx_errors, 0);
	KUNIT_EXPECT_EQ(test, t->said_unsent, 1);
	KUNIT_EXPECT_EQ(test, t->said_unsent_addr, 8);
	KUNIT_EXPECT_EQ(test, t->said_unsent_err, -EAGAIN);

	scoped_guard(spinlock_irqsave, &t->opts->read_spinlock)
		f_obmf_in_put(t->obmf, &t->in_req[F_OBMF_IN_REQS]);
	t->mode = F_OBMF_TEST_DATA;
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 16, buf, 4), 0);
	KUNIT_EXPECT_EQ(test, buf[0], 16);
	KUNIT_EXPECT_EQ(test, t->nreads, 1);
	KUNIT_EXPECT_EQ(test, ch->stats.unsent_reads, 1);
	KUNIT_EXPECT_EQ(test, t->said_unsent, 1);
}

static void f_obmf_test_say_lost(struct f_obmf_ch *ch, u32 addr)
{
	struct f_obmf_test *t = kunit_get_current_test()->priv;

	t->said_lost++;
	t->said_lost_addr = addr;
}

/*
 * A read the host cannot have whole holds nothing: its IN transfer ends in
 * an error while the read waits (the read fails at once) or after it
 * timed out (the hold ends); the UDC refuses it at the queue after its
 * reader stopped waiting (the hold ends). Each read that fails so is
 * reported once, one whose reader is gone not at all.
 */
static void f_obmf_test_unsent(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_opts *opts = t->opts;
	struct f_obmf_ch *ch = t->ch;
	u8 msg[1 + sizeof(struct obmf_memdev_req)] = { OBMF_MEMDEV_READ };
	unsigned long start;
	u8 buf[4];

	kunit_activate_static_stub(test, f_obmf_say_lost, f_obmf_test_say_lost);
	f_obmf_test_enable(ch);
	t->hold_in = true;
	t->mode = F_OBMF_TEST_IN_ERROR;
	start = jiffies;
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 4, buf, 4), -EIO);
	KUNIT_EXPECT_LT(test, jiffies - start, msecs_to_jiffies(500));
	KUNIT_EXPECT_FALSE(test, ch->held);
	KUNIT_EXPECT_EQ(test, opts->stats.tx_errors, 1);
	KUNIT_EXPECT_EQ(test, t->said_lost, 1);
	KUNIT_EXPECT_EQ(test, t->said_lost_addr, 4);

	t->mode = F_OBMF_TEST_SILENT;
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 0, buf, 4), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, ch->held);
	/* Sent: last_in is this read's IN request, which the UDC ends here */
	KUNIT_ASSERT_EQ(test, t->nreads, 2);
	t->last_in->status = -EPROTO;
	f_obmf_in_complete(&t->in_ep, t->last_in);
	KUNIT_EXPECT_FALSE(test, ch->held);
	KUNIT_EXPECT_EQ(test, opts->stats.tx_cancels, 0);
	/* One the UDC cancelled likewise, counted as a cancel, not an error */
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 0, buf, 4), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, ch->held);
	KUNIT_ASSERT_EQ(test, t->nreads, 3);
	t->last_in->status = -ECONNRESET;
	f_obmf_in_complete(&t->in_ep, t->last_in);
	KUNIT_EXPECT_FALSE(test, ch->held);
	KUNIT_EXPECT_EQ(test, opts->stats.tx_errors, 2);
	KUNIT_EXPECT_EQ(test, opts->stats.tx_cancels, 1);
	t->hold_in = false;
	t->mode = F_OBMF_TEST_DATA;
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 8, buf, 4), 0);
	KUNIT_EXPECT_EQ(test, buf[0], 8);

	/*
	 * Queued behind another sender, its reader timed out: then the UDC
	 * refuses it
	 */
	scoped_guard(spinlock_irqsave, &opts->read_spinlock)
		t->obmf->in_busy = true;
	KUNIT_ASSERT_EQ(test, f_obmf_test_send(ch, msg, sizeof(msg), buf, 4),
			0);
	scoped_guard(spinlock_irqsave, &opts->read_spinlock) {
		ch->rd_armed = false;
		f_obmf_hold(ch);
		t->obmf->in_busy = false;
		t->queue_err = -EINVAL;
		f_obmf_in_kick(t->obmf);
	}
	t->queue_err = 0;
	KUNIT_EXPECT_FALSE(test, ch->held);
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 16, buf, 4), 0);
	KUNIT_EXPECT_EQ(test, buf[0], 16);
	KUNIT_EXPECT_EQ(test, t->said_lost, 1);

	/* A cancel and a refusal while the read waits: each fails the read */
	t->hold_in = true;
	t->mode = F_OBMF_TEST_IN_CANCEL;
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 24, buf, 4), -EIO);
	KUNIT_EXPECT_FALSE(test, ch->held);
	KUNIT_EXPECT_EQ(test, opts->stats.tx_cancels, 2);
	KUNIT_EXPECT_EQ(test, t->said_lost, 2);
	KUNIT_EXPECT_EQ(test, t->said_lost_addr, 24);
	t->hold_in = false;
	t->mode = F_OBMF_TEST_DATA;
	t->queue_err = -EINVAL;
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch, 32, buf, 4), -EIO);
	t->queue_err = 0;
	KUNIT_EXPECT_FALSE(test, ch->held);
	KUNIT_EXPECT_EQ(test, t->said_lost, 3);
	KUNIT_EXPECT_EQ(test, t->said_lost_addr, 32);
	KUNIT_EXPECT_EQ(test, ch->stats.unsent_reads, 0);
}

/* An OUT request the UDC does not take back: counted unless disconnected */
static void f_obmf_test_out_refused(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	u8 msg[12] = { 0, 0, 8, 0, OBMF_MMIO_SHORT_READ, 0, 0, 0, 0, 0, 2, 0 };
	u8 buf[4];
	int nsent;

	/* Both OUT requests at the UDC */
	scoped_guard(spinlock_irqsave, &t->opts->read_spinlock)
		INIT_LIST_HEAD(&t->obmf->out_free);
	t->out_queued[0] = true;
	t->out_queued[1] = true;

	/*
	 * Each refusal arms the retry: stopped, as this case has the send's.
	 * The answers stay at the UDC meanwhile: their completions would
	 * queue the refused requests again.
	 */
	t->hold_in = true;
	t->out_queue_err = -ESHUTDOWN;
	f_obmf_test_out_done(t, 0, 0, msg, sizeof(msg));
	cancel_delayed_work_sync(&t->obmf->out_retry);
	KUNIT_EXPECT_EQ(test, t->opts->stats.tx_errors, 0);
	t->out_queue_err = -EINVAL;
	f_obmf_test_out_done(t, 1, 0, msg, sizeof(msg));
	cancel_delayed_work_sync(&t->obmf->out_retry);
	KUNIT_EXPECT_EQ(test, t->opts->stats.tx_errors, 1);
	KUNIT_EXPECT_EQ(test, t->opts->stats.rx_requeue_fail, 1);
	KUNIT_EXPECT_EQ(test, t->requeued, 0);
	f_obmf_test_out_places(test, t);

	/*
	 * The next send queues both again, with no selection
	 * between, and OUT goes on
	 */
	t->out_queue_err = 0;
	f_obmf_test_enable(t->ch);
	t->mode = F_OBMF_TEST_DATA;
	/* The read's IN request stays at the UDC: the send alone requeues */
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(t->ch, 8, buf, 4), 0);
	KUNIT_EXPECT_EQ(test, t->requeued, 2);
	KUNIT_EXPECT_EQ(test, t->opts->stats.rx_requeue, 2);
	f_obmf_test_out_places(test, t);
	t->hold_in = false;
	nsent = t->nsent;
	f_obmf_test_out_done(t, 0, 0, msg, sizeof(msg));
	KUNIT_EXPECT_EQ(test, t->nsent, nsent + 1);
	KUNIT_EXPECT_EQ(test, t->requeued, 3);
	f_obmf_test_out_places(test, t);
}

/* A reader waiting for another's request on the channel can be killed */
static void f_obmf_test_lock_killed(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_ch *ch = t->ch;
	struct f_obmf_test_reader *r;
	bool prompt;
	int i;

	mutex_lock(&ch->rd_lock);
	r = f_obmf_test_reader(test, ch, 0);
	for (i = 0; i < 2000 && !READ_ONCE(r->started); i++)
		usleep_range(500, 1000);
	send_sig(SIGKILL, r->task, 1);
	prompt = f_obmf_test_prompt(r);
	mutex_unlock(&ch->rd_lock);
	KUNIT_EXPECT_TRUE(test, prompt);
	KUNIT_EXPECT_EQ(test, r->ret, -EINTR);
	KUNIT_EXPECT_EQ(test, t->nsent, 0);
}

/*
 * rmdir of an online channel's group while bound. The gadget's
 * unbind deletes the channel's auxiliary device, from the bound channels,
 * before the channel is freed; a holder of the device keeps only the
 * device. The other channel binds again, alone.
 */
/* The MTD device under an auxiliary device, as user space finds it */
static int f_obmf_test_mtd(struct device *dev, void *data)
{
	struct mtd_info **mtd = data;

	if (!dev->type || strcmp(dev->type->name, "mtd"))
		return 0;
	*mtd = dev_get_drvdata(dev);
	return 1;
}

static void f_obmf_test_rmdir_run(struct kunit *test, bool hold)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_opts *opts = t->opts;
	struct mtd_info *mtd = NULL;
	struct f_obmf_memdev *md;
	struct usb_function *f;
	struct f_obmf_ch *ch2;
	struct device *parent;
	size_t retlen = 0;
	u8 buf[4];
	int ret;

	parent = kunit_device_register(test, "f_obmf_test_gadget");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);
	ch2 = f_obmf_test_add_ch(test, t, 2);
	scoped_guard(mutex, &opts->lock)
		f_obmf_table_free(opts);
	f = f_obmf_alloc(&opts->func_inst);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, f);
	ret = f_obmf_instance_bind(opts, parent);
	KUNIT_ASSERT_EQ(test, ret, 0);
	f_obmf_test_enable(t->ch);
	f_obmf_test_enable(ch2);
	flush_work(&opts->work);
	KUNIT_ASSERT_NOT_NULL(test, ch2->adev);
	KUNIT_ASSERT_NOT_NULL(test, t->ch->adev);
	md = f_obmf_test_md(ch2);
	get_device(&md->adev.dev);
	/* With the MTD driver bound: its device held open, as a reader has it */
	if (IS_REACHABLE(CONFIG_MTD) && IS_ENABLED(CONFIG_MTD_OBMF) && hold) {
		device_for_each_child(&md->adev.dev, &mtd, f_obmf_test_mtd);
		KUNIT_ASSERT_NOT_NULL(test, mtd);
		mtd = get_mtd_device(mtd, -1);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mtd);
	}

	kunit_activate_static_stub(test, f_obmf_gadget_unregister,
				   f_obmf_test_unregister);
	f_obmf_ch_drop(&opts->func_inst.group, &ch2->group.cg_item);
	KUNIT_EXPECT_EQ(test, t->unregistered, 1);
	KUNIT_EXPECT_EQ(test, opts->bind_count, 0);
	KUNIT_EXPECT_FALSE(test, device_is_registered(&md->adev.dev));
	KUNIT_EXPECT_NULL(test, t->ch->adev);
	/* Channel 2 is freed: a read through the held device touches none of it */
	if (IS_REACHABLE(CONFIG_MTD) && IS_ENABLED(CONFIG_MTD_OBMF) && mtd) {
		KUNIT_EXPECT_EQ(test,
				mtd_read(mtd, 0, sizeof(buf), &retlen, buf),
				-ENODEV);
		put_mtd_device(mtd);
	}
	put_device(&md->adev.dev);

	ret = f_obmf_instance_bind(opts, parent);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_PTR_EQ(test, f_obmf_ch_get(opts, 1), t->ch);
	KUNIT_EXPECT_NULL(test, f_obmf_ch_get(opts, 2));
	KUNIT_EXPECT_EQ(test, opts->image[F_OBMF_TEST_T_NUM_OF_CHANNELS], 1);
	f_obmf_instance_unbind(opts);
	f->free_func(f);
}

static void f_obmf_test_rmdir_bound(struct kunit *test)
{
	f_obmf_test_rmdir_run(test, false);
}

/* The same, channel 2's MTD device held open across the drop and read after */
static void f_obmf_test_rmdir_bound_mtd(struct kunit *test)
{
	if (!IS_REACHABLE(CONFIG_MTD) || !IS_ENABLED(CONFIG_MTD_OBMF))
		kunit_skip(test, "needs the MTD driver built in");
	f_obmf_test_rmdir_run(test, true);
}

/* The value of @dev's attribute @attr, newline cut, "" if it has none */
static void f_obmf_test_attr(struct device *dev, const char *attr, char *buf)
{
	struct kernfs_node *kn = kernfs_find_and_get(dev->kobj.sd, attr);
	struct attribute **a;

	buf[0] = 0;
	if (!kn)
		return;
	kernfs_put(kn);
	for (a = f_obmf_aux_attrs; *a; a++) {
		if (!strcmp((*a)->name, attr))
			container_of(*a, struct device_attribute, attr)
				->show(dev, NULL, buf);
	}
	strreplace(buf, '\n', 0);
}

/*
 * Each channel online has its own device, its id from the
 * function's IDA, with "name" and "channel" set before the add; an id is
 * not taken again while its device is held; two instances never share one
 */
static void f_obmf_test_ids(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_opts *opts = t->opts;
	struct f_obmf_ch *ch3 = f_obmf_test_add_ch(test, t, 3);
	struct usb_function_instance *fi;
	struct f_obmf_opts *o2;
	struct f_obmf_ch *c2;
	struct device *dev;
	char *buf;
	int old;

	buf = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	f_obmf_test_online(test, t);
	f_obmf_test_enable(ch3);
	flush_work(&opts->work);
	KUNIT_ASSERT_NOT_NULL(test, ch3->adev);
	KUNIT_EXPECT_NE(test, ch3->adev->id, t->ch->adev->id);
	KUNIT_EXPECT_PTR_EQ(test, ch3->adev->dev.groups, &f_obmf_aux_groups[0]);
	dev = &t->ch->adev->dev;
	f_obmf_test_attr(dev, "name", buf);
	KUNIT_EXPECT_STREQ(test, buf, "memdev.1");
	f_obmf_test_attr(dev, "channel", buf);
	KUNIT_EXPECT_STREQ(test, buf, "1");
	dev = &ch3->adev->dev;
	f_obmf_test_attr(dev, "name", buf);
	KUNIT_EXPECT_STREQ(test, buf, "cart");
	f_obmf_test_attr(dev, "channel", buf);
	KUNIT_EXPECT_STREQ(test, buf, "3");
	KUNIT_EXPECT_STREQ(test, f_obmf_test_md(ch3)->name, "cart");

	/* Off and on while the old device is held (t->md): a new id */
	old = t->md->adev.id;
	scoped_guard(spinlock_irqsave, &opts->read_spinlock)
		f_obmf_control(t->ch, F_OBMF_TEST_OFF);
	flush_work(&opts->work);
	f_obmf_test_enable(t->ch);
	flush_work(&opts->work);
	KUNIT_ASSERT_NOT_NULL(test, t->ch->adev);
	KUNIT_EXPECT_NE(test, t->ch->adev->id, old);
	KUNIT_EXPECT_NE(test, t->ch->adev->id, ch3->adev->id);
	KUNIT_EXPECT_STRNEQ(test, dev_name(&t->ch->adev->dev),
			    dev_name(&t->md->adev.dev));

	/* Another instance, as another gadget's */
	fi = f_obmf_alloc_inst();
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fi);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, f_obmf_test_free_inst,
						  fi));
	o2 = container_of(fi, struct f_obmf_opts, func_inst);
	c2 = f_obmf_test_mkdir(test, o2, "memdev.1");
	f_obmf_test_table(test, o2);
	o2->parent = opts->parent;
	o2->active = t->obmf;
	f_obmf_test_enable(c2);
	flush_work(&o2->work);
	KUNIT_ASSERT_NOT_NULL(test, c2->adev);
	KUNIT_EXPECT_NE(test, c2->adev->id, t->ch->adev->id);
	KUNIT_EXPECT_NE(test, c2->adev->id, ch3->adev->id);
	KUNIT_EXPECT_NE(test, c2->adev->id, old);
	scoped_guard(spinlock_irqsave, &o2->read_spinlock)
		f_obmf_control(c2, F_OBMF_TEST_OFF);
	flush_work(&o2->work);
	KUNIT_EXPECT_NULL(test, c2->adev);
	scoped_guard(spinlock_irqsave, &opts->read_spinlock)
		f_obmf_control(ch3, F_OBMF_TEST_OFF);
	flush_work(&opts->work);
}

/* @name in debugfs directory @dir, which exists */
static bool f_obmf_test_dbg(struct dentry *dir, const char *name)
{
	struct dentry *d = debugfs_lookup(name, dir);

	dput(d);
	return !IS_ERR_OR_NULL(d);
}

/* No name of @names[@n] twice */
static void f_obmf_test_distinct(struct kunit *test, const char *const *names,
				 int n)
{
	int i, j;

	for (i = 0; i < n; i++)
		for (j = i + 1; j < n; j++)
			KUNIT_EXPECT_STRNEQ(test, names[i], names[j]);
}

/*
 * The counters while bound: the function's in the gadget's directory,
 * each channel's in ch<number>/ (as the host's channel counters); one file
 * for each counter of the two structures, each list with as many distinct
 * names as its structure has counters
 */
static void f_obmf_test_counter_dirs(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_opts *opts = t->opts;
	static const char *const top[] = { "rx_malformed",    "ch0_requests",
					   "tx_errors",	      "tx_cancels",
					   "rx_no_channel",   "rx_requeue",
					   "rx_requeue_fail", "rx_stale",
					   "set_alt_errors",  "rx_parked" };
	static const char *const per[] = {
		"tx_requests",	 "rx_answers",	 "timeouts",	   "rx_late",
		"status_errors", "size_cuts",	 "held_reads",	   "rx_refused",
		"add_errors",	 "applies",	 "apply_rejected", "resets",
		"reset_reads",	 "unsent_reads",
	};
	struct dentry *c1, *c3;
	struct device *parent;
	int i;

	if (!IS_ENABLED(CONFIG_DEBUG_FS))
		kunit_skip(test, "no debugfs");
	KUNIT_EXPECT_EQ(test, ARRAY_SIZE(top),
			sizeof(struct f_obmf_stats) / sizeof(unsigned long));
	KUNIT_EXPECT_EQ(test, ARRAY_SIZE(per),
			sizeof(struct f_obmf_ch_stats) / sizeof(unsigned long));
	f_obmf_test_distinct(test, top, ARRAY_SIZE(top));
	f_obmf_test_distinct(test, per, ARRAY_SIZE(per));
	parent = kunit_device_register(test, "f_obmf_test_gadget");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);
	f_obmf_test_add_ch(test, t, 3);
	scoped_guard(mutex, &opts->lock)
		f_obmf_table_free(opts);
	KUNIT_ASSERT_EQ(test, f_obmf_instance_bind(opts, parent), 0);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, opts->debugfs);
	c1 = debugfs_lookup("ch1", opts->debugfs);
	c3 = debugfs_lookup("ch3", opts->debugfs);
	KUNIT_EXPECT_NOT_ERR_OR_NULL(test, c1);
	KUNIT_EXPECT_NOT_ERR_OR_NULL(test, c3);
	KUNIT_EXPECT_FALSE(test, f_obmf_test_dbg(opts->debugfs, "ch2"));
	for (i = 0; i < ARRAY_SIZE(top); i++) {
		KUNIT_EXPECT_TRUE(test, f_obmf_test_dbg(opts->debugfs, top[i]));
		KUNIT_EXPECT_FALSE(test, f_obmf_test_dbg(c1, top[i]));
	}
	for (i = 0; i < ARRAY_SIZE(per); i++) {
		KUNIT_EXPECT_TRUE(test, f_obmf_test_dbg(c1, per[i]));
		KUNIT_EXPECT_TRUE(test, f_obmf_test_dbg(c3, per[i]));
		KUNIT_EXPECT_FALSE(test,
				   f_obmf_test_dbg(opts->debugfs, per[i]));
	}
	dput(c1);
	dput(c3);
	f_obmf_instance_unbind(opts);
}

/* CHANNEL_CONTROL bytes of the cases below */
#define F_OBMF_TEST_ON OBMF_CH_CONTROL_ENABLE
#define F_OBMF_TEST_APPLY (OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_APPLY)
#define F_OBMF_TEST_CLEAR (OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_CLEAR_ERROR)

/* A Short Write of the one byte @v at @addr */
static void f_obmf_test_put(struct f_obmf_test *t, u32 addr, u8 v)
{
	f_obmf_test_mmio_write(t, addr, &v, 1);
}

/*
 * A host's runtime configuration (OBMF-ICP 1.0.0, 5.15, runtime
 * steps 2-4). Written bytes are staged and a read shows those in force;
 * an apply of the configuration in force is taken (CHANNEL_STATUS 0x21),
 * one of any other refused (0x83: VALID 0, HEALTH 3, the error
 * indicator), the channel online and its bytes unchanged either way.
 * RUNTIME_CONFIG_APPLIED (CONFIG_STATUS bit 4) follows each apply.
 */
static void f_obmf_test_apply(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_ch *ch = t->ch;
	u8 *r = t->opts->image;
	u8 w[F_OBMF_TEST_END1 - F_OBMF_TEST_NAME1];

	/* RUNTIME_CONFIG_APPLIED and CHANNEL_ENABLE by the 1.0.0 rules */
	if (!IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "the 1.0.0 layout's rule");

	f_obmf_test_count_says(test);
	f_obmf_test_put(t, F_OBMF_TEST_CTL1, F_OBMF_TEST_ON);
	KUNIT_ASSERT_TRUE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CST), 0);

	/* Nothing written: taken; the bit reads 0 */
	f_obmf_test_put(t, F_OBMF_TEST_CTL1, F_OBMF_TEST_APPLY);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x21);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CTL1), 0x01);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CST), 0x10);
	KUNIT_EXPECT_EQ(test, ch->stats.applies, 1);
	KUNIT_EXPECT_EQ(test, t->said_rejected, 0);

	/* A changed CONFIGURATION_DATA byte (DEVICE_SIZE): refused */
	f_obmf_test_put(t, F_OBMF_TEST_SIZE1 + 2, 0x02);
	KUNIT_EXPECT_TRUE(test, ch->staged);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_SIZE1 + 2), 0x01);
	f_obmf_test_put(t, F_OBMF_TEST_CTL1, F_OBMF_TEST_APPLY);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x83);
	KUNIT_EXPECT_TRUE(test, ch->online);
	KUNIT_EXPECT_FALSE(test, ch->staged);
	KUNIT_EXPECT_EQ(test,
			get_unaligned_le32(r + F_OBMF_TEST_CFG1 +
					   F_OBMF_TEST_T_MD_DEVICE_SIZE),
			SZ_64K);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CST), 0);
	KUNIT_EXPECT_EQ(test, ch->stats.apply_rejected, 1);
	KUNIT_EXPECT_EQ(test, t->said_rejected, 1);

	/* CLEAR_CHANNEL_ERROR clears the indicator alone */
	f_obmf_test_put(t, F_OBMF_TEST_CTL1, F_OBMF_TEST_CLEAR);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x03);
	/* The value in force written, then an apply: taken */
	f_obmf_test_put(t, F_OBMF_TEST_SIZE1 + 2, 0x01);
	f_obmf_test_put(t, F_OBMF_TEST_CTL1, F_OBMF_TEST_APPLY);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x21);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CST), 0x10);
	KUNIT_EXPECT_EQ(test, ch->stats.applies, 2);

	/* A changed CHANNEL_NAME byte: refused, the name in force kept */
	f_obmf_test_put(t, F_OBMF_TEST_NAME1, 'x');
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_NAME1), 'm');
	f_obmf_test_put(t, F_OBMF_TEST_CTL1, F_OBMF_TEST_APPLY);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x83);
	KUNIT_EXPECT_STREQ(test, (char *)r + F_OBMF_TEST_NAME1, "memdev.1");

	/* An interface reset drops the bytes written and the outcome */
	f_obmf_test_put(t, F_OBMF_TEST_NAME1, 'x');
	f_obmf_disable(&t->obmf->func);
	KUNIT_EXPECT_FALSE(test, ch->staged);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x21);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CST), 0);
	scoped_guard(spinlock_irqsave, &t->opts->read_spinlock)
		t->opts->active = t->obmf;
	f_obmf_test_put(t, F_OBMF_TEST_CTL1, F_OBMF_TEST_APPLY);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x21);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CST), 0x10);

	/*
	 * One write over CHANNEL_NAME, CHANNEL_CONTROL and a changed
	 * CONFIGURATION_DATA byte after it: every byte is stored before the
	 * apply acts, so it is refused; the same write with the bytes in
	 * force is taken
	 */
	memcpy(w, r + F_OBMF_TEST_NAME1, sizeof(w));
	w[F_OBMF_TEST_CTL1 - F_OBMF_TEST_NAME1] = F_OBMF_TEST_APPLY;
	w[F_OBMF_TEST_MRS1 - F_OBMF_TEST_NAME1] ^= 0x01;
	f_obmf_test_mmio_write(t, F_OBMF_TEST_NAME1, w, sizeof(w));
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x83);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CST), 0);
	w[F_OBMF_TEST_MRS1 - F_OBMF_TEST_NAME1] ^= 0x01;
	w[F_OBMF_TEST_CTL1 - F_OBMF_TEST_NAME1] = F_OBMF_TEST_APPLY |
						  OBMF_CH_CONTROL_CLEAR_ERROR;
	f_obmf_test_mmio_write(t, F_OBMF_TEST_NAME1, w, sizeof(w));
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x21);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CST), 0x10);
	KUNIT_EXPECT_STREQ(test, (char *)r + F_OBMF_TEST_NAME1, "memdev.1");
	KUNIT_EXPECT_EQ(test,
			get_unaligned_le16(r + F_OBMF_TEST_CFG1 +
					   F_OBMF_TEST_T_MD_MAX_READ_SIZE),
			512);

	/*
	 * CHANNEL_RESET after a refused apply reapplies the configuration in
	 * force: HEALTH_STATUS 1 and CONFIGURATION_VALID again; the error
	 * indicator stays until CLEAR_CHANNEL_ERROR, the CONFIG_STATUS bit
	 * until the next apply
	 */
	f_obmf_test_put(t, F_OBMF_TEST_NAME1, 'x');
	f_obmf_test_put(t, F_OBMF_TEST_CTL1, F_OBMF_TEST_APPLY);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x83);
	f_obmf_test_put(t, F_OBMF_TEST_CTL1,
			OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0xb1);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CST), 0);
	f_obmf_test_put(t, F_OBMF_TEST_CTL1,
			OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_CLEAR_ERROR);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x31);

	/*
	 * A reset leaves the CONFIG_STATUS bit as the last apply set it:
	 * clear after a refused one, even with the channel valid again and
	 * its error indicator cleared, and set after a taken one
	 */
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, F_OBMF_TEST_ST1, 1);
	f_obmf_test_put(t, F_OBMF_TEST_NAME1, 'x');
	f_obmf_test_put(t, F_OBMF_TEST_CTL1, F_OBMF_TEST_APPLY);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x83);
	f_obmf_test_put(t, F_OBMF_TEST_CTL1, F_OBMF_TEST_CLEAR);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x03);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CST), 0);
	f_obmf_test_put(t, F_OBMF_TEST_CTL1,
			OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x31);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CST), 0);
	f_obmf_test_put(t, F_OBMF_TEST_CTL1, F_OBMF_TEST_APPLY);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CST), 0x10);
	f_obmf_test_put(t, F_OBMF_TEST_CTL1,
			OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x31);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CST), 0x10);

	/*
	 * It drops the bytes written and not applied: the configuration in
	 * force is what an apply after it finds, and CHANNEL_ENABLE is as
	 * the write sets it
	 */
	f_obmf_test_put(t, F_OBMF_TEST_SIZE1 + 2, 0x02);
	KUNIT_EXPECT_TRUE(test, ch->staged);
	f_obmf_test_put(t, F_OBMF_TEST_CTL1,
			OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_FALSE(test, ch->staged);
	KUNIT_EXPECT_TRUE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CTL1), 0x01);
	f_obmf_test_put(t, F_OBMF_TEST_CTL1,
			F_OBMF_TEST_APPLY | OBMF_CH_CONTROL_CLEAR_ERROR);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x31);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CST), 0x10);
	KUNIT_EXPECT_EQ(test,
			get_unaligned_le32(r + F_OBMF_TEST_CFG1 +
					   F_OBMF_TEST_T_MD_DEVICE_SIZE),
			SZ_64K);

	/* An apply in the reset's own write is judged on the bytes written */
	f_obmf_test_put(t, F_OBMF_TEST_SIZE1 + 2, 0x02);
	f_obmf_test_put(t, F_OBMF_TEST_CTL1,
			F_OBMF_TEST_APPLY | OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0xb1);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CST), 0);
	KUNIT_EXPECT_FALSE(test, ch->staged);
}

/*
 * Two channels: RUNTIME_CONFIG_APPLIED needs every enabled channel that
 * received an apply valid with no error indicator; an interface reset ends
 * both channels' reads with -ENODEV, takes both offline, drops both
 * channels' staged bytes and clears the bit
 */
static void f_obmf_test_apply_two(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_ch *ch1 = t->ch, *ch3 = f_obmf_test_add_ch(test, t, 3);
	struct f_obmf_test_reader *r1, *r3;

	/* RUNTIME_CONFIG_APPLIED and CHANNEL_ENABLE by the 1.0.0 rules */
	if (!IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "the 1.0.0 layout's rule");

	f_obmf_test_put(t, F_OBMF_TEST_3CTL1, F_OBMF_TEST_ON);
	f_obmf_test_put(t, F_OBMF_TEST_3CTL3, F_OBMF_TEST_APPLY);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CST), 0x10);
	f_obmf_test_put(t, F_OBMF_TEST_3H1 + F_OBMF_TEST_T_CHANNEL_NAME, 'x');
	f_obmf_test_put(t, F_OBMF_TEST_3CTL1, F_OBMF_TEST_APPLY);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_3ST1), 0x83);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CST), 0);
	/* Channel 1 still refused: channel 3's apply does not set it */
	f_obmf_test_put(t, F_OBMF_TEST_3CTL3, F_OBMF_TEST_APPLY);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_3ST3), 0x21);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CST), 0);
	/* Channel 1 disabled: it no longer counts */
	f_obmf_test_put(t, F_OBMF_TEST_3CTL1, 0);
	f_obmf_test_put(t, F_OBMF_TEST_3CTL3, F_OBMF_TEST_APPLY);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CST), 0x10);
	f_obmf_test_put(t, F_OBMF_TEST_3CTL1,
			F_OBMF_TEST_APPLY | OBMF_CH_CONTROL_CLEAR_ERROR);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_3ST1), 0x21);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CST), 0x10);

	/* Staged on both, a read waiting on each: the interface goes */
	f_obmf_test_put(t, F_OBMF_TEST_3H1 + F_OBMF_TEST_T_CHANNEL_NAME, 'x');
	f_obmf_test_put(t, F_OBMF_TEST_3H3 + F_OBMF_TEST_T_CHANNEL_NAME, 'y');
	KUNIT_EXPECT_TRUE(test, ch1->staged);
	KUNIT_EXPECT_TRUE(test, ch3->staged);
	t->mode = F_OBMF_TEST_SILENT;
	r1 = f_obmf_test_reader(test, ch1, 0);
	r3 = f_obmf_test_reader(test, ch3, 0);
	KUNIT_ASSERT_TRUE(test, f_obmf_test_parked(r1));
	KUNIT_ASSERT_TRUE(test, f_obmf_test_parked(r3));
	f_obmf_disable(&t->obmf->func);
	KUNIT_EXPECT_TRUE(test, f_obmf_test_prompt(r1));
	KUNIT_EXPECT_TRUE(test, f_obmf_test_prompt(r3));
	KUNIT_EXPECT_EQ(test, r1->ret, -ENODEV);
	KUNIT_EXPECT_EQ(test, r3->ret, -ENODEV);
	KUNIT_EXPECT_FALSE(test, ch1->online);
	KUNIT_EXPECT_FALSE(test, ch3->online);
	KUNIT_EXPECT_FALSE(test, ch1->staged);
	KUNIT_EXPECT_FALSE(test, ch3->staged);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_3CTL1), 0);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_3CTL3), 0);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CST), 0);
}

/*
 * An apply refused while the same write leaves the channel's
 * CHANNEL_ENABLE 0 clears RUNTIME_CONFIG_APPLIED too (OBMF-ICP 1.0.0,
 * 5.15, Table 64: "0 otherwise, including a rejected apply")
 */
static void f_obmf_test_apply_off(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);

	/* RUNTIME_CONFIG_APPLIED and CHANNEL_ENABLE by the 1.0.0 rules */
	if (!IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "the 1.0.0 layout's rule");

	f_obmf_test_put(t, F_OBMF_TEST_CTL1, F_OBMF_TEST_APPLY);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CST), 0x10);
	/* DEVICE_SIZE changed, then APPLY with ENABLE 0 */
	f_obmf_test_put(t, F_OBMF_TEST_SIZE1 + 2, 0x02);
	f_obmf_test_put(t, F_OBMF_TEST_CTL1, OBMF_CH_CONTROL_APPLY);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x83);
	KUNIT_EXPECT_EQ(test, t->ch->stats.apply_rejected, 1);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CST), 0);
	/* Enabled again, a valid apply sets it */
	f_obmf_test_put(t, F_OBMF_TEST_CTL1,
			F_OBMF_TEST_APPLY | OBMF_CH_CONTROL_CLEAR_ERROR);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_ST1), 0x21);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, F_OBMF_TEST_CST), 0x10);
}

/*
 * The strict hold, per channel. Channel 1 holds after a lost
 * answer, with no timer; channel 3 and channel 0 are served meanwhile; a
 * read on channel 1 waits one timeout, then -EBUSY with nothing sent;
 * a channel offline ends a reader waiting on its hold and keeps the hold,
 * and does not touch the other's; CHANNEL_RESET ends the hold, and a
 * reader waiting on it sends, with a full timeout of its own, the other
 * channel's hold untouched; the interface going ends both
 */
static void f_obmf_test_hold_two(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_opts *opts = t->opts;
	struct f_obmf_ch *ch1 = t->ch, *ch3 = f_obmf_test_add_ch(test, t, 3);
	struct f_obmf_test_reader *r;
	unsigned long start, left;
	int nsent;
	u8 buf[4];

	f_obmf_test_enable(ch1);
	f_obmf_test_enable(ch3);
	f_obmf_test_held(test, t, ch1);
	msleep(2 * OBMF_DEFAULT_TIMEOUT_MS);
	KUNIT_EXPECT_TRUE(test, ch1->held);

	t->mode = F_OBMF_TEST_DATA;
	start = jiffies;
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch3, 8, buf, 4), 0);
	KUNIT_EXPECT_LT(test, jiffies - start, msecs_to_jiffies(500));
	KUNIT_EXPECT_EQ(test, buf[0], 8);

	nsent = t->nsent;
	start = jiffies;
	KUNIT_EXPECT_EQ(test, f_obmf_test_chunk(ch1, 0, buf, 4), -EBUSY);
	KUNIT_EXPECT_GE(test, jiffies - start, msecs_to_jiffies(900));
	KUNIT_EXPECT_EQ(test, t->nsent, nsent);
	KUNIT_EXPECT_EQ(test, ch1->stats.held_reads, 1);
	KUNIT_EXPECT_EQ(test, ch3->stats.held_reads, 0);

	/* Both held: channel 0 is still answered */
	f_obmf_test_held(test, t, ch3);
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, 0, 4);
	KUNIT_EXPECT_EQ(test, SENT_CH(t), 0);
	KUNIT_EXPECT_EQ(test, SENT_STATUS(t), OBMF_HDR_RQRESP);

	/*
	 * Channel 3 offline and online: its hold stays, until its late
	 * answer; channel 1's is not touched
	 */
	scoped_guard(spinlock_irqsave, &opts->read_spinlock)
		f_obmf_control(ch3, F_OBMF_TEST_OFF);
	KUNIT_EXPECT_TRUE(test, ch3->held);
	KUNIT_EXPECT_TRUE(test, ch1->held);
	f_obmf_test_enable(ch3);
	KUNIT_EXPECT_TRUE(test, ch3->held);
	f_obmf_test_rx(t, 3, OBMF_HDR_RQRESP, NULL, 0);
	KUNIT_EXPECT_FALSE(test, ch3->held);
	KUNIT_EXPECT_TRUE(test, ch1->held);

	/*
	 * A reader waits on channel 1's hold; channel 1 offline ends it with
	 * -ENODEV at once, nothing sent, and the hold stays across the off
	 * and the on, until the late answer
	 */
	r = f_obmf_test_reader(test, ch1, 0);
	KUNIT_ASSERT_TRUE(test, f_obmf_test_parked(r));
	nsent = t->nsent;
	scoped_guard(spinlock_irqsave, &opts->read_spinlock)
		f_obmf_control(ch1, F_OBMF_TEST_OFF);
	KUNIT_EXPECT_TRUE(test, f_obmf_test_prompt(r));
	KUNIT_EXPECT_EQ(test, r->ret, -ENODEV);
	KUNIT_EXPECT_EQ(test, t->nsent, nsent);
	KUNIT_EXPECT_TRUE(test, ch1->held);
	f_obmf_test_enable(ch1);
	KUNIT_EXPECT_TRUE(test, ch1->held);
	f_obmf_test_rx(t, 1, OBMF_HDR_RQRESP, NULL, 0);
	KUNIT_EXPECT_FALSE(test, ch1->held);
	f_obmf_test_held(test, t, ch1);

	/*
	 * A reader waits on channel 1's hold, and channel 3 is held too.
	 * CHANNEL_RESET of channel 1 ends its hold: the reader sends at once,
	 * and its request, unanswered, gets a full timeout of its own. In
	 * Errata 1 (3 Dec 2026) the reset disables channel 1 too: the reader
	 * ends -ENODEV at once, nothing sent. Channel 3 keeps its hold and its
	 * CHANNEL_STATUS.
	 */
	f_obmf_test_held(test, t, ch3);
	r = f_obmf_test_reader(test, ch1, 0);
	KUNIT_ASSERT_TRUE(test, f_obmf_test_parked(r));
	nsent = t->nsent;
	start = jiffies;
	scoped_guard(spinlock_irqsave, &opts->read_spinlock)
		f_obmf_control(ch1,
			       OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_TRUE(test, ch3->held);
	KUNIT_EXPECT_EQ(test, ch3->ch_status, 0);
	left = wait_for_completion_timeout(&r->done, msecs_to_jiffies(3000));
	KUNIT_ASSERT_GT(test, left, 0);
	if (IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0)) {
		KUNIT_EXPECT_EQ(test, r->ret, -ETIMEDOUT);
		KUNIT_EXPECT_GE(test, jiffies - start, msecs_to_jiffies(900));
		KUNIT_EXPECT_EQ(test, t->nsent, nsent + 1);
		KUNIT_EXPECT_EQ(test, t->rd_ch, 1);
		KUNIT_EXPECT_TRUE(test, ch1->held);
	} else {
		KUNIT_EXPECT_EQ(test, r->ret, -ENODEV);
		KUNIT_EXPECT_LT(test, jiffies - start, msecs_to_jiffies(500));
		KUNIT_EXPECT_EQ(test, t->nsent, nsent);
		KUNIT_EXPECT_FALSE(test, ch1->held);
		KUNIT_EXPECT_FALSE(test, ch1->online);
	}
	KUNIT_EXPECT_EQ(test, ch1->stats.held_reads, 1);
	KUNIT_EXPECT_TRUE(test, ch3->held);

	/* The interface going ends both holds */
	f_obmf_disable(&t->obmf->func);
	KUNIT_EXPECT_FALSE(test, ch1->held);
	KUNIT_EXPECT_FALSE(test, ch3->held);
}

/* A reader of a channel that reads @n times in a thread of its own */
struct f_obmf_test_loop {
	struct kunit *test;
	struct f_obmf_ch *ch;
	int n;
	int fails;
	int last;
	bool stop;
	struct completion done;
};

static int f_obmf_test_loop_fn(void *data)
{
	struct f_obmf_test_loop *l = data;
	u8 buf[4];
	int i, ret;

	current->kunit_test = l->test;
	for (i = 0; i < l->n && !READ_ONCE(l->stop); i++) {
		ret = f_obmf_test_chunk(l->ch, 4 * i, buf, sizeof(buf));
		if (ret || buf[0] != (u8)(4 * i)) {
			l->fails++;
			l->last = ret;
		}
	}
	/* For every wait: a wait that ends uses up one complete() */
	complete_all(&l->done);
	return 0;
}

static void f_obmf_test_put_dev(void *data)
{
	put_device(data);
}

/* Each of its reads ends within a timeout, so it ends well within 30 s */
static bool f_obmf_test_loop_wait(struct f_obmf_test_loop *l)
{
	return wait_for_completion_timeout(&l->done, msecs_to_jiffies(30000));
}

/*
 * The reader stopped after the read it is in, which ends within two
 * timeouts, and waited for with a bound: one that does not end fails the
 * case and keeps @l, which it still uses
 */
static void f_obmf_test_loop_end(void *data)
{
	unsigned long tmo = msecs_to_jiffies(F_OBMF_TEST_READER_MS +
					     2 * OBMF_DEFAULT_TIMEOUT_MS);
	struct f_obmf_test_loop *l = data;

	WRITE_ONCE(l->stop, true);
	if (!wait_for_completion_timeout(&l->done, tmo)) {
		KUNIT_FAIL(l->test, "loop reader did not end");
		return;
	}
	kfree(l);
}

/*
 * Channel 1 goes offline and online again, its device deleted
 * and added each time, while channel 3 reads in a loop: none of channel
 * 3's reads fails and its device stays
 */
static void f_obmf_test_toggle_other(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_opts *opts = t->opts;
	struct f_obmf_ch *ch1 = t->ch, *ch3 = f_obmf_test_add_ch(test, t, 3);
	struct auxiliary_device *a3;
	struct f_obmf_test_loop *l;
	struct task_struct *task;
	int i;

	f_obmf_test_online(test, t);
	f_obmf_test_enable(ch3);
	flush_work(&opts->work);
	KUNIT_ASSERT_NOT_NULL(test, ch3->adev);
	/* Held, so that a device deleted and added again is not at its address */
	a3 = ch3->adev;
	get_device(&a3->dev);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, f_obmf_test_put_dev,
						  &a3->dev));
	t->mode = F_OBMF_TEST_DATA;

	/* The reader's, freed once it ended */
	l = kzalloc_obj(*l, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, l);
	l->test = test;
	l->ch = ch3;
	l->n = 200;
	init_completion(&l->done);
	task = kthread_run(f_obmf_test_loop_fn, l, "f_obmf_test_loop");
	if (IS_ERR(task))
		kfree(l);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, task);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, f_obmf_test_loop_end,
						  l));
	for (i = 0; i < 20; i++) {
		scoped_guard(spinlock_irqsave, &opts->read_spinlock)
			f_obmf_control(ch1, F_OBMF_TEST_OFF);
		flush_work(&opts->work);
		KUNIT_EXPECT_NULL(test, ch1->adev);
		f_obmf_test_enable(ch1);
		flush_work(&opts->work);
		KUNIT_EXPECT_NOT_NULL(test, ch1->adev);
		KUNIT_EXPECT_PTR_EQ(test, ch3->adev, a3);
	}
	KUNIT_ASSERT_TRUE(test, f_obmf_test_loop_wait(l));
	KUNIT_EXPECT_EQ(test, l->fails, 0);
	KUNIT_EXPECT_EQ(test, l->last, 0);
	KUNIT_EXPECT_EQ(test, ch3->stats.rx_answers, 200);
	KUNIT_EXPECT_PTR_EQ(test, ch3->adev, a3);
	KUNIT_EXPECT_TRUE(test, device_is_registered(&a3->dev));
	scoped_guard(spinlock_irqsave, &opts->read_spinlock)
		f_obmf_control(ch3, F_OBMF_TEST_OFF);
	flush_work(&opts->work);
}

/*
 * Channel 1 goes offline and online again before the work runs.
 * Its device is replaced, channel 3's kept; the old device serves no read,
 * even the channel being online; a reader parked on channel 1's hold ends
 * at the off it did not see, with nothing sent, and the work does not wait
 * for it. The hold stays until the late answer; the new device then reads.
 */
static void f_obmf_test_s5(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_opts *opts = t->opts;
	struct f_obmf_ch *ch1 = t->ch, *ch3 = f_obmf_test_add_ch(test, t, 3);
	struct auxiliary_device *a1, *a3;
	struct f_obmf_test_reader *r;
	unsigned long start;
	int nsent;
	u8 buf[4];

	f_obmf_test_online(test, t);
	f_obmf_test_enable(ch3);
	flush_work(&opts->work);
	a1 = ch1->adev;
	a3 = ch3->adev;
	KUNIT_ASSERT_NOT_NULL(test, a3);

	nsent = t->nsent;
	scoped_guard(spinlock_irqsave, &opts->read_spinlock) {
		f_obmf_control(ch1, F_OBMF_TEST_OFF);
		f_obmf_control(ch1, F_OBMF_TEST_EN);
	}
	KUNIT_EXPECT_EQ(test, f_obmf_test_read(t, F_OBMF_TEST_DATA, 0, buf, 4),
			-ENODEV);
	KUNIT_EXPECT_EQ(test, t->nsent, nsent);
	flush_work(&opts->work);
	KUNIT_ASSERT_NOT_NULL(test, ch1->adev);
	KUNIT_EXPECT_PTR_NE(test, ch1->adev, a1);
	KUNIT_EXPECT_PTR_EQ(test, ch3->adev, a3);
	KUNIT_EXPECT_EQ(test, f_obmf_test_read(t, F_OBMF_TEST_DATA, 0, buf, 4),
			-ENODEV);

	f_obmf_test_held(test, t, ch1);
	t->mode = F_OBMF_TEST_DATA;
	nsent = t->nsent;
	r = f_obmf_test_reader(test, ch1, 0);
	KUNIT_ASSERT_TRUE(test, f_obmf_test_parked(r));
	/*
	 * The reader ends at once, before the work replaces the device: this
	 * reader reads through f_obmf_test_chunk(), so no remove path waits
	 * on it, and its prompt end is the check
	 */
	start = jiffies;
	scoped_guard(spinlock_irqsave, &opts->read_spinlock) {
		f_obmf_control(ch1, F_OBMF_TEST_OFF);
		f_obmf_control(ch1, F_OBMF_TEST_EN);
	}
	KUNIT_EXPECT_TRUE(test, f_obmf_test_prompt(r));
	KUNIT_EXPECT_LT(test, jiffies - start, msecs_to_jiffies(500));
	flush_work(&opts->work);
	KUNIT_EXPECT_EQ(test, r->ret, -ENODEV);
	KUNIT_EXPECT_EQ(test, t->nsent, nsent);
	KUNIT_EXPECT_TRUE(test, ch1->held);

	f_obmf_test_rx(t, F_OBMF_CH, OBMF_HDR_RQRESP, NULL, 0);
	KUNIT_EXPECT_FALSE(test, ch1->held);
	KUNIT_ASSERT_NOT_NULL(test, ch1->adev);
	KUNIT_EXPECT_EQ(test,
			f_obmf_memdev_read(f_obmf_test_md(ch1), 8, buf, 4), 0);
	KUNIT_EXPECT_EQ(test, buf[0], 8);
	KUNIT_EXPECT_PTR_EQ(test, ch3->adev, a3);
	scoped_guard(spinlock_irqsave, &opts->read_spinlock)
		f_obmf_control(ch3, F_OBMF_TEST_OFF);
	flush_work(&opts->work);
}

/* A name of the headers, its value, and the text's (F_OBMF_TEST_T_*) */
struct f_obmf_test_name {
	const char *name;
	unsigned long header;
	unsigned long text;
};

#define F_OBMF_TEST_NAME(n, x) { #n, n, x }
#define F_OBMF_TEST_FIELD(st, m, x) { #st "." #m, offsetof(struct st, m), x }

static const struct f_obmf_test_name f_obmf_test_names[] = {
	F_OBMF_TEST_FIELD(obmf_ch0_prefix, version_minor_bcd,
			  F_OBMF_TEST_T_VERSION_MINOR),
	F_OBMF_TEST_FIELD(obmf_ch0_prefix, version_major_bcd,
			  F_OBMF_TEST_T_VERSION_MAJOR),
	F_OBMF_TEST_FIELD(obmf_ch0_prefix, vendor_id, F_OBMF_TEST_T_VENDOR_ID),
	F_OBMF_TEST_FIELD(obmf_ch0_prefix, device_id, F_OBMF_TEST_T_DEVICE_ID),
	F_OBMF_TEST_FIELD(obmf_ch0_prefix, device_name,
			  F_OBMF_TEST_T_DEVICE_NAME),
	F_OBMF_TEST_FIELD(obmf_ch0_prefix, num_of_channels,
			  F_OBMF_TEST_T_NUM_OF_CHANNELS),
	F_OBMF_TEST_NAME(OBMF_CH0_RESERVED_LEN, F_OBMF_TEST_T_CH0_RESERVED_LEN),
	F_OBMF_TEST_NAME(OBMF_CH0_CONFIG_STATUS, F_OBMF_TEST_T_CONFIG_STATUS),
	F_OBMF_TEST_NAME(OBMF_CH0_CONFIG_STATUS_LEN,
			 F_OBMF_TEST_T_CONFIG_STATUS_LEN),
	F_OBMF_TEST_NAME(OBMF_CH0_CONFIG_CONTROL, F_OBMF_TEST_T_CONFIG_CONTROL),
	F_OBMF_TEST_NAME(OBMF_CH0_CONFIG_CONTROL_LEN,
			 F_OBMF_TEST_T_CONFIG_CONTROL_LEN),
	F_OBMF_TEST_NAME(OBMF_CH0_VENDOR_CONFIG, F_OBMF_TEST_T_VENDOR_CONFIG),
	F_OBMF_TEST_NAME(OBMF_CH0_TABLE, F_OBMF_TEST_T_TABLE),
	F_OBMF_TEST_FIELD(obmf_ch_prefix, channel_type,
			  F_OBMF_TEST_T_CHANNEL_TYPE),
	F_OBMF_TEST_FIELD(obmf_ch_prefix, channel_number,
			  F_OBMF_TEST_T_CHANNEL_NUMBER),
	F_OBMF_TEST_FIELD(obmf_ch_prefix, channel_name,
			  F_OBMF_TEST_T_CHANNEL_NAME),
	F_OBMF_TEST_FIELD(obmf_ch_prefix, device_role,
			  F_OBMF_TEST_T_DEVICE_ROLE),
	F_OBMF_TEST_NAME(OBMF_CH_PREFIX_RESERVED_LEN,
			 F_OBMF_TEST_T_CH_PREFIX_RESERVED_LEN),
	F_OBMF_TEST_NAME(OBMF_CH_STATUS, F_OBMF_TEST_T_CH_STATUS),
	F_OBMF_TEST_NAME(OBMF_CH_STATUS_LEN, F_OBMF_TEST_T_CH_STATUS_LEN),
	F_OBMF_TEST_NAME(OBMF_CH_CONTROL, F_OBMF_TEST_T_CH_CONTROL),
	F_OBMF_TEST_NAME(OBMF_CH_CONTROL_LEN, F_OBMF_TEST_T_CH_CONTROL_LEN),
	F_OBMF_TEST_NAME(OBMF_CH_SPECIFIC_STATUS,
			 F_OBMF_TEST_T_CH_SPECIFIC_STATUS),
	F_OBMF_TEST_NAME(OBMF_CH_SPECIFIC_CONTROL,
			 F_OBMF_TEST_T_CH_SPECIFIC_CONTROL),
	F_OBMF_TEST_NAME(OBMF_CH_MAX_REQUEST, F_OBMF_TEST_T_CH_MAX_REQUEST),
	F_OBMF_TEST_NAME(OBMF_CH_MAX_RESPONSE, F_OBMF_TEST_T_CH_MAX_RESPONSE),
	F_OBMF_TEST_NAME(OBMF_CH_RESERVED, F_OBMF_TEST_T_CH_RESERVED),
	F_OBMF_TEST_NAME(OBMF_CH_RESERVED_LEN, F_OBMF_TEST_T_CH_RESERVED_LEN),
	F_OBMF_TEST_NAME(OBMF_CH_CONFIG_SIZE, F_OBMF_TEST_T_CH_CONFIG_SIZE),
	F_OBMF_TEST_NAME(OBMF_CH_HDR_LEN, F_OBMF_TEST_T_CH_HDR_LEN),
	F_OBMF_TEST_NAME(OBMF_LIMIT_HDR, F_OBMF_TEST_T_LIMIT_HDR),
	F_OBMF_TEST_NAME(OBMF_CH0_STATUS_LOCK_SUPPORTED,
			 F_OBMF_TEST_T_CH0_STATUS_LOCK_SUPPORTED),
	F_OBMF_TEST_NAME(OBMF_CH0_STATUS_MANUF_LOCKED,
			 F_OBMF_TEST_T_CH0_STATUS_MANUF_LOCKED),
	F_OBMF_TEST_NAME(OBMF_CH0_STATUS_RUNTIME_SUPPORTED,
			 F_OBMF_TEST_T_CH0_STATUS_RUNTIME_SUPPORTED),
	F_OBMF_TEST_NAME(OBMF_CH0_STATUS_MANUF_VALID,
			 F_OBMF_TEST_T_CH0_STATUS_MANUF_VALID),
	F_OBMF_TEST_NAME(OBMF_CH0_STATUS_RUNTIME_APPLIED,
			 F_OBMF_TEST_T_CH0_STATUS_RUNTIME_APPLIED),
	F_OBMF_TEST_NAME(OBMF_CH0_STATUS_CONFIG_VALID,
			 F_OBMF_TEST_T_CH0_STATUS_CONFIG_VALID),
	F_OBMF_TEST_NAME(OBMF_CH0_STATUS_LOCKED,
			 F_OBMF_TEST_T_CH0_STATUS_LOCKED),
	F_OBMF_TEST_NAME(OBMF_CH0_CONTROL_RUNTIME_DISABLE,
			 F_OBMF_TEST_T_CH0_CONTROL_RUNTIME_DISABLE),
	F_OBMF_TEST_NAME(OBMF_CH0_CONTROL_PERSIST_ON_APPLY,
			 F_OBMF_TEST_T_CH0_CONTROL_PERSIST_ON_APPLY),
	F_OBMF_TEST_NAME(OBMF_CH0_CONTROL_APPLY,
			 F_OBMF_TEST_T_CH0_CONTROL_APPLY),
	F_OBMF_TEST_NAME(OBMF_CH0_CONTROL_LOCK_REQ,
			 F_OBMF_TEST_T_CH0_CONTROL_LOCK_REQ),
	F_OBMF_TEST_NAME(OBMF_CH0_CONTROL_LOCK_COMMIT,
			 F_OBMF_TEST_T_CH0_CONTROL_LOCK_COMMIT),
	F_OBMF_TEST_NAME(OBMF_CH_STATUS_HEALTH, F_OBMF_TEST_T_CH_STATUS_HEALTH),
	F_OBMF_TEST_NAME(OBMF_CH_STATUS_RESET_DONE,
			 F_OBMF_TEST_T_CH_STATUS_RESET_DONE),
	F_OBMF_TEST_NAME(OBMF_CH_STATUS_CONFIG_VALID,
			 F_OBMF_TEST_T_CH_STATUS_CONFIG_VALID),
	F_OBMF_TEST_NAME(OBMF_CH_STATUS_LOCKED, F_OBMF_TEST_T_CH_STATUS_LOCKED),
	F_OBMF_TEST_NAME(OBMF_CH_STATUS_ERROR, F_OBMF_TEST_T_CH_STATUS_ERROR),
	F_OBMF_TEST_NAME(OBMF_CH_STATUS_RUNTIME_SUPPORTED,
			 F_OBMF_TEST_T_CH_STATUS_RUNTIME_SUPPORTED),
	F_OBMF_TEST_NAME(OBMF_CH_STATUS_ENABLED,
			 F_OBMF_TEST_T_CH_STATUS_ENABLED),
	F_OBMF_TEST_NAME(OBMF_CH_CONTROL_ENABLE,
			 F_OBMF_TEST_T_CH_CONTROL_ENABLE),
	F_OBMF_TEST_NAME(OBMF_CH_CONTROL_RESET, F_OBMF_TEST_T_CH_CONTROL_RESET),
	F_OBMF_TEST_NAME(OBMF_CH_CONTROL_APPLY, F_OBMF_TEST_T_CH_CONTROL_APPLY),
	F_OBMF_TEST_NAME(OBMF_CH_CONTROL_LOCK_REQ,
			 F_OBMF_TEST_T_CH_CONTROL_LOCK_REQ),
	F_OBMF_TEST_NAME(OBMF_CH_CONTROL_CLEAR_ERROR,
			 F_OBMF_TEST_T_CH_CONTROL_CLEAR_ERROR),
	F_OBMF_TEST_NAME(OBMF_CH_CONTROL_RUNTIME_DISABLE,
			 F_OBMF_TEST_T_CH_CONTROL_RUNTIME_DISABLE),
	F_OBMF_TEST_FIELD(obmf_memdev_cfg, capabilities,
			  F_OBMF_TEST_T_MD_CAPABILITIES),
	F_OBMF_TEST_FIELD(obmf_memdev_cfg, device_size,
			  F_OBMF_TEST_T_MD_DEVICE_SIZE),
	F_OBMF_TEST_FIELD(obmf_memdev_cfg, erase_size,
			  F_OBMF_TEST_T_MD_ERASE_SIZE),
	F_OBMF_TEST_FIELD(obmf_memdev_cfg, max_read_size,
			  F_OBMF_TEST_T_MD_MAX_READ_SIZE),
	F_OBMF_TEST_FIELD(obmf_memdev_cfg, max_write_size,
			  F_OBMF_TEST_T_MD_MAX_WRITE_SIZE),
	F_OBMF_TEST_FIELD(obmf_memdev_cfg, reserved, F_OBMF_TEST_T_MD_RESERVED),
};

/*
 * The names of the headers against the text's values for the build's
 * layout, and the line that names the layout for the run's scorer
 */
static void f_obmf_test_layout_names(struct kunit *test)
{
	const struct f_obmf_test_name *n;

	kunit_info(test, "f_obmf layout: %s table %#x control %#x\n",
		   F_OBMF_TEST_L("1.0.0", "errata1"), OBMF_CH0_TABLE,
		   OBMF_CH_CONTROL);
	for (n = f_obmf_test_names;
	     n < f_obmf_test_names + ARRAY_SIZE(f_obmf_test_names); n++)
		KUNIT_EXPECT_EQ_MSG(test, n->header, n->text, "%s", n->name);
}

/* Apart so that the case below can count the reports */
static void f_obmf_test_say_ch0_rejected(struct f_obmf_opts *opts)
{
	f_obmf_test_now()->said_ch0_rejected++;
}

/*
 * Channel 0 at the text's offsets (F_OBMF_TEST_T_*). Errata 1 (3 Dec 2026),
 * Issue 6: CONFIG_STATUS (2 bytes, read only) with RUNTIME_CONFIG_SUPPORTED,
 * always 1 with no configuration lock, and CONFIGURATION_VALID set at bind;
 * OBMF_DEVICE_NAME writes buffered until CONFIG_CONTROL's
 * APPLY_CONFIGURATION, taken for the name in force, refused for any other
 * (CONFIGURATION_VALID 0); RUNTIME_CONFIG_APPLIED set by a taken apply,
 * not changed by a refused one, cleared by an interface reset. In the
 * 1.0.0 layout CONFIG_STATUS is one byte and read only,
 * VENDOR_CONFIGURATION_OFFSET follows it, and nothing acts there, nor at
 * CONFIG_CONTROL of Errata 1 (3 Dec 2026).
 */
static void f_obmf_test_layout_ch0(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	u32 cst = F_OBMF_TEST_T_CONFIG_STATUS,
	    ctl = F_OBMF_TEST_T_CONFIG_CONTROL;
	u32 name = F_OBMF_TEST_T_DEVICE_NAME, vc = F_OBMF_TEST_T_VENDOR_CONFIG;
	u8 *r = t->opts->image;
	u8 ff[2] = { 0xff, 0xff }, apply[2] = { OBMF_CH0_CONTROL_APPLY, 0 };

	kunit_activate_static_stub(test, f_obmf_say_ch0_rejected,
				   f_obmf_test_say_ch0_rejected);
	if (IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0)) {
		KUNIT_EXPECT_EQ(test, r[cst], 0);
		f_obmf_test_mmio_write(t, cst, ff, 1);
		f_obmf_test_put(t, name, 'x');
		f_obmf_test_mmio_write(t, F_OBMF_TEST_T_E1_CONFIG_CONTROL,
				       apply, 2);
		KUNIT_EXPECT_EQ(test, SENT_STATUS(t), OBMF_HDR_RQRESP);
		/* and where VENDOR_CONFIGURATION_OFFSET begins */
		f_obmf_test_mmio_write(t, F_OBMF_TEST_T_VENDOR_CONFIG, apply,
				       2);
		KUNIT_EXPECT_EQ(test, SENT_STATUS(t), OBMF_HDR_RQRESP);
		KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, cst), 0);
		KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, name), 'O');
		KUNIT_EXPECT_EQ(test, get_unaligned_le32(r + vc), 0);
		KUNIT_EXPECT_FALSE(test, t->opts->ch0_staged);
		KUNIT_EXPECT_EQ(test, t->said_ch0_rejected, 0);
		return;
	}
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(r + cst), 0x0024);
	/* Read only: a write of every bit changes none */
	f_obmf_test_mmio_write(t, cst, ff, 2);
	KUNIT_EXPECT_EQ(test, SENT_STATUS(t), OBMF_HDR_RQRESP);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(r + cst), 0x0024);

	/* Nothing written: taken */
	f_obmf_test_mmio_write(t, ctl, apply, 2);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(r + cst), 0x0034);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(r + ctl), 0);
	/* An interface reset clears RUNTIME_CONFIG_APPLIED */
	f_obmf_disable(&t->obmf->func);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(r + cst), 0x0024);
	scoped_guard(spinlock_irqsave, &t->opts->read_spinlock)
		t->opts->active = t->obmf;

	/* Another name: buffered, refused, the bit left as it was (0) */
	f_obmf_test_put(t, name, 'x');
	KUNIT_EXPECT_TRUE(test, t->opts->ch0_staged);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, name), 'O');
	f_obmf_test_put(t, ctl, OBMF_CH0_CONTROL_APPLY);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(r + cst), 0x0004);
	KUNIT_EXPECT_STREQ(test, (char *)r + name, "OBMF gadget");
	KUNIT_EXPECT_FALSE(test, t->opts->ch0_staged);
	KUNIT_EXPECT_EQ(test, t->said_ch0_rejected, 1);
	/* The name in force: taken, valid again, the bit set */
	f_obmf_test_put(t, name, 'O');
	f_obmf_test_put(t, ctl, OBMF_CH0_CONTROL_APPLY);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(r + cst), 0x0034);
	/* Refused again: a refused apply leaves the bit as it was */
	f_obmf_test_put(t, name + 10, 'x');
	f_obmf_test_put(t, ctl, OBMF_CH0_CONTROL_APPLY);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(r + cst), 0x0014);
	KUNIT_EXPECT_EQ(test, t->said_ch0_rejected, 2);

	/*
	 * The high byte alone does nothing; the other bits have no effect
	 * and every bit reads 0
	 */
	f_obmf_test_put(t, ctl + 1, OBMF_CH0_CONTROL_APPLY);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(r + cst), 0x0014);
	f_obmf_test_put(t, ctl, 0xfb);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(r + cst), 0x0014);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(r + ctl), 0);
	f_obmf_test_put(t, ctl, OBMF_CH0_CONTROL_APPLY);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(r + cst), 0x0034);

	/* One write over the name and CONFIG_CONTROL: judged on the name */
	{
		u8 w[F_OBMF_TEST_T_CONFIG_CONTROL + 1 -
		     F_OBMF_TEST_T_DEVICE_NAME];

		memcpy(w, r + name, sizeof(w));
		w[0] = 'x';
		w[ctl - name] = OBMF_CH0_CONTROL_APPLY;
		w[cst - name] = 0;
		w[cst + 1 - name] = 0;
		f_obmf_test_mmio_write(t, name, w, sizeof(w));
		KUNIT_EXPECT_EQ(test, get_unaligned_le16(r + cst), 0x0014);
		KUNIT_EXPECT_EQ(test, t->said_ch0_rejected, 3);
	}

	/* A buffered name is dropped by an interface reset */
	f_obmf_test_put(t, name, 'x');
	f_obmf_disable(&t->obmf->func);
	KUNIT_EXPECT_FALSE(test, t->opts->ch0_staged);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(r + cst), 0x0024);
}

/*
 * CHANNEL_CONTROL and CHANNEL_STATUS of channel 1 at the text's offsets
 * (F_OBMF_TEST_T_*). A write covering CHANNEL_CONTROL's low byte acts, alone or
 * with the byte after it; in Errata 1 (3 Dec 2026) a write of its high byte
 * alone does nothing. The errata's RUNTIME_CONFIG_DISABLE (bit 5) has no effect
 * and reads 0, as the reserved bit does in 1.0.0. RESET_DONE is cleared by a
 * read covering CHANNEL_STATUS's low byte, not by one of the byte after it
 * alone (CHANNEL_STATUS[15:8] in Errata 1 (3 Dec 2026), CHANNEL_CONTROL in
 * 1.0.0).
 */
static void f_obmf_test_layout_control(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	u32 h = F_OBMF_TEST_T_TABLE + F_OBMF_TEST_T_TABLE_ENTRY;
	u32 st = h + F_OBMF_TEST_T_CH_STATUS;
	u32 ctl = h + F_OBMF_TEST_T_CH_CONTROL;
	u8 both[2] = { F_OBMF_TEST_EN, 0 };

	f_obmf_test_put(t, ctl, F_OBMF_TEST_EN);
	KUNIT_EXPECT_TRUE(test, t->ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, ctl), F_OBMF_TEST_EN_KEPT);
	f_obmf_test_put(t, ctl, F_OBMF_TEST_OFF);
	KUNIT_EXPECT_FALSE(test, t->ch->online);
	if (!IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0)) {
		f_obmf_test_put(t, ctl + 1, F_OBMF_TEST_EN);
		KUNIT_EXPECT_EQ(test, SENT_STATUS(t), OBMF_HDR_RQRESP);
		KUNIT_EXPECT_FALSE(test, t->ch->online);
		KUNIT_EXPECT_EQ(test, get_unaligned_le16(t->opts->image + ctl),
				0);
	}
	f_obmf_test_mmio_write(t, ctl, both, sizeof(both));
	KUNIT_EXPECT_TRUE(test, t->ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, ctl), F_OBMF_TEST_EN_KEPT);
	f_obmf_test_put(t, ctl, F_OBMF_TEST_EN | BIT(5));
	KUNIT_EXPECT_TRUE(test, t->ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, ctl), F_OBMF_TEST_EN_KEPT);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, st), 0x21);
	/* Errata 1 (3 Dec 2026): RUNTIME_CONFIG_SUPPORTED, CHANNEL_ENABLED */
	if (!IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0))
		KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, st + 1),
				(F_OBMF_TEST_T_CH_STATUS_RUNTIME_SUPPORTED |
				 F_OBMF_TEST_T_CH_STATUS_ENABLED) >>
					8);

	/* RESET: RESET_DONE until a read of the low byte */
	f_obmf_test_put(t, ctl, OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, st), 0x31);
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, st + 1, 1);
	KUNIT_EXPECT_EQ(test, SENT_STATUS(t), OBMF_HDR_RQRESP);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, st), 0x31);
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, st, 1);
	KUNIT_EXPECT_EQ(test, SENT_MMIO(t)[0], 0x31);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, st), 0x21);
	f_obmf_test_put(t, ctl, OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_RESET);
	f_obmf_test_mmio_read(t, OBMF_MMIO_SHORT_READ, st - 1, 2);
	KUNIT_EXPECT_EQ(test, SENT_MMIO(t)[1], 0x31);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, st), 0x21);
}

/*
 * A host's configuration of channel 1 at the text's offsets: CHANNEL_NAME
 * and CONFIGURATION_DATA are buffered, and an apply of another
 * configuration than the gadget's is refused: CONFIGURATION_VALID 0,
 * HEALTH_STATUS 3 and CHANNEL_ERROR_INDICATOR (0x83), the bytes in force
 * unchanged, the refusal counted and reported. In 1.0.0 nothing has set
 * RUNTIME_CONFIG_APPLIED here, and it reads 0 after the refusal; that the
 * refusal clears it is f_obmf_test_apply()'s.
 *
 * In Errata 1 (3 Dec 2026) the refused apply changes nothing else:
 * CHANNEL_ENABLED and RUNTIME_CONFIG_APPLIED stay as they were, whether the
 * write's CHANNEL_ENABLE is 1 or 0; CHANNEL_CONTROL reads 0 after it, as
 * after any apply. A channel reset drops the bytes and the refusal, leaves
 * the channel disabled and RUNTIME_CONFIG_APPLIED as it is, whether the
 * write's CHANNEL_ENABLE is 1 or 0, and so in a write whose apply is
 * refused. An apply of the configuration in force sets
 * RUNTIME_CONFIG_APPLIED and enables the channel as CHANNEL_ENABLE was
 * written; a reset in the same write then disables it, and the bit stays
 * set. The refused applies, the channel resets and the reset writes with an
 * apply, in order, by the state they start from (CHANNEL_ENABLED,
 * RUNTIME_CONFIG_APPLIED); each reads the online state, CHANNEL_STATUS and
 * CONFIG_STATUS, each refused apply the count and the report too, and each
 * taken one the count of applies:
 *   enabled, set:    refused with CHANNEL_ENABLE 1, then 0; a channel reset
 *   disabled, set:   refused with CHANNEL_ENABLE 1, then 0; a channel reset
 *                    with CHANNEL_ENABLE 0, then 1; an apply in a reset
 *                    write refused with CHANNEL_ENABLE 0, then 1, then one
 *                    taken with CHANNEL_ENABLE 0
 *   (taken: enabled again; then an interface reset)
 *   disabled, clear: refused with CHANNEL_ENABLE 1, then 0; an apply in a
 *                    reset write taken with CHANNEL_ENABLE 1
 * The channel reset with the bit clear, the one with CHANNEL_ENABLE 1 of an
 * enabled channel, and the reset writes with an apply from the other states
 * are f_obmf_test_layout_reset()'s. Enabled with the bit clear cannot happen:
 * only a taken apply enables the channel, and it sets the bit in the same
 * call; only an interface reset clears the bit, and it disables every
 * channel.
 */
static void f_obmf_test_layout_runtime(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	u32 h = F_OBMF_TEST_T_TABLE + F_OBMF_TEST_T_TABLE_ENTRY;
	u32 st = h + F_OBMF_TEST_T_CH_STATUS;
	u32 ctl = h + F_OBMF_TEST_T_CH_CONTROL;
	u32 name = h + F_OBMF_TEST_T_CHANNEL_NAME;
	u32 size = h + F_OBMF_TEST_T_CH_HDR_LEN + F_OBMF_TEST_T_MD_DEVICE_SIZE;
	u32 cst = F_OBMF_TEST_T_CONFIG_STATUS;
	struct f_obmf_ch *ch = t->ch;
	u8 *r = t->opts->image;

	f_obmf_test_count_says(test);
	f_obmf_test_put(t, ctl, F_OBMF_TEST_EN);
	KUNIT_EXPECT_TRUE(test, ch->online);
	f_obmf_test_put(t, name, 'x');
	f_obmf_test_put(t, size + 2, 0x02);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, name), 'm');
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, size + 2), 0x01);
	f_obmf_test_put(t, ctl, OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_APPLY);
	KUNIT_EXPECT_TRUE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, st), 0x83);
	KUNIT_EXPECT_EQ(test, ch->stats.apply_rejected, 1);
	KUNIT_EXPECT_EQ(test, t->said_rejected, 1);
	KUNIT_EXPECT_STREQ(test, (char *)r + name, "memdev.1");
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(r + size), SZ_64K);
	if (IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0)) {
		KUNIT_EXPECT_EQ(test, f_obmf_test_reg(t, cst), 0);
		return;
	}
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, cst), 0x0034);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, st), 0x0383);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, ctl), 0);

	/* An apply that would disable, refused the same way */
	f_obmf_test_put(t, name, 'x');
	f_obmf_test_put(t, ctl, OBMF_CH_CONTROL_APPLY);
	KUNIT_EXPECT_TRUE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, st), 0x0383);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, cst), 0x0034);
	KUNIT_EXPECT_EQ(test, ch->stats.apply_rejected, 2);
	KUNIT_EXPECT_EQ(test, t->said_rejected, 2);

	/* A channel reset: the bytes and the refusal dropped, disabled */
	f_obmf_test_put(t, name, 'x');
	f_obmf_test_put(t, ctl, OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_FALSE(test, ch->staged);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, st), 0x01b1);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, cst), 0x0034);

	/* Disabled with the bit set: an apply that would enable, refused */
	f_obmf_test_put(t, name, 'x');
	f_obmf_test_put(t, ctl, OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_APPLY);
	KUNIT_EXPECT_EQ(test, ch->stats.apply_rejected, 3);
	KUNIT_EXPECT_EQ(test, t->said_rejected, 3);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, st), 0x0193);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, cst), 0x0034);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, ctl), 0);
	/* and one that would disable */
	f_obmf_test_put(t, name, 'x');
	f_obmf_test_put(t, ctl, OBMF_CH_CONTROL_APPLY);
	KUNIT_EXPECT_EQ(test, ch->stats.apply_rejected, 4);
	KUNIT_EXPECT_EQ(test, t->said_rejected, 4);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, st), 0x0193);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, cst), 0x0034);
	/* A channel reset of the disabled channel: the bit stays set */
	f_obmf_test_put(t, ctl, OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, st), 0x01b1);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, cst), 0x0034);
	/* and so with CHANNEL_ENABLE in the reset write */
	f_obmf_test_put(t, ctl, OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, st), 0x01b1);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, cst), 0x0034);
	/* An apply in a reset write, refused: the bit stays set */
	f_obmf_test_put(t, name, 'x');
	f_obmf_test_put(t, ctl, OBMF_CH_CONTROL_APPLY | OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_EQ(test, ch->stats.apply_rejected, 5);
	KUNIT_EXPECT_EQ(test, t->said_rejected, 5);
	KUNIT_EXPECT_FALSE(test, ch->staged);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, st), 0x01b1);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, cst), 0x0034);
	/* and so with CHANNEL_ENABLE in that write */
	f_obmf_test_put(t, name, 'x');
	f_obmf_test_put(t, ctl,
			OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_APPLY |
				OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_EQ(test, ch->stats.apply_rejected, 6);
	KUNIT_EXPECT_EQ(test, t->said_rejected, 6);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, st), 0x01b1);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, cst), 0x0034);
	/* An apply in a reset write, taken: still disabled, the bit set */
	f_obmf_test_put(t, ctl, OBMF_CH_CONTROL_APPLY | OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_EQ(test, ch->stats.applies, 2);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, st), 0x01b1);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, cst), 0x0034);

	f_obmf_test_put(t, ctl,
			OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_APPLY |
				OBMF_CH_CONTROL_CLEAR_ERROR);
	KUNIT_EXPECT_TRUE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, st), 0x0331);
	KUNIT_EXPECT_EQ(test, ch->stats.applies, 3);

	/* An apply that would enable, refused: still disabled, the bit 0 */
	f_obmf_disable(&t->obmf->func);
	scoped_guard(spinlock_irqsave, &t->opts->read_spinlock)
		t->opts->active = t->obmf;
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, st), 0x0121);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, cst), 0x0024);
	f_obmf_test_put(t, name, 'x');
	f_obmf_test_put(t, ctl, OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_APPLY);
	KUNIT_EXPECT_EQ(test, ch->stats.apply_rejected, 7);
	KUNIT_EXPECT_EQ(test, t->said_rejected, 7);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, st), 0x0183);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, cst), 0x0024);
	/* and one that would disable */
	f_obmf_test_put(t, name, 'x');
	f_obmf_test_put(t, ctl, OBMF_CH_CONTROL_APPLY);
	KUNIT_EXPECT_EQ(test, ch->stats.apply_rejected, 8);
	KUNIT_EXPECT_EQ(test, t->said_rejected, 8);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, st), 0x0183);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, cst), 0x0024);
	/* An apply in a reset write, taken: still disabled, the bit set */
	f_obmf_test_put(t, ctl,
			OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_APPLY |
				OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_EQ(test, ch->stats.applies, 4);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, st), 0x01b1);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, cst), 0x0034);
}

/*
 * The function's bind prints the build's layout once, on the gadget's device
 * (Errata 1 (3 Dec 2026) gives a device no way to tell its host the layout);
 * the "memory device online" line names none. Both read through one capture:
 * the line without the word counts only beside the one with it.
 */
static void f_obmf_test_layout_bind_line(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	struct f_obmf_test_cfg *g = f_obmf_test_cfg(test);
	struct usb_composite_dev *cdev = &g->cdev;
	const char *word = F_OBMF_TEST_L("1.0.0", "errata1");
	const char *other = F_OBMF_TEST_L("errata1", "1.0.0");
	const char *online = "\"memdev.1\": memory device online";
	struct usb_function_instance *fi;
	struct f_obmf_test_log *log;
	struct usb_function *f;
	char line[64];
	int ret;

	f_obmf_test_eps(t, g);
	ret = kunit_add_action_or_reset(test, f_obmf_test_strings_free, cdev);
	KUNIT_ASSERT_EQ(test, ret, 0);
	fi = f_obmf_alloc_inst();
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fi);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, f_obmf_test_free_inst,
						  fi));
	f_obmf_test_mkdir(test, container_of(fi, struct f_obmf_opts, func_inst),
			  "memdev.1");
	f = f_obmf_alloc(fi);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, f);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, f_obmf_test_free_func,
						  f));
	kunit_activate_static_stub(test, f_obmf_retry_on, f_obmf_test_retry_on);
	kunit_activate_static_stub(test, f_obmf_retry_off,
				   f_obmf_test_retry_off);

	log = f_obmf_test_log_start(test, dev_name(&g->gadget.dev));
	f_obmf_test_rebind(t, g);
	KUNIT_ASSERT_EQ(test, f_obmf_bind(&g->c[0], f), 0);
	f_obmf_unbind(&g->c[0], f);
	snprintf(line, sizeof(line), "obmf: OBMF-ICP register layout %s", word);
	KUNIT_EXPECT_EQ(test, f_obmf_test_log_lines(test, log, line), 1);
	snprintf(line, sizeof(line), "register layout %s", other);
	KUNIT_EXPECT_EQ(test, f_obmf_test_log_lines(test, log, line), 0);

	/*
	 * The case's own instance online: its parent's name ends the same,
	 * and begins with this case's name, which holds "layout" too
	 */
	f_obmf_test_online(test, t);
	KUNIT_EXPECT_EQ(test, f_obmf_test_log_lines(test, log, online), 1);
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_log_lines(test, log, "register layout"), 1);
	KUNIT_EXPECT_EQ(test, f_obmf_test_log_lines(test, log, word), 1);
	KUNIT_EXPECT_EQ(test, f_obmf_test_log_lines(test, log, other), 0);
}

/*
 * Errata 1 (3 Dec 2026), Issue 7: CHANNEL_ENABLE acts at the next apply.
 * Written alone it is kept and reads back, and neither CHANNEL_ENABLED nor the
 * online state changes; with APPLY_CONFIGURATION it enables the channel, and
 * APPLY_CONFIGURATION without it disables the channel; each apply clears it,
 * and a taken apply sets RUNTIME_CONFIG_APPLIED, one that disables too. The bit
 * an apply takes is the one its own write carries: a write without it in
 * between takes the kept one back.
 */
static void f_obmf_test_layout_enable(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	u16 en = OBMF_CH_CONTROL_ENABLE, apply = OBMF_CH_CONTROL_APPLY;
	struct f_obmf_ch *ch = t->ch;

	if (IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "the Errata 1 layout's rule");
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_ST1), 0x0121);

	/* ENABLE alone */
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1, en);
	KUNIT_EXPECT_EQ(test, SENT_STATUS(t), OBMF_HDR_RQRESP);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_CTL1), en);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_ST1), 0x0121);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_reg(t, F_OBMF_TEST_CST) &
				F_OBMF_RUNTIME_CONFIG_APPLIED,
			0);

	/* ENABLE with APPLY_CONFIGURATION */
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1, en | apply);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_CTL1), 0);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_ST1), 0x0321);
	KUNIT_EXPECT_TRUE(test, ch->online);
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_reg(t, F_OBMF_TEST_CST) &
				F_OBMF_RUNTIME_CONFIG_APPLIED,
			F_OBMF_RUNTIME_CONFIG_APPLIED);
	KUNIT_EXPECT_EQ(test, ch->stats.applies, 1);

	/* ENABLE alone again: no change while enabled */
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1, en);
	KUNIT_EXPECT_TRUE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_CTL1), en);

	/* APPLY_CONFIGURATION without ENABLE: the write's bit counts */
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1, apply);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_CTL1), 0);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_ST1), 0x0121);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_reg(t, F_OBMF_TEST_CST) &
				F_OBMF_RUNTIME_CONFIG_APPLIED,
			F_OBMF_RUNTIME_CONFIG_APPLIED);
	KUNIT_EXPECT_EQ(test, ch->stats.applies, 2);

	/* A write without ENABLE takes the kept one back */
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1, en);
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1, OBMF_CH_CONTROL_CLEAR_ERROR);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_CTL1), 0);
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1, apply);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_ST1), 0x0121);

	/* A taken apply that disables sets RUNTIME_CONFIG_APPLIED too */
	f_obmf_disable(&t->obmf->func);
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_reg(t, F_OBMF_TEST_CST) &
				F_OBMF_RUNTIME_CONFIG_APPLIED,
			0);
	scoped_guard(spinlock_irqsave, &t->opts->read_spinlock)
		t->opts->active = t->obmf;
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1, apply);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_ST1), 0x0121);
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_reg(t, F_OBMF_TEST_CST) &
				F_OBMF_RUNTIME_CONFIG_APPLIED,
			F_OBMF_RUNTIME_CONFIG_APPLIED);
	KUNIT_EXPECT_EQ(test, ch->stats.applies, 4);
}

/*
 * Errata 1 (3 Dec 2026): a channel reset leaves the channel disabled, its
 * CHANNEL_ENABLE and CHANNEL_ENABLED clear, whatever the reset write carries,
 * until the next CHANNEL_ENABLE with APPLY_CONFIGURATION; the read it drops is
 * not sent again but fails -ENODEV, and the memory device ends: a new one
 * comes with the next enable. A write with APPLY_CONFIGURATION and
 * CHANNEL_RESET applies first, judged on the bytes written, then resets,
 * so it too leaves the channel disabled. An interface reset leaves the
 * channel disabled the same way. A channel reset leaves
 * RUNTIME_CONFIG_APPLIED as it is, clear or set, whether the reset write
 * carries CHANNEL_ENABLE or an apply that is refused: only an interface
 * reset clears it. An apply the reset write takes leaves it set (here from
 * set; from clear, f_obmf_test_layout_runtime()).
 */
static void f_obmf_test_layout_reset(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	u16 en = OBMF_CH_CONTROL_ENABLE, apply = OBMF_CH_CONTROL_APPLY;
	struct f_obmf_opts *opts = t->opts;
	struct f_obmf_ch *ch = t->ch;
	struct f_obmf_memdev *md;
	u8 buf[8];

	if (IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "the Errata 1 layout's rule");
	f_obmf_test_count_says(test);
	f_obmf_test_online(test, t);
	md = t->md;
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_ST1), 0x0321);

	/* A read the host resets the channel in, ENABLE in the reset write */
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1, en);
	KUNIT_EXPECT_EQ(test, f_obmf_test_read(t, F_OBMF_TEST_RESET, 0, buf, 4),
			-ENODEV);
	KUNIT_EXPECT_EQ(test, t->nreads, 1);
	KUNIT_EXPECT_EQ(test, t->said_reset, 0);
	KUNIT_EXPECT_EQ(test, ch->stats.resets, 1);
	KUNIT_EXPECT_EQ(test, ch->stats.reset_reads, 1);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_CTL1), 0);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_ST1), 0x0131);
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_reg(t, F_OBMF_TEST_CST) &
				F_OBMF_RUNTIME_CONFIG_APPLIED,
			F_OBMF_RUNTIME_CONFIG_APPLIED);
	flush_work(&opts->work);
	KUNIT_EXPECT_NULL(test, ch->adev);

	/* ENABLE alone does not bring it back */
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1, en);
	flush_work(&opts->work);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_NULL(test, ch->adev);

	/* ENABLE with APPLY_CONFIGURATION does, as a new device */
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1, en | apply);
	KUNIT_EXPECT_TRUE(test, ch->online);
	flush_work(&opts->work);
	KUNIT_ASSERT_NOT_NULL(test, ch->adev);
	KUNIT_EXPECT_PTR_NE(test, f_obmf_test_md(ch), md);
	KUNIT_EXPECT_EQ(test, f_obmf_test_read(t, F_OBMF_TEST_DATA, 0, buf, 4),
			-ENODEV);
	t->mode = F_OBMF_TEST_DATA;
	KUNIT_EXPECT_EQ(test, f_obmf_memdev_read(f_obmf_test_md(ch), 8, buf, 4),
			0);
	KUNIT_EXPECT_EQ(test, buf[0], 8);

	/* A reset write alone, the channel on: off, RESET_DONE reported */
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1, OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_ST1), 0x0131);
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1, en | apply);
	KUNIT_EXPECT_TRUE(test, ch->online);

	/* APPLY_CONFIGURATION with CHANNEL_RESET: the apply, then the reset */
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1,
			  en | apply | OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_ST1), 0x0131);
	KUNIT_EXPECT_EQ(test, ch->stats.applies, 4);
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_reg(t, F_OBMF_TEST_CST) &
				F_OBMF_RUNTIME_CONFIG_APPLIED,
			F_OBMF_RUNTIME_CONFIG_APPLIED);
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1, en | apply);
	KUNIT_EXPECT_TRUE(test, ch->online);
	/* the apply judged on the bytes the reset then drops: refused */
	f_obmf_test_put(t, F_OBMF_TEST_NAME1, 'x');
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1,
			  en | apply | OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_FALSE(test, ch->staged);
	KUNIT_EXPECT_EQ(test, ch->stats.apply_rejected, 1);
	KUNIT_EXPECT_EQ(test, t->said_rejected, 1);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_ST1), 0x01b1);
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_reg(t, F_OBMF_TEST_CST) &
				F_OBMF_RUNTIME_CONFIG_APPLIED,
			F_OBMF_RUNTIME_CONFIG_APPLIED);
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1,
			  en | apply | OBMF_CH_CONTROL_CLEAR_ERROR);
	KUNIT_EXPECT_TRUE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_ST1), 0x0331);

	/* The interface reset: disabled until the next enable */
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1, en);
	f_obmf_disable(&t->obmf->func);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_CTL1), 0);
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_reg16(t, F_OBMF_TEST_ST1) &
				OBMF_CH_STATUS_ENABLED,
			0);
	scoped_guard(spinlock_irqsave, &opts->read_spinlock)
		opts->active = t->obmf;
	/* A channel reset leaves RUNTIME_CONFIG_APPLIED: clear here */
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_reg(t, F_OBMF_TEST_CST) &
				F_OBMF_RUNTIME_CONFIG_APPLIED,
			0);
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1, OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_ST1), 0x0131);
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_reg(t, F_OBMF_TEST_CST) &
				F_OBMF_RUNTIME_CONFIG_APPLIED,
			0);
	/* and so with CHANNEL_ENABLE in the reset write */
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1, en | OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_ST1), 0x0131);
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_reg(t, F_OBMF_TEST_CST) &
				F_OBMF_RUNTIME_CONFIG_APPLIED,
			0);
	/* and a reset write with an apply, refused */
	f_obmf_test_put(t, F_OBMF_TEST_NAME1, 'x');
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1, apply | OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_EQ(test, ch->stats.apply_rejected, 2);
	KUNIT_EXPECT_EQ(test, t->said_rejected, 2);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_ST1), 0x01b1);
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_reg(t, F_OBMF_TEST_CST) &
				F_OBMF_RUNTIME_CONFIG_APPLIED,
			0);
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1, en);
	KUNIT_EXPECT_FALSE(test, ch->online);
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1, en | apply);
	KUNIT_EXPECT_TRUE(test, ch->online);

	/* and set, after the apply */
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_reg(t, F_OBMF_TEST_CST) &
				F_OBMF_RUNTIME_CONFIG_APPLIED,
			F_OBMF_RUNTIME_CONFIG_APPLIED);
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1, OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_FALSE(test, ch->online);
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_reg(t, F_OBMF_TEST_CST) &
				F_OBMF_RUNTIME_CONFIG_APPLIED,
			F_OBMF_RUNTIME_CONFIG_APPLIED);
}

/*
 * Errata 1 (3 Dec 2026), Issues 6 and 7, on a function with no
 * configuration lock (MANUF_CONFIG_LOCK_SUPPORTED 0): CHANNEL_STATUS[8]
 * RUNTIME_CONFIG_SUPPORTED reads 1 and nothing clears it; CHANNEL_CONTROL's
 * RUNTIME_CONFIG_DISABLE and MANUF_CONFIG_LOCK_REQUEST have no effect and
 * read 0, and so do the action bits and the reserved ones. CONFIG_CONTROL
 * keeps no bit: after a write of each but APPLY_CONFIGURATION it reads 0 and
 * CONFIG_STATUS has not changed.
 */
static void f_obmf_test_layout_bits(struct kunit *test)
{
	struct f_obmf_test *t = f_obmf_test_init(test);
	u16 cst;

	if (IS_ENABLED(CONFIG_USB_F_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "the Errata 1 layout's rule");

	/* Channel 0, before a channel's apply */
	cst = f_obmf_test_reg16(t, OBMF_CH0_CONFIG_STATUS);
	KUNIT_EXPECT_EQ(test,
			cst & (OBMF_CH0_STATUS_LOCK_SUPPORTED |
			       OBMF_CH0_STATUS_MANUF_LOCKED |
			       OBMF_CH0_STATUS_RUNTIME_SUPPORTED |
			       OBMF_CH0_STATUS_MANUF_VALID |
			       OBMF_CH0_STATUS_LOCKED),
			OBMF_CH0_STATUS_RUNTIME_SUPPORTED);
	f_obmf_test_put16(t, OBMF_CH0_CONFIG_CONTROL,
			  OBMF_CH0_CONTROL_RUNTIME_DISABLE |
				  OBMF_CH0_CONTROL_PERSIST_ON_APPLY |
				  OBMF_CH0_CONTROL_LOCK_REQ |
				  OBMF_CH0_CONTROL_LOCK_COMMIT | 0xffe0);
	KUNIT_EXPECT_EQ(test, SENT_STATUS(t), OBMF_HDR_RQRESP);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, OBMF_CH0_CONFIG_CONTROL), 0);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, OBMF_CH0_CONFIG_STATUS),
			cst);
	f_obmf_test_put16(t, OBMF_CH0_CONFIG_CONTROL,
			  OBMF_CH0_CONTROL_APPLY |
				  OBMF_CH0_CONTROL_PERSIST_ON_APPLY);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, OBMF_CH0_CONFIG_CONTROL), 0);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, OBMF_CH0_CONFIG_STATUS),
			cst | OBMF_CH0_STATUS_RUNTIME_APPLIED);

	/* Channel 1 */
	KUNIT_EXPECT_EQ(test,
			f_obmf_test_reg16(t, F_OBMF_TEST_ST1) &
				OBMF_CH_STATUS_RUNTIME_SUPPORTED,
			OBMF_CH_STATUS_RUNTIME_SUPPORTED);
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1,
			  OBMF_CH_CONTROL_RUNTIME_DISABLE |
				  OBMF_CH_CONTROL_LOCK_REQ);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_CTL1), 0);
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1,
			  OBMF_CH_CONTROL_ENABLE |
				  OBMF_CH_CONTROL_RUNTIME_DISABLE |
				  OBMF_CH_CONTROL_LOCK_REQ | 0xffc0);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_CTL1),
			OBMF_CH_CONTROL_ENABLE);
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1,
			  OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_APPLY |
				  OBMF_CH_CONTROL_RUNTIME_DISABLE);
	KUNIT_EXPECT_TRUE(test, t->ch->online);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_CTL1), 0);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_ST1), 0x0321);
	f_obmf_test_put16(t, F_OBMF_TEST_CTL1, OBMF_CH_CONTROL_CLEAR_ERROR);
	KUNIT_EXPECT_EQ(test, f_obmf_test_reg16(t, F_OBMF_TEST_CTL1), 0);
}

static struct kunit_case f_obmf_test_cases[] = {
	KUNIT_CASE(f_obmf_test_regs),
	KUNIT_CASE(f_obmf_test_opts_limits),
	KUNIT_CASE(f_obmf_test_opts_store),
	KUNIT_CASE(f_obmf_test_groups),
	KUNIT_CASE(f_obmf_test_ch_attrs),
	KUNIT_CASE(f_obmf_test_descs),
	KUNIT_CASE(f_obmf_test_bind_check),
	KUNIT_CASE(f_obmf_test_bind_channels),
	KUNIT_CASE(f_obmf_test_ch0_read),
	KUNIT_CASE(f_obmf_test_ch0_write),
	KUNIT_CASE(f_obmf_test_ch0_head),
	KUNIT_CASE(f_obmf_test_ch0_limit),
	KUNIT_CASE(f_obmf_test_rx_parse),
	KUNIT_CASE(f_obmf_test_out_held),
	KUNIT_CASE(f_obmf_test_complete_in_queue),
	KUNIT_CASE(f_obmf_test_rx_parked),
	KUNIT_CASE(f_obmf_test_disable),
	KUNIT_CASE(f_obmf_test_set_alt),
	KUNIT_CASE(f_obmf_test_set_alt_fails),
	KUNIT_CASE(f_obmf_test_out_owner),
	KUNIT_CASE(f_obmf_test_nuke_shutdown),
	KUNIT_CASE(f_obmf_test_nuke_reset),
	KUNIT_CASE(f_obmf_test_nuke_aborted),
	KUNIT_CASE(f_obmf_test_nuke_in_reset),
	KUNIT_CASE(f_obmf_test_nuke_in_shutdown),
	KUNIT_CASE(f_obmf_test_nuke_stale),
	KUNIT_CASE(f_obmf_test_cancel_one),
	KUNIT_CASE(f_obmf_test_in_cancel_refill),
	KUNIT_CASE(f_obmf_test_disable_order),
	KUNIT_CASE(f_obmf_test_queue_window),
	KUNIT_CASE_SLOW(f_obmf_test_out_retry),
	KUNIT_CASE(f_obmf_test_out_disable_data),
	KUNIT_CASE(f_obmf_test_flush_gives_back),
	KUNIT_CASE(f_obmf_test_flush_gives_back_in),
	KUNIT_CASE(f_obmf_test_retry_heal),
	KUNIT_CASE(f_obmf_test_retry_pair),
	KUNIT_CASE(f_obmf_test_bind_sizes),
	KUNIT_CASE(f_obmf_test_out_bufs),
	KUNIT_CASE(f_obmf_test_memdev),
	KUNIT_CASE(f_obmf_test_memdev_add_fails),
	KUNIT_CASE(f_obmf_test_instance),
	KUNIT_CASE(f_obmf_test_longer),
	KUNIT_CASE(f_obmf_test_size_cut),
	KUNIT_CASE(f_obmf_test_size_cut_floor),
	KUNIT_CASE(f_obmf_test_size_cut_reset),
	KUNIT_CASE_SLOW(f_obmf_test_hold),
	KUNIT_CASE_SLOW(f_obmf_test_reset),
	KUNIT_CASE(f_obmf_test_reset_retried),
	KUNIT_CASE(f_obmf_test_reset_swap),
	KUNIT_CASE(f_obmf_test_reset_bound_each),
	KUNIT_CASE(f_obmf_test_reset_untaken),
	KUNIT_CASE(f_obmf_test_reset_after_taken),
	KUNIT_CASE_SLOW(f_obmf_test_reset_at_udc),
	KUNIT_CASE_SLOW(f_obmf_test_hold_edges),
	KUNIT_CASE_SLOW(f_obmf_test_late_answer),
	KUNIT_CASE_SLOW(f_obmf_test_hold_wakers),
	KUNIT_CASE(f_obmf_test_lock_killed),
	KUNIT_CASE_SLOW(f_obmf_test_unsent),
	KUNIT_CASE(f_obmf_test_out_refused),
	KUNIT_CASE(f_obmf_test_dispatch),
	KUNIT_CASE(f_obmf_test_two_requests),
	KUNIT_CASE_SLOW(f_obmf_test_independent),
	KUNIT_CASE(f_obmf_test_image),
	KUNIT_CASE(f_obmf_test_in_pool),
	KUNIT_CASE_SLOW(f_obmf_test_unread),
	KUNIT_CASE(f_obmf_test_not_sent),
	KUNIT_CASE(f_obmf_test_rmdir_bound),
	KUNIT_CASE(f_obmf_test_rmdir_bound_mtd),
	KUNIT_CASE(f_obmf_test_ids),
	KUNIT_CASE(f_obmf_test_counter_dirs),
	KUNIT_CASE(f_obmf_test_apply),
	KUNIT_CASE(f_obmf_test_apply_two),
	KUNIT_CASE(f_obmf_test_apply_off),
	KUNIT_CASE_SLOW(f_obmf_test_hold_two),
	KUNIT_CASE(f_obmf_test_toggle_other),
	KUNIT_CASE(f_obmf_test_s5),
	KUNIT_CASE(f_obmf_test_layout_names),
	KUNIT_CASE(f_obmf_test_layout_ch0),
	KUNIT_CASE(f_obmf_test_layout_control),
	KUNIT_CASE(f_obmf_test_layout_runtime),
	KUNIT_CASE(f_obmf_test_layout_bind_line),
	KUNIT_CASE(f_obmf_test_layout_enable),
	KUNIT_CASE(f_obmf_test_layout_reset),
	KUNIT_CASE(f_obmf_test_layout_bits),
	{},
};

static struct kunit_suite f_obmf_test_suite = {
	.name = "usb_f_obmf",
	.test_cases = f_obmf_test_cases,
};

kunit_test_suite(f_obmf_test_suite);
