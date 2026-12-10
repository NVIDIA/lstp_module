// SPDX-License-Identifier: GPL-2.0-only
/*
 * OBMF-ICP over USB: the USB transport
 *
 * One OBMF-ICP message per bulk transfer in each direction. Two bulk IN
 * transfers are kept queued. Each send submits its own bulk OUT transfer
 * and waits for it: the channels are independent (OBMF-ICP over USB 1.0,
 * 6), and the endpoint's queue keeps the transfers in order. A device's
 * interrupt IN endpoint carries notifications, one message per transfer;
 * one transfer is kept queued on it.
 */

#include <kunit/static_stub.h>
#include <linux/bitops.h>
#include <linux/completion.h>
#include <linux/debugfs.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/fault-inject.h>
#include <linux/jiffies.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/usb.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include "obmf-core.h"
#include "obmf-dialect.h"
#ifdef CONFIG_OBMF_LSTP
#include "obmf_usb_lstp.h"
#endif

/* Channel 0 needs 64-byte payloads */
#define OBMF_USB_MIN_TRANSFER 64

#define OBMF_USB_RX_URBS 2
#define OBMF_USB_MAX_ERRORS 10
#define OBMF_USB_RETRY_MS 250
/*
 * Interrupt IN errors count towards OBMF_USB_MAX_ERRORS while each comes
 * within this of the one before: above a retry, a clear halt's timeout
 * and the longest high-speed polling interval
 */
#define OBMF_USB_INT_QUIET_MS 10000

enum {
	OBMF_USB_STOPPED,
	OBMF_USB_QUIESCED,
	OBMF_USB_STALL_IN,
	OBMF_USB_STALL_OUT,
	OBMF_USB_FAILED,
	OBMF_USB_RX_STOPPED,
	OBMF_USB_STALL_INT,
	OBMF_USB_INT_IDLE,
};

/**
 * struct obmf_usb_fault - an error injected into completed transfers
 * @attr: when to inject, in debugfs fail_bulk_in/ or fail_bulk_out/
 * @error: the errno a transfer that succeeded completes with instead
 */
struct obmf_usb_fault {
#ifdef CONFIG_FAULT_INJECTION_DEBUG_FS
	struct fault_attr attr;
	u32 error;
#endif
};

/**
 * struct obmf_usb - one OBMF-ICP USB interface
 * @tp: the transport, the interface's driver data
 * @intf: the interface
 * @udev: its device
 * @in_pipe: bulk IN
 * @out_pipe: bulk OUT
 * @rx_urb: bulk IN transfers
 * @rx_len: size of each bulk IN buffer
 * @rx_idle: bit per bulk IN transfer not queued; the path that clears the
 *	bit submits the transfer
 * @int_pipe: interrupt IN
 * @int_urb: the interrupt IN transfer, NULL when the endpoint is not read
 * @int_errors: interrupt IN errors in a row, OBMF_USB_INT_QUIET_MS apart
 *	at most
 * @int_error_at: when the last of them came, in jiffies
 * @zlp: a zero-length packet ends a bulk OUT message that fills its last
 *	packet
 * @tx_anchor: the bulk OUT transfers submitted and not completed
 * @send_lock: a send's check of @flags, its count and its submission,
 *	against the stop, the quiesce and the end of a bulk OUT halt
 * @tx_count: sends past that check and not returned
 * @tx_idle: woken when @tx_count drops to 0
 * @recover: clears a bulk OUT halt; resubmits bulk and interrupt IN after
 *	a stall, a transient error or a failed submission
 * @errors: consecutive bulk IN errors
 * @out_errors: consecutive failed clears of a bulk OUT halt, in @recover
 * @flags: OBMF_USB_*; OBMF_USB_INT_IDLE: the interrupt IN transfer is not
 *	queued, and the path that clears the bit submits it
 * @fail_in: fault injection on bulk IN
 * @fail_out: fault injection on bulk OUT
 * @release: the release after a failed discovery, allocated at probe so
 *	that it cannot fail
 * @released: @release is queued and frees itself
 */
struct obmf_usb {
	struct obmf_transport tp;
	struct usb_interface *intf;
	struct usb_device *udev;
	unsigned int in_pipe;
	unsigned int out_pipe;
	struct urb *rx_urb[OBMF_USB_RX_URBS];
	size_t rx_len;
	unsigned long rx_idle;
	unsigned int int_pipe;
	struct urb *int_urb;
	atomic_t int_errors;
	unsigned long int_error_at;
	bool zlp;
	struct usb_anchor tx_anchor;
	spinlock_t send_lock; /* tx_count */
	unsigned int tx_count;
	wait_queue_head_t tx_idle;
	struct delayed_work recover;
	atomic_t errors;
	unsigned int out_errors;
	unsigned long flags;
	struct obmf_usb_fault fail_in;
	struct obmf_usb_fault fail_out;
	struct obmf_usb_release *release;
	bool released;
};

/*
 * The release of an interface whose discovery failed. It takes the USB
 * device's lock, which every unbind holds while it waits for the bind
 * work, so it runs from obmf_usb_wq with its own interface reference.
 */
struct obmf_usb_release {
	struct work_struct work;
	struct usb_interface *intf;
};

static struct workqueue_struct *obmf_usb_wq;
static struct usb_driver obmf_usb_driver;

static struct obmf_usb *to_obmf_usb(struct obmf_transport *tp)
{
	return container_of(tp, struct obmf_usb, tp);
}

#ifdef CONFIG_FAULT_INJECTION_DEBUG_FS
static void obmf_usb_fault_init(struct obmf_usb_fault *f)
{
	f->attr = (struct fault_attr)FAULT_ATTR_INITIALIZER;
	f->error = EPROTO;
}

static void obmf_usb_fault_dir(struct obmf_usb_fault *f, const char *name,
			       struct dentry *parent)
{
	struct dentry *dir;

	dir = fault_create_debugfs_attr(name, parent, &f->attr);
	if (!IS_ERR(dir))
		debugfs_create_u32("error", 0600, dir, &f->error);
}

/* After obmf_core_bind(), which adds the core's debugfs directory */
static void obmf_usb_fault_add(struct obmf_usb *u)
{
	struct dentry *parent = u->tp.core->dbg;

	if (!parent)
		return;
	obmf_usb_fault_dir(&u->fail_in, "fail_bulk_in", parent);
	obmf_usb_fault_dir(&u->fail_out, "fail_bulk_out", parent);
}

static void obmf_usb_fault(struct obmf_usb_fault *f, struct urb *urb)
{
	u32 error = READ_ONCE(f->error);

	if (!urb->status && error && should_fail(&f->attr, 1))
		urb->status = -(int)error;
}
#else
static void obmf_usb_fault_init(struct obmf_usb_fault *f)
{
}

static void obmf_usb_fault_add(struct obmf_usb *u)
{
}

static void obmf_usb_fault(struct obmf_usb_fault *f, struct urb *urb)
{
}
#endif

/* Below the bound of @errors in a row, try again a little later */
static void obmf_usb_retry_after(struct obmf_usb *u, unsigned int errors)
{
	if (errors < OBMF_USB_MAX_ERRORS) {
		mod_delayed_work(system_dfl_wq, &u->recover,
				 msecs_to_jiffies(OBMF_USB_RETRY_MS));
		return;
	}
	if (!test_and_set_bit(OBMF_USB_FAILED, &u->flags))
		obmf_core_fatal(u->tp.core, -EIO);
}

/* Count a bulk IN error */
static void obmf_usb_retry(struct obmf_usb *u)
{
	obmf_usb_retry_after(u, atomic_inc_return(&u->errors));
}

/* A bulk IN submission; a KUnit case stands in for the USB core here */
static int obmf_usb_rx_urb_submit(struct obmf_usb *u, int i, gfp_t gfp)
{
	KUNIT_STATIC_STUB_REDIRECT(obmf_usb_rx_urb_submit, u, i, gfp);
	return usb_submit_urb(u->rx_urb[i], gfp);
}

/* Whether a completion or the retry work may submit a reading transfer */
static bool obmf_usb_reading(struct obmf_usb *u)
{
	return !test_bit(OBMF_USB_STOPPED, &u->flags) &&
	       !test_bit(OBMF_USB_QUIESCED, &u->flags) &&
	       !test_bit(OBMF_USB_FAILED, &u->flags) &&
	       !test_bit(OBMF_USB_RX_STOPPED, &u->flags);
}

/*
 * Submit bulk IN transfer @i, held by the caller: its completion, or the
 * path that cleared its idle bit. Not submitted, it is idle again.
 */
static void obmf_usb_rx_submit(struct obmf_usb *u, int i, gfp_t gfp)
{
	int ret;

	if (!obmf_usb_reading(u)) {
		set_bit(i, &u->rx_idle);
		return;
	}
	ret = obmf_usb_rx_urb_submit(u, i, gfp);
	if (!ret)
		return;
	set_bit(i, &u->rx_idle);
	if (ret == -EPERM || ret == -ENODEV)
		return;
	obmf_count(u->tp.core, OBMF_IF_RX_URB_ERRORS);
	obmf_usb_retry(u);
}

/* Every completion is one of ours: the last URB if none of the others */
static int obmf_usb_rx_index(struct obmf_usb *u, struct urb *urb)
{
	int i;

	for (i = 0; i < OBMF_USB_RX_URBS - 1; i++)
		if (u->rx_urb[i] == urb)
			break;
	return i;
}

static void obmf_usb_rx_complete(struct urb *urb)
{
	struct obmf_usb *u = urb->context;
	int i = obmf_usb_rx_index(u, urb);

	obmf_usb_fault(&u->fail_in, urb);
	switch (urb->status) {
	case 0:
		atomic_set(&u->errors, 0);
		obmf_core_rx(u->tp.core, urb->transfer_buffer,
			     urb->actual_length);
		break;
	case -ENOENT:
	case -ECONNRESET:
	case -ESHUTDOWN:
	case -ENODEV:
		set_bit(i, &u->rx_idle);
		return;
	case -EPIPE:
		/* OBMF-ICP over USB 1.0, 8.2: clear the halt, then go on */
		obmf_count(u->tp.core, OBMF_IF_STALLS);
		obmf_report(u->tp.core, &u->intf->dev, OBMF_EV_IN_STALL, -1, 0,
			    0);
		set_bit(i, &u->rx_idle);
		set_bit(OBMF_USB_STALL_IN, &u->flags);
		obmf_usb_retry(u);
		return;
	case -EOVERFLOW:
		/* Longer than the read transfer size the device declares */
		obmf_count(u->tp.core, OBMF_IF_RX_URB_ERRORS);
		obmf_report(u->tp.core, &u->intf->dev, OBMF_EV_IN_OVERFLOW, -1,
			    urb->transfer_buffer_length, 0);
		set_bit(i, &u->rx_idle);
		obmf_usb_retry(u);
		return;
	default:
		/* Wait: on an unplug these come before the disconnect does */
		dev_dbg_ratelimited(&u->intf->dev, "bulk in error: %pe\n",
				    ERR_PTR(urb->status));
		obmf_count(u->tp.core, OBMF_IF_RX_URB_ERRORS);
		set_bit(i, &u->rx_idle);
		obmf_usb_retry(u);
		return;
	}
	obmf_usb_rx_submit(u, i, GFP_ATOMIC);
}

/*
 * Count an interrupt IN error. The endpoint may have nothing to send for
 * hours, so a good transfer cannot be what ends a run of errors: a quiet
 * time does. A completion counts before it marks the transfer idle, so
 * the next submission, and the error that may follow it, come after the
 * count. A failed clear of the halt counts in the retry work while the
 * transfer is idle; a start may submit it meanwhile, and the two counts
 * may then meet: both are atomic, and a stale time only moves the start
 * of a run.
 */
static unsigned int obmf_usb_int_count(struct obmf_usb *u)
{
	unsigned long now = jiffies;
	unsigned long last = READ_ONCE(u->int_error_at);

	WRITE_ONCE(u->int_error_at, now);
	if (time_after(now, last + msecs_to_jiffies(OBMF_USB_INT_QUIET_MS)))
		atomic_set(&u->int_errors, 0);
	return atomic_inc_return(&u->int_errors);
}

static void obmf_usb_int_retry(struct obmf_usb *u)
{
	obmf_usb_retry_after(u, obmf_usb_int_count(u));
}

/* The interrupt IN submission; a KUnit case stands in for the USB core */
static int obmf_usb_int_urb_submit(struct obmf_usb *u, gfp_t gfp)
{
	KUNIT_STATIC_STUB_REDIRECT(obmf_usb_int_urb_submit, u, gfp);
	return usb_submit_urb(u->int_urb, gfp);
}

/*
 * Submit the interrupt IN transfer, held by the caller: its completion,
 * or the path that cleared OBMF_USB_INT_IDLE. Not submitted, it is idle
 * again.
 */
static void obmf_usb_int_submit(struct obmf_usb *u, gfp_t gfp)
{
	unsigned int errors;
	int ret;

	if (!obmf_usb_reading(u)) {
		set_bit(OBMF_USB_INT_IDLE, &u->flags);
		return;
	}
	ret = obmf_usb_int_urb_submit(u, gfp);
	if (!ret)
		return;
	if (ret == -EPERM || ret == -ENODEV) {
		set_bit(OBMF_USB_INT_IDLE, &u->flags);
		return;
	}
	obmf_count(u->tp.core, OBMF_IF_RX_URB_ERRORS);
	errors = obmf_usb_int_count(u);
	set_bit(OBMF_USB_INT_IDLE, &u->flags);
	obmf_usb_retry_after(u, errors);
}

/* The error path of a completion: count, give the transfer back, retry */
static void obmf_usb_int_error(struct obmf_usb *u)
{
	unsigned int errors = obmf_usb_int_count(u);

	set_bit(OBMF_USB_INT_IDLE, &u->flags);
	obmf_usb_retry_after(u, errors);
}

/* The value 1 of an IN event names the interrupt endpoint */
static void obmf_usb_int_complete(struct urb *urb)
{
	struct obmf_usb *u = urb->context;

	switch (urb->status) {
	case 0:
		atomic_set(&u->int_errors, 0);
		obmf_core_rx_notify(u->tp.core, urb->transfer_buffer,
				    urb->actual_length);
		break;
	case -ENOENT:
	case -ECONNRESET:
	case -ESHUTDOWN:
	case -ENODEV:
		set_bit(OBMF_USB_INT_IDLE, &u->flags);
		return;
	case -EPIPE:
		obmf_count(u->tp.core, OBMF_IF_STALLS);
		obmf_report(u->tp.core, &u->intf->dev, OBMF_EV_IN_STALL, -1, 1,
			    0);
		set_bit(OBMF_USB_STALL_INT, &u->flags);
		obmf_usb_int_error(u);
		return;
	case -EOVERFLOW:
		obmf_count(u->tp.core, OBMF_IF_RX_URB_ERRORS);
		obmf_report(u->tp.core, &u->intf->dev, OBMF_EV_IN_OVERFLOW, -1,
			    urb->transfer_buffer_length, 1);
		obmf_usb_int_error(u);
		return;
	default:
		dev_dbg_ratelimited(&u->intf->dev, "interrupt in error: %pe\n",
				    ERR_PTR(urb->status));
		obmf_count(u->tp.core, OBMF_IF_RX_URB_ERRORS);
		obmf_usb_int_error(u);
		return;
	}
	obmf_usb_int_submit(u, GFP_ATOMIC);
}

/* A cancel of a reading transfer; a KUnit case stands in for the USB core */
static void obmf_usb_kill(struct obmf_usb *u, struct urb *urb)
{
	KUNIT_STATIC_STUB_REDIRECT(obmf_usb_kill, u, urb);
	usb_kill_urb(urb);
}

/* A KUnit case stands in for the USB core here */
static int obmf_usb_rx_clear_halt(struct obmf_usb *u)
{
	KUNIT_STATIC_STUB_REDIRECT(obmf_usb_rx_clear_halt, u);
	return usb_clear_halt(u->udev, u->in_pipe);
}

/* A KUnit case stands in for the USB core here */
static int obmf_usb_int_clear_halt(struct obmf_usb *u)
{
	KUNIT_STATIC_STUB_REDIRECT(obmf_usb_int_clear_halt, u);
	return usb_clear_halt(u->udev, u->int_pipe);
}

/*
 * The retry work's part for interrupt IN: clear a halt, then resubmit.
 * Nothing once reading has stopped: the endpoint is not read again.
 */
static void obmf_usb_int_recover(struct obmf_usb *u)
{
	int ret;

	if (!obmf_usb_reading(u))
		return;
	if (test_and_clear_bit(OBMF_USB_STALL_INT, &u->flags)) {
		obmf_usb_kill(u, u->int_urb);
		ret = obmf_usb_int_clear_halt(u);
		if (ret) {
			if (ret != -ENODEV)
				obmf_report(u->tp.core, &u->intf->dev,
					    OBMF_EV_IN_CLEAR_HALT, -1, ret, 1);
			obmf_count(u->tp.core, OBMF_IF_RX_URB_ERRORS);
			set_bit(OBMF_USB_STALL_INT, &u->flags);
			obmf_usb_int_retry(u);
			return;
		}
	}
	if (test_and_clear_bit(OBMF_USB_INT_IDLE, &u->flags))
		obmf_usb_int_submit(u, GFP_KERNEL);
}

/*
 * OBMF-ICP over USB 1.0, 8.2: clear a bulk OUT halt. Sends fail with
 * -EPIPE from the stall until the clear succeeds, and the transfers
 * queued behind the stalled one are cancelled first, so the endpoint is
 * idle while its halt is cleared. A failed clear is tried again on its
 * own count: a bulk IN that works does not reset it.
 */
static void obmf_usb_clear_out(struct obmf_usb *u)
{
	int ret;

	/* Wait for a send that checked the flags before the stall */
	spin_lock(&u->send_lock);
	spin_unlock(&u->send_lock);
	usb_poison_anchored_urbs(&u->tx_anchor);
	WARN_ON_ONCE(!usb_anchor_empty(&u->tx_anchor));
	ret = usb_clear_halt(u->udev, u->out_pipe);
	usb_unpoison_anchored_urbs(&u->tx_anchor);
	if (ret) {
		if (ret != -ENODEV)
			obmf_report(u->tp.core, &u->intf->dev,
				    OBMF_EV_OUT_CLEAR_HALT, -1, ret, 0);
		obmf_count(u->tp.core, OBMF_IF_TX_URB_ERRORS);
		obmf_usb_retry_after(u, ++u->out_errors);
		return;
	}
	u->out_errors = 0;
	scoped_guard(spinlock, &u->send_lock)
		clear_bit(OBMF_USB_STALL_OUT, &u->flags);
}

static void obmf_usb_recover(struct work_struct *work)
{
	struct obmf_usb *u =
		container_of(to_delayed_work(work), struct obmf_usb, recover);
	int i, ret;

	if (test_bit(OBMF_USB_STALL_OUT, &u->flags) &&
	    !test_bit(OBMF_USB_FAILED, &u->flags))
		obmf_usb_clear_out(u);
	if (test_bit(OBMF_USB_FAILED, &u->flags))
		return;
	if (u->int_urb)
		obmf_usb_int_recover(u);
	if (test_bit(OBMF_USB_FAILED, &u->flags))
		return;
	if (test_and_clear_bit(OBMF_USB_STALL_IN, &u->flags)) {
		for (i = 0; i < OBMF_USB_RX_URBS; i++)
			obmf_usb_kill(u, u->rx_urb[i]);
		ret = obmf_usb_rx_clear_halt(u);
		if (ret) {
			if (ret != -ENODEV)
				obmf_report(u->tp.core, &u->intf->dev,
					    OBMF_EV_IN_CLEAR_HALT, -1, ret, 0);
			obmf_count(u->tp.core, OBMF_IF_RX_URB_ERRORS);
			set_bit(OBMF_USB_STALL_IN, &u->flags);
			obmf_usb_retry(u);
			return;
		}
	}
	for (i = 0; i < OBMF_USB_RX_URBS; i++)
		if (test_and_clear_bit(i, &u->rx_idle))
			obmf_usb_rx_submit(u, i, GFP_KERNEL);
}

/* One send's bulk OUT transfer, on the sender's stack */
struct obmf_usb_tx {
	struct obmf_usb *u;
	struct completion done;
};

static void obmf_usb_tx_complete(struct urb *urb)
{
	struct obmf_usb_tx *tx = urb->context;
	struct obmf_usb *u = tx->u;

	obmf_usb_fault(&u->fail_out, urb);
	/* Set before the sender wakes: no later send reaches the endpoint */
	if (urb->status == -EPIPE)
		set_bit(OBMF_USB_STALL_OUT, &u->flags);
	complete(&tx->done);
}

/*
 * A transfer that another path cancelled, or refused at submission: the
 * stop, or the clear of a bulk OUT halt
 */
static int obmf_usb_tx_cancelled(struct obmf_usb *u)
{
	return test_bit(OBMF_USB_STOPPED, &u->flags) ? -ENODEV : -EPIPE;
}

static int obmf_usb_tx_status(struct obmf_usb *u, struct urb *urb, size_t len)
{
	struct obmf_core *core = u->tp.core;

	switch (urb->status) {
	case 0:
		if (urb->actual_length == len) {
			obmf_count(core, OBMF_IF_TX_MESSAGES);
			return 0;
		}
		break;
	case -EPIPE:
		obmf_count(core, OBMF_IF_STALLS);
		obmf_report(core, &u->intf->dev, OBMF_EV_OUT_STALL, -1, 0, 0);
		mod_delayed_work(system_dfl_wq, &u->recover, 0);
		return -EPIPE;
	case -ENOENT:
		return obmf_usb_tx_cancelled(u);
	/*
	 * The USB core ended it, as it does at an unplug before the
	 * disconnect (usb_unbind_interface()): passed on, so the caller
	 * tells it from a send refused for a gone device
	 */
	case -ESHUTDOWN:
		return -ESHUTDOWN;
	case -ECONNRESET:
	case -ENODEV:
		return -ENODEV;
	}
	dev_dbg(&u->intf->dev, "bulk out failed: %pe, %u of %zu bytes\n",
		ERR_PTR(urb->status), urb->actual_length, len);
	obmf_count(core, OBMF_IF_TX_URB_ERRORS);
	return -EIO;
}

/*
 * A submission the USB core refused. With the anchor poisoned, the error
 * of the path that poisoned it; for lack of memory, -ENOMEM. A gone
 * device's refusals are -ENODEV, as the USB core's own: an endpoint
 * disabled (-ENOENT) with the device already marked gone, the unplug the
 * disconnect has yet to report, and a host controller that stopped
 * (-ESHUTDOWN), which for an interface not suspended is one going away.
 */
static int obmf_usb_tx_refused(struct obmf_usb *u, int ret)
{
	switch (ret) {
	case -EPERM:
		return obmf_usb_tx_cancelled(u);
	case -ENOENT:
		if (u->udev->state != USB_STATE_NOTATTACHED)
			break;
		fallthrough;
	case -ESHUTDOWN:
	case -ENODEV:
		return -ENODEV;
	}
	dev_dbg(&u->intf->dev, "bulk out submit failed: %pe\n", ERR_PTR(ret));
	obmf_count(u->tp.core, OBMF_IF_TX_URB_ERRORS);
	return ret == -ENOMEM ? -ENOMEM : -EIO;
}

/*
 * Under @send_lock, so that the stop, the quiesce and the clear of a
 * halt find every send that passed the check counted and its transfer
 * submitted. GFP_ATOMIC, as the lock is held: the poison of the anchor
 * spins while a transfer is on it and not yet submitted.
 */
static int obmf_usb_tx_submit(struct obmf_usb *u, struct urb *urb)
{
	int ret;

	guard(spinlock)(&u->send_lock);
	if (test_bit(OBMF_USB_STOPPED, &u->flags))
		return -ENODEV;
	if (test_bit(OBMF_USB_QUIESCED, &u->flags))
		return -EAGAIN;
	/* Until the recovery work has cleared the halt */
	if (test_bit(OBMF_USB_STALL_OUT, &u->flags))
		return -EPIPE;

	usb_anchor_urb(urb, &u->tx_anchor);
	ret = usb_submit_urb(urb, GFP_ATOMIC);
	if (!ret) {
		u->tx_count++;
		return 0;
	}
	usb_unanchor_urb(urb);
	return obmf_usb_tx_refused(u, ret);
}

static int obmf_usb_tx_wait(struct obmf_usb *u, struct obmf_usb_tx *tx,
			    struct urb *urb, size_t len,
			    unsigned int timeout_ms)
{
	if (wait_for_completion_timeout(&tx->done,
					msecs_to_jiffies(timeout_ms)))
		return obmf_usb_tx_status(u, urb, len);

	usb_kill_urb(urb);
	if (urb->status != -ENOENT)
		return obmf_usb_tx_status(u, urb, len);
	if (test_bit(OBMF_USB_STOPPED, &u->flags))
		return -ENODEV;
	dev_dbg(&u->intf->dev, "bulk out timed out after %u ms\n", timeout_ms);
	obmf_count(u->tp.core, OBMF_IF_TX_URB_ERRORS);
	return -ETIMEDOUT;
}

static bool obmf_usb_tx_idle(struct obmf_usb *u)
{
	guard(spinlock)(&u->send_lock);
	return !u->tx_count;
}

/*
 * Each send submits its own transfer, waits for it at most @timeout_ms
 * and then cancels it, whatever the other senders do. Once the stop has
 * begun it sends nothing and fails with -ENODEV, once the quiesce has
 * with -EAGAIN, and while a bulk OUT halt is not cleared with -EPIPE; a
 * transfer the USB core ends as the device goes fails with -ESHUTDOWN. A
 * message is never sent twice: a failed transfer is the caller's error.
 */
static int obmf_usb_send(struct obmf_transport *tp, const void *buf, size_t len,
			 unsigned int timeout_ms)
{
	struct obmf_usb *u = to_obmf_usb(tp);
	struct obmf_usb_tx tx = { .u = u };
	struct urb *urb;
	void *msg;
	bool idle;
	int ret;

	if (len > tp->max_tx_msg)
		return -EMSGSIZE;

	urb = usb_alloc_urb(0, GFP_KERNEL);
	if (!urb)
		return -ENOMEM;
	msg = kmemdup(buf, len, GFP_KERNEL);
	if (!msg) {
		usb_free_urb(urb);
		return -ENOMEM;
	}
	init_completion(&tx.done);
	usb_fill_bulk_urb(urb, u->udev, u->out_pipe, msg, len,
			  obmf_usb_tx_complete, &tx);
	urb->transfer_flags |= URB_FREE_BUFFER;
	/* OBMF-ICP over USB 1.0, 6.1: a ZLP ends a full-packet message */
	if (u->zlp)
		urb->transfer_flags |= URB_ZERO_PACKET;

	ret = obmf_usb_tx_submit(u, urb);
	if (!ret) {
		ret = obmf_usb_tx_wait(u, &tx, urb, len, timeout_ms);
		scoped_guard(spinlock, &u->send_lock)
			idle = !--u->tx_count;
		if (idle)
			wake_up(&u->tx_idle);
	}
	usb_free_urb(urb);
	return ret;
}

/*
 * Submits each reading transfer that is idle. The retry work, enabled
 * before a resume starts and queued by a bulk IN error during the start,
 * may submit one first: whichever clears its idle bit submits it.
 *
 * To clear a bulk IN halt the work kills both transfers, and a
 * submission in progress that its kill meets fails with -EPERM. That
 * transfer goes back to the work, which submits it after the clear. The
 * quiesce and the stops kill too, but never during a start: each runs
 * with the USB device locked, as the start does. So -EPERM fails the
 * start only once reading has stopped, which here means the transport
 * has failed.
 */
static int obmf_usb_start(struct obmf_transport *tp)
{
	struct obmf_usb *u = to_obmf_usb(tp);
	int i, ret;

	for (i = 0; i < OBMF_USB_RX_URBS; i++) {
		if (!test_and_clear_bit(i, &u->rx_idle))
			continue;
		ret = obmf_usb_rx_urb_submit(u, i, GFP_KERNEL);
		if (!ret)
			continue;
		set_bit(i, &u->rx_idle);
		if (ret != -EPERM || !obmf_usb_reading(u))
			return ret;
		/* A run already queued takes it as well */
		queue_delayed_work(system_dfl_wq, &u->recover, 0);
	}
	if (!u->int_urb || !test_and_clear_bit(OBMF_USB_INT_IDLE, &u->flags))
		return 0;
	ret = obmf_usb_int_urb_submit(u, GFP_KERNEL);
	if (ret)
		set_bit(OBMF_USB_INT_IDLE, &u->flags);
	return ret;
}

static void obmf_usb_stop(struct obmf_transport *tp)
{
	struct obmf_usb *u = to_obmf_usb(tp);
	int i;

	scoped_guard(spinlock, &u->send_lock)
		set_bit(OBMF_USB_STOPPED, &u->flags);
	/* A clear of a halt in progress unpoisons the anchor at its end */
	disable_delayed_work_sync(&u->recover);
	for (i = 0; i < OBMF_USB_RX_URBS; i++)
		usb_poison_urb(u->rx_urb[i]);
	usb_poison_urb(u->int_urb);
	usb_poison_anchored_urbs(&u->tx_anchor);
}

/*
 * For good: the poison refuses a transfer submitted after it, by a
 * completion or by the retry work, and cancels and waits for one
 * submitted before. The work stays enabled, as it clears a bulk OUT halt
 * for the sends that go on. The flag spares the submissions it would
 * refuse.
 */
static void obmf_usb_stop_rx(struct obmf_transport *tp)
{
	struct obmf_usb *u = to_obmf_usb(tp);
	int i;

	set_bit(OBMF_USB_RX_STOPPED, &u->flags);
	for (i = 0; i < OBMF_USB_RX_URBS; i++)
		usb_poison_urb(u->rx_urb[i]);
	usb_poison_urb(u->int_urb);
}

static void obmf_usb_quiesce(struct obmf_transport *tp)
{
	struct obmf_usb *u = to_obmf_usb(tp);
	int i;

	scoped_guard(spinlock, &u->send_lock)
		set_bit(OBMF_USB_QUIESCED, &u->flags);
	disable_delayed_work_sync(&u->recover);
	for (i = 0; i < OBMF_USB_RX_URBS; i++)
		obmf_usb_kill(u, u->rx_urb[i]);
	obmf_usb_kill(u, u->int_urb);
	/* Each send in flight ends within its own timeout */
	wait_event(u->tx_idle, obmf_usb_tx_idle(u));
}

static int obmf_usb_resume_rx(struct obmf_transport *tp)
{
	struct obmf_usb *u = to_obmf_usb(tp);
	int ret;

	clear_bit(OBMF_USB_QUIESCED, &u->flags);
	clear_bit(OBMF_USB_STALL_IN, &u->flags);
	clear_bit(OBMF_USB_STALL_INT, &u->flags);
	atomic_set(&u->errors, 0);
	atomic_set(&u->int_errors, 0);
	enable_delayed_work(&u->recover);
	/* A failed core stays failed until the interface is bound again */
	if (test_bit(OBMF_USB_FAILED, &u->flags))
		return 0;
	ret = obmf_usb_start(tp);
	/* The quiesce may have cancelled the clear of a bulk OUT halt */
	if (!ret && test_bit(OBMF_USB_STALL_OUT, &u->flags))
		mod_delayed_work(system_dfl_wq, &u->recover, 0);
	return ret;
}

static void obmf_usb_release_work(struct work_struct *work)
{
	struct obmf_usb_release *r =
		container_of(work, struct obmf_usb_release, work);
	struct usb_interface *intf = r->intf;
	struct usb_device *udev = interface_to_usbdev(intf);
	struct obmf_transport *tp;

	usb_lock_device(udev);
	/* Only the binding that asked: an unbind and a bind may come first */
	if (intf->dev.driver == &obmf_usb_driver.driver) {
		tp = usb_get_intfdata(intf);
		if (tp && READ_ONCE(to_obmf_usb(tp)->released)) {
			dev_dbg(&intf->dev,
				"released after a failed discovery\n");
			usb_driver_release_interface(&obmf_usb_driver, intf);
		}
	}
	usb_unlock_device(udev);
	usb_put_intf(intf);
	kfree(r);
}

static void obmf_usb_release_intf(struct obmf_transport *tp)
{
	struct obmf_usb *u = to_obmf_usb(tp);

	u->release->intf = usb_get_intf(u->intf);
	WRITE_ONCE(u->released, true);
	queue_work(obmf_usb_wq, &u->release->work);
}

static const struct obmf_transport_ops obmf_usb_ops = {
	.start = obmf_usb_start,
	.stop = obmf_usb_stop,
	.quiesce = obmf_usb_quiesce,
	.resume = obmf_usb_resume_rx,
	.send = obmf_usb_send,
	.release = obmf_usb_release_intf,
	.stop_rx = obmf_usb_stop_rx,
};

static const struct obmf_usb_func_desc *
obmf_usb_func_desc(struct usb_host_interface *alt)
{
	const struct obmf_usb_func_desc *d;
	unsigned char *p = alt->extra;
	int left = alt->extralen;

	while (left >= 2 && p[0] >= 2 && p[0] <= left) {
		d = (const struct obmf_usb_func_desc *)p;
		if (p[1] == USB_DT_CS_INTERFACE && d->length >= sizeof(*d) &&
		    d->descriptor_subtype == OBMF_USB_FUNCTIONAL)
			return d;
		left -= p[0];
		p += p[0];
	}
	return NULL;
}

static void obmf_usb_free(struct obmf_usb *u)
{
	int i;

	if (!u)
		return;
	for (i = 0; i < OBMF_USB_RX_URBS; i++) {
		if (u->rx_urb[i])
			kfree(u->rx_urb[i]->transfer_buffer);
		usb_free_urb(u->rx_urb[i]);
	}
	if (u->int_urb)
		kfree(u->int_urb->transfer_buffer);
	usb_free_urb(u->int_urb);
	/* A queued release frees itself */
	if (!u->released)
		kfree(u->release);
	kfree(u);
}

DEFINE_FREE(obmf_usb, struct obmf_usb *, obmf_usb_free(_T))

/* @int_ep: the interrupt IN endpoint to read, of @int_len bytes, or NULL */
static int obmf_usb_alloc_urbs(struct obmf_usb *u,
			       const struct usb_host_endpoint *int_ep,
			       size_t int_len)
{
	void *buf;
	int i;

	for (i = 0; i < OBMF_USB_RX_URBS; i++) {
		u->rx_urb[i] = usb_alloc_urb(0, GFP_KERNEL);
		if (!u->rx_urb[i])
			return -ENOMEM;
		buf = kmalloc(u->rx_len, GFP_KERNEL);
		if (!buf)
			return -ENOMEM;
		usb_fill_bulk_urb(u->rx_urb[i], u->udev, u->in_pipe, buf,
				  u->rx_len, obmf_usb_rx_complete, u);
		set_bit(i, &u->rx_idle);
	}
	if (!int_ep)
		return 0;
	u->int_urb = usb_alloc_urb(0, GFP_KERNEL);
	if (!u->int_urb)
		return -ENOMEM;
	/*
	 * One message per transfer (OBMF-ICP over USB 1.0, 6). Above one
	 * packet, a transfer ends at a short packet or a full buffer, so this
	 * relies on the device ending a message that fills its last packet
	 * with a zero-length packet, as on bulk IN; the binding defines that
	 * packet for bulk endpoints only.
	 */
	buf = kmalloc(int_len, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	u->int_pipe = usb_rcvintpipe(u->udev, usb_endpoint_num(&int_ep->desc));
	usb_fill_int_urb(u->int_urb, u->udev, u->int_pipe, buf, int_len,
			 obmf_usb_int_complete, u, int_ep->desc.bInterval);
	set_bit(OBMF_USB_INT_IDLE, &u->flags);
	return 0;
}

static int obmf_usb_check(struct usb_interface *intf,
			  const struct obmf_usb_func_desc *d)
{
	u16 wr = le16_to_cpu(d->max_wr_transfer_size);
	u16 rd = le16_to_cpu(d->max_rd_transfer_size);
	u16 ver = le16_to_cpu(d->bcd_obmf_version);

	if (d->length > sizeof(*d))
		dev_dbg(&intf->dev,
			"functional descriptor of %u bytes, %zu used\n",
			d->length, sizeof(*d));
	if (d->multimessage_support)
		return dev_err_probe(&intf->dev, -ENODEV,
				     "multimessage transfers not supported\n");
	if (ver >> 8 != OBMF_USB_VERSION >> 8)
		return dev_err_probe(&intf->dev, -ENODEV,
				     "unsupported OBMF-ICP version %x.%02x\n",
				     ver >> 8, ver & 0xff);
	if (wr < OBMF_USB_MIN_TRANSFER || rd < OBMF_USB_MIN_TRANSFER)
		return dev_err_probe(&intf->dev, -ENODEV,
				     "transfer sizes %u/%u too small\n", wr,
				     rd);
	return 0;
}

/*
 * The message limits and the bulk IN buffer: from the functional
 * descriptor, or from the bulk endpoints for one message per packet,
 * where a longer buffer would join two messages.
 */
static int obmf_usb_limits(struct usb_interface *intf,
			   const struct obmf_usb_profile *pf,
			   const struct usb_endpoint_descriptor *in,
			   const struct usb_endpoint_descriptor *out,
			   struct obmf_transport *tp, size_t *rx_len)
{
	const struct obmf_usb_func_desc *d;
	u16 wr, rd;
	int ret;

	if (!pf->func_desc) {
		tp->max_tx_msg =
			min_t(size_t, usb_endpoint_maxp(out), pf->max_packet);
		tp->max_rx_msg =
			min_t(size_t, usb_endpoint_maxp(in), pf->max_packet);
		if (tp->max_tx_msg < OBMF_USB_MIN_TRANSFER ||
		    tp->max_rx_msg < OBMF_USB_MIN_TRANSFER)
			return dev_err_probe(&intf->dev, -ENODEV,
					     "packet sizes %zu/%zu too small\n",
					     tp->max_tx_msg, tp->max_rx_msg);
		*rx_len = tp->max_rx_msg;
		return 0;
	}

	d = obmf_usb_func_desc(intf->cur_altsetting);
	if (!d)
		return dev_err_probe(&intf->dev, -ENODEV,
				     "no OBMF-ICP functional descriptor\n");
	ret = obmf_usb_check(intf, d);
	if (ret)
		return ret;
	/*
	 * Whether the transfer sizes count the message header is open: send
	 * and ask for whole messages within them, accept a header more. The
	 * bulk IN buffer takes the largest transfer the device may send: the
	 * device cannot be told a smaller one, and a longer transfer fails
	 * before its header is seen. The core limits each channel's messages
	 * to OBMF_MAX_MSG and refuses larger device requests.
	 */
	wr = le16_to_cpu(d->max_wr_transfer_size);
	rd = le16_to_cpu(d->max_rd_transfer_size);
	tp->max_tx_msg = min_t(size_t, wr, OBMF_MAX_MSG);
	tp->max_rx_msg = rd;
	if (wr > OBMF_MAX_MSG || rd > OBMF_MAX_MSG)
		dev_notice(&intf->dev,
			   "wr/rd transfer sizes %u/%u, message limit %zu\n",
			   wr, rd, OBMF_MAX_MSG);
	*rx_len = tp->max_rx_msg + OBMF_HDR_LEN;
	return 0;
}

/*
 * OBMF-ICP over USB 1.0, 5.2: wMaxRdInterruptSize "SHALL fit into single
 * Interrupt IN transfer size", and is 0 without the endpoint. The first
 * interrupt IN endpoint is read when the size is non-zero and fits what
 * the endpoint moves in one service interval; otherwise it is left
 * unread, with a warning. The functional descriptor is already checked.
 */
static const struct usb_host_endpoint *
obmf_usb_int_in(struct usb_interface *intf, const struct obmf_usb_profile *pf,
		size_t *len)
{
	struct usb_host_interface *alt = intf->cur_altsetting;
	const struct usb_host_endpoint *ep = NULL;
	u32 fit;
	u16 rd;
	int i;

	if (!pf->func_desc)
		return NULL;
	rd = le16_to_cpu(obmf_usb_func_desc(alt)->max_rd_interrupt_size);
	for (i = 0; i < alt->desc.bNumEndpoints && !ep; i++)
		if (usb_endpoint_is_int_in(&alt->endpoint[i].desc))
			ep = &alt->endpoint[i];
	if (!ep) {
		if (rd)
			dev_warn(&intf->dev,
				 "wMaxRdInterruptSize %u without an interrupt in endpoint\n",
				 rd);
		return NULL;
	}
	if (!rd) {
		dev_warn(&intf->dev,
			 "interrupt in endpoint with wMaxRdInterruptSize 0, not read\n");
		return NULL;
	}
	fit = usb_endpoint_max_periodic_payload(interface_to_usbdev(intf), ep);
	if (rd > fit) {
		dev_warn(&intf->dev,
			 "wMaxRdInterruptSize %u over the interrupt in endpoint's %u bytes, not read\n",
			 rd, fit);
		return NULL;
	}
	*len = rd;
	return ep;
}

static int obmf_usb_probe(struct usb_interface *intf,
			  const struct usb_device_id *id)
{
	const struct obmf_usb_proto *proto = (const void *)id->driver_info;
	struct usb_endpoint_descriptor *in, *out;
	const struct usb_host_endpoint *int_ep;
	const struct obmf_usb_profile *pf;
	struct obmf_transport tp = {};
	size_t rx_len, int_len = 0;
	struct obmf_core *core;
	int ret;

	/* A dynamic ID (new_id) without a reference ID has none */
	if (!proto)
		return -ENODEV;
	pf = proto->profile;

	ret = usb_find_common_endpoints(intf->cur_altsetting, &in, &out, NULL,
					NULL);
	if (ret)
		return dev_err_probe(&intf->dev, ret, "no bulk endpoints\n");
	ret = obmf_usb_limits(intf, pf, in, out, &tp, &rx_len);
	if (ret)
		return ret;
	int_ep = obmf_usb_int_in(intf, pf, &int_len);

	struct obmf_usb *u __free(obmf_usb) = kzalloc_obj(*u, GFP_KERNEL);
	if (!u)
		return -ENOMEM;
	u->release = kzalloc_obj(*u->release, GFP_KERNEL);
	if (!u->release)
		return -ENOMEM;
	INIT_WORK(&u->release->work, obmf_usb_release_work);
	u->intf = intf;
	u->udev = interface_to_usbdev(intf);
	u->in_pipe = usb_rcvbulkpipe(u->udev, usb_endpoint_num(in));
	u->out_pipe = usb_sndbulkpipe(u->udev, usb_endpoint_num(out));
	init_usb_anchor(&u->tx_anchor);
	spin_lock_init(&u->send_lock);
	init_waitqueue_head(&u->tx_idle);
	INIT_DELAYED_WORK(&u->recover, obmf_usb_recover);
	obmf_usb_fault_init(&u->fail_in);
	obmf_usb_fault_init(&u->fail_out);

	u->tp.ops = &obmf_usb_ops;
	u->tp.dev = &intf->dev;
	u->tp.max_tx_msg = tp.max_tx_msg;
	u->tp.max_rx_msg = tp.max_rx_msg;
	u->tp.resp_timeout_floor_ms = pf->resp_timeout_floor_ms;
	/* An interface shares its device's companion, the port object */
	u->tp.acpi_adr = intf->cur_altsetting->desc.bInterfaceNumber;
	/* The channel nodes are below the interface's, found by its number */
	if (u->udev->dev.of_node && !intf->dev.of_node)
		dev_dbg(&intf->dev, "interface %u has no DT node\n",
			intf->cur_altsetting->desc.bInterfaceNumber);
	ret = obmf_dialect_attach(&u->tp, proto);
	if (ret)
		return ret;
	u->rx_len = rx_len;
	u->zlp = pf->zlp;

	ret = obmf_usb_alloc_urbs(u, int_ep, int_len);
	if (ret)
		return ret;
	usb_set_intfdata(intf, &u->tp);

	core = obmf_core_create(&u->tp);
	if (!core)
		return -ENOMEM;

	ret = obmf_core_bind(core);
	if (ret) {
		obmf_core_unbind(core, false);
		return ret;
	}
	obmf_usb_fault_add(u);
	retain_and_null_ptr(u);
	return 0;
}

static void obmf_usb_disconnect(struct usb_interface *intf)
{
	struct obmf_transport *tp = usb_get_intfdata(intf);
	struct obmf_usb *u = to_obmf_usb(tp);

	obmf_core_unbind(tp->core, u->udev->state != USB_STATE_NOTATTACHED);
	obmf_usb_free(u);
}

static int obmf_usb_suspend(struct usb_interface *intf, pm_message_t message)
{
	struct obmf_transport *tp = usb_get_intfdata(intf);

	return obmf_core_quiesce(tp->core);
}

static int obmf_usb_resume(struct usb_interface *intf)
{
	struct obmf_transport *tp = usb_get_intfdata(intf);

	return obmf_core_resume(tp->core);
}

static const struct obmf_usb_profile obmf_usb_icp_profile = {
	.func_desc = true,
	.zlp = true,
};

static const struct obmf_usb_proto obmf_usb_icp = {
	.profile = &obmf_usb_icp_profile,
};

static const struct usb_device_id obmf_usb_ids[] = {
	{ USB_INTERFACE_INFO(USB_CLASS_MISC, OBMF_USB_SUBCLASS,
			     OBMF_USB_PROTOCOL),
	  .driver_info = (kernel_ulong_t)&obmf_usb_icp },
#ifdef CONFIG_OBMF_LSTP
	OBMF_LSTP_USB_IDS
#endif
	{}
};
MODULE_DEVICE_TABLE(usb, obmf_usb_ids);

static struct usb_driver obmf_usb_driver = {
	.name = "obmf",
	.probe = obmf_usb_probe,
	.disconnect = obmf_usb_disconnect,
	.suspend = obmf_usb_suspend,
	.resume = obmf_usb_resume,
	.id_table = obmf_usb_ids,
	.soft_unbind = 1,
};

static int __init obmf_usb_init(void)
{
	int ret;

	/* Freezable, as the hub's: a release waits for the system to wake */
	obmf_usb_wq = alloc_workqueue("obmf-usb", WQ_FREEZABLE | WQ_UNBOUND, 0);
	if (!obmf_usb_wq)
		return -ENOMEM;
	obmf_debugfs_init(usb_debug_root);
	ret = usb_register(&obmf_usb_driver);
	if (ret) {
		obmf_debugfs_exit();
		destroy_workqueue(obmf_usb_wq);
	}
	return ret;
}
module_init(obmf_usb_init);

static void __exit obmf_usb_exit(void)
{
	usb_deregister(&obmf_usb_driver);
	/* A release queued before the last unbind runs in this module */
	destroy_workqueue(obmf_usb_wq);
	/*
	 * A device link to a function device may still hold its last
	 * reference, put later from the device-link workqueue; the release
	 * runs in this module.
	 */
	device_link_wait_removal();
	obmf_debugfs_exit();
}
module_exit(obmf_usb_exit);

MODULE_DESCRIPTION("OBMF-ICP over USB");
MODULE_LICENSE("GPL");
/*
 * Nothing on the wire tells the register layouts apart: name the one the
 * module was built for, in the word the bind line uses
 * (obmf_core_layout()), so it can be read before the module is loaded.
 */
MODULE_INFO(layout, OBMF_LAYOUT_WORD);

#if IS_ENABLED(CONFIG_OBMF_KUNIT_TEST)
#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/iopoll.h>
#include <linux/tracepoint.h>
#include <trace/events/printk.h>

#include "obmf-kunit.h"

const struct attribute_group **obmf_usb_kunit_dev_groups(void)
{
	return obmf_usb_driver.dev_groups;
}

static struct usb_interface *obmf_usb_test_intf(struct kunit *test)
{
	struct usb_interface *intf =
		kunit_kzalloc(test, sizeof(*intf), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, intf);
	intf->cur_altsetting =
		kunit_kzalloc(test, sizeof(*intf->cur_altsetting), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, intf->cur_altsetting);
	return intf;
}

/* An ID without a protocol, as new_id makes without a reference ID */
static void obmf_usb_test_no_proto(struct kunit *test)
{
	const struct usb_device_id id = {};

	KUNIT_EXPECT_EQ(test, obmf_usb_probe(obmf_usb_test_intf(test), &id),
			-ENODEV);
}

/*
 * Without a functional descriptor: packets below the minimum transfer
 * refused in either direction, larger ones cut to the profile's packet
 */
static void obmf_usb_test_limits(struct kunit *test)
{
	static const struct obmf_usb_profile pf = { .max_packet = 512 };
	struct usb_interface *intf = obmf_usb_test_intf(test);
	struct usb_endpoint_descriptor in = {}, out = {};
	struct obmf_transport tp = {};
	size_t rx_len = 0;

	in.wMaxPacketSize = cpu_to_le16(OBMF_USB_MIN_TRANSFER);
	out.wMaxPacketSize = cpu_to_le16(OBMF_USB_MIN_TRANSFER);
	KUNIT_EXPECT_EQ(test,
			obmf_usb_limits(intf, &pf, &in, &out, &tp, &rx_len), 0);
	KUNIT_EXPECT_EQ(test, tp.max_tx_msg, OBMF_USB_MIN_TRANSFER);
	KUNIT_EXPECT_EQ(test, tp.max_rx_msg, OBMF_USB_MIN_TRANSFER);
	KUNIT_EXPECT_EQ(test, rx_len, OBMF_USB_MIN_TRANSFER);

	out.wMaxPacketSize = cpu_to_le16(OBMF_USB_MIN_TRANSFER - 1);
	KUNIT_EXPECT_EQ(test,
			obmf_usb_limits(intf, &pf, &in, &out, &tp, &rx_len),
			-ENODEV);
	out.wMaxPacketSize = cpu_to_le16(OBMF_USB_MIN_TRANSFER);
	in.wMaxPacketSize = cpu_to_le16(OBMF_USB_MIN_TRANSFER - 1);
	KUNIT_EXPECT_EQ(test,
			obmf_usb_limits(intf, &pf, &in, &out, &tp, &rx_len),
			-ENODEV);

	in.wMaxPacketSize = cpu_to_le16(1024);
	out.wMaxPacketSize = cpu_to_le16(1024);
	KUNIT_EXPECT_EQ(test,
			obmf_usb_limits(intf, &pf, &in, &out, &tp, &rx_len), 0);
	KUNIT_EXPECT_EQ(test, tp.max_tx_msg, 512);
	KUNIT_EXPECT_EQ(test, tp.max_rx_msg, 512);
	KUNIT_EXPECT_EQ(test, rx_len, 512);
}

struct func_desc_vec {
	u8 length;
	u8 multimessage;
	u16 version;
	int ret;
};

/*
 * The functional descriptor: a longer one is taken, its first 14 bytes
 * read, and a shorter one is not found. A nonzero bMultimessageSupport or
 * another major version refuses the interface, another minor version
 * does not.
 */
static void obmf_usb_test_func_desc(struct kunit *test)
{
	static const struct func_desc_vec vecs[] = {
		{ 14, 0, 0x0100, 0 },	    { 20, 0, 0x0100, 0 },
		{ 13, 0, 0x0100, -ENODEV }, { 14, 1, 0x0100, -ENODEV },
		{ 14, 0, 0x0200, -ENODEV }, { 14, 0, 0x0105, 0 },
	};
	static const struct obmf_usb_profile pf = { .func_desc = true };
	struct usb_interface *intf = obmf_usb_test_intf(test);
	struct usb_endpoint_descriptor in = {}, out = {};
	struct obmf_usb_func_desc *d;
	struct obmf_transport tp;
	size_t rx_len;
	u8 *buf;
	int i;

	buf = kunit_kzalloc(test, 32, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	d = (struct obmf_usb_func_desc *)buf;
	for (i = 0; i < ARRAY_SIZE(vecs); i++) {
		memset(buf, 0xff, 32);
		d->length = vecs[i].length;
		d->descriptor_type = USB_DT_CS_INTERFACE;
		d->descriptor_subtype = OBMF_USB_FUNCTIONAL;
		d->multimessage_support = vecs[i].multimessage;
		d->max_wr_transfer_size = cpu_to_le16(256);
		d->max_rd_transfer_size = cpu_to_le16(128);
		d->bcd_obmf_version = cpu_to_le16(vecs[i].version);
		intf->cur_altsetting->extra = buf;
		intf->cur_altsetting->extralen = vecs[i].length;
		memset(&tp, 0, sizeof(tp));
		rx_len = 0;
		KUNIT_EXPECT_EQ_MSG(test,
				    obmf_usb_limits(intf, &pf, &in, &out, &tp,
						    &rx_len),
				    vecs[i].ret, "vector %d", i);
		if (vecs[i].ret)
			continue;
		KUNIT_EXPECT_EQ_MSG(test, tp.max_tx_msg, 256, "vector %d", i);
		KUNIT_EXPECT_EQ_MSG(test, tp.max_rx_msg, 128, "vector %d", i);
		KUNIT_EXPECT_EQ_MSG(test, rx_len, 128 + OBMF_HDR_LEN,
				    "vector %d", i);
	}
}

struct obmf_usb_test_lines {
	const char *text;
	atomic_t n;
};

/* Called with interrupts off, from every printk */
static void obmf_usb_test_line(void *data, const char *buf, size_t len)
{
	struct obmf_usb_test_lines *l = data;

	if (strnstr(buf, l->text, len))
		atomic_inc(&l->n);
}

/*
 * A write transfer size above OBMF_MAX_MSG is cut to it; the read size
 * is taken as declared, as the bulk IN buffer must hold the largest
 * transfer. Either above OBMF_MAX_MSG gives one line that names both
 * and the message limit.
 */
static void obmf_usb_test_max_transfer(struct kunit *test)
{
	static const struct {
		u16 wr, rd;
		size_t tx, rx;
		const char *line;
		int n;
	} vecs[] = {
		{ 65535, 65535, OBMF_MAX_MSG, 65535,
		  "wr/rd transfer sizes 65535/65535, message limit 4100", 1 },
		{ 4101, 512, OBMF_MAX_MSG, 512,
		  "wr/rd transfer sizes 4101/512, message limit 4100", 1 },
		{ 512, 8192, 512, 8192,
		  "wr/rd transfer sizes 512/8192, message limit 4100", 1 },
		{ 4100, 4100, 4100, 4100, "wr/rd transfer sizes", 0 },
	};
	static const struct obmf_usb_profile pf = { .func_desc = true };
	struct usb_interface *intf = obmf_usb_test_intf(test);
	struct usb_endpoint_descriptor in = {}, out = {};
	struct obmf_usb_test_lines lines;
	struct obmf_usb_func_desc *d;
	struct obmf_transport tp;
	size_t rx_len;
	int i, ret;

	if (!IS_ENABLED(CONFIG_PRINTK) || !IS_ENABLED(CONFIG_TRACEPOINTS))
		kunit_skip(test, "needs CONFIG_PRINTK and CONFIG_TRACEPOINTS");
	BUILD_BUG_ON(OBMF_MAX_MSG != 4100);
	d = kunit_kzalloc(test, sizeof(*d), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, d);
	d->length = sizeof(*d);
	d->descriptor_type = USB_DT_CS_INTERFACE;
	d->descriptor_subtype = OBMF_USB_FUNCTIONAL;
	d->bcd_obmf_version = cpu_to_le16(0x0100);
	intf->cur_altsetting->extra = (u8 *)d;
	intf->cur_altsetting->extralen = sizeof(*d);
	for (i = 0; i < ARRAY_SIZE(vecs); i++) {
		d->max_wr_transfer_size = cpu_to_le16(vecs[i].wr);
		d->max_rd_transfer_size = cpu_to_le16(vecs[i].rd);
		memset(&tp, 0, sizeof(tp));
		rx_len = 0;
		lines.text = vecs[i].line;
		atomic_set(&lines.n, 0);
		ret = register_trace_console(obmf_usb_test_line, &lines);
		KUNIT_ASSERT_EQ(test, ret, 0);
		ret = obmf_usb_limits(intf, &pf, &in, &out, &tp, &rx_len);
		unregister_trace_console(obmf_usb_test_line, &lines);
		KUNIT_EXPECT_EQ_MSG(test, ret, 0, "vector %d", i);
		tracepoint_synchronize_unregister();
		KUNIT_EXPECT_EQ_MSG(test, tp.max_tx_msg, vecs[i].tx,
				    "vector %d", i);
		KUNIT_EXPECT_EQ_MSG(test, tp.max_rx_msg, vecs[i].rx,
				    "vector %d", i);
		KUNIT_EXPECT_EQ_MSG(test, rx_len, vecs[i].rx + OBMF_HDR_LEN,
				    "vector %d", i);
		KUNIT_EXPECT_EQ_MSG(test, atomic_read(&lines.n), vecs[i].n,
				    "vector %d", i);
	}
}

/*
 * An EF/09/01 interface matches the OBMF-ICP class entry for any
 * VID/PID, one that other entries list too; another
 * class, subclass or protocol matches no entry. The USB core matches no
 * interface class of a device whose device class is vendor-specific, so
 * the devices here have device class 0 or EF (Miscellaneous).
 */
static void obmf_usb_test_class_entry(struct kunit *test)
{
	static const struct {
		u16 vid, pid;
		u8 class;
	} devs[] = {
		{ 0x0000, 0x0000, 0 },
		{ 0x1d6b, 0x0104, USB_CLASS_MISC },
		{ 0x0955, 0xcf11, 0 },
		{ 0xffff, 0xffff, USB_CLASS_MISC },
	};
	static const u8 other[][3] = {
		{ USB_CLASS_MISC, OBMF_USB_SUBCLASS, OBMF_USB_PROTOCOL + 1 },
		{ USB_CLASS_MISC, OBMF_USB_SUBCLASS + 1, OBMF_USB_PROTOCOL },
		{ USB_CLASS_MISC, OBMF_USB_SUBCLASS - 1, OBMF_USB_PROTOCOL },
		{ USB_CLASS_VENDOR_SPEC, OBMF_USB_SUBCLASS, OBMF_USB_PROTOCOL },
		{ USB_CLASS_MISC, OBMF_USB_SUBCLASS, 0 },
	};
	struct usb_interface *intf = obmf_usb_test_intf(test);
	struct usb_interface_descriptor *d = &intf->cur_altsetting->desc;
	struct usb_device *udev =
		kunit_kzalloc(test, sizeof(*udev), GFP_KERNEL);
	const struct usb_device_id *id;
	const struct obmf_usb_proto *proto;
	int i;

	KUNIT_ASSERT_NOT_NULL(test, udev);
	intf->dev.parent = &udev->dev;
	for (i = 0; i < ARRAY_SIZE(devs); i++) {
		udev->descriptor.idVendor = cpu_to_le16(devs[i].vid);
		udev->descriptor.idProduct = cpu_to_le16(devs[i].pid);
		udev->descriptor.bDeviceClass = devs[i].class;
		d->bInterfaceClass = USB_CLASS_MISC;
		d->bInterfaceSubClass = OBMF_USB_SUBCLASS;
		d->bInterfaceProtocol = OBMF_USB_PROTOCOL;
		id = usb_match_id(intf, obmf_usb_ids);
		KUNIT_ASSERT_PTR_EQ_MSG(test, id, &obmf_usb_ids[0], "%04x:%04x",
					devs[i].vid, devs[i].pid);
		proto = (const struct obmf_usb_proto *)id->driver_info;
		KUNIT_EXPECT_PTR_EQ(test, proto, &obmf_usb_icp);
	}
	KUNIT_EXPECT_EQ(test, USB_CLASS_MISC, 0xef);
	KUNIT_EXPECT_EQ(test, OBMF_USB_SUBCLASS, 0x09);
	KUNIT_EXPECT_EQ(test, OBMF_USB_PROTOCOL, 0x01);

	udev->descriptor.idVendor = cpu_to_le16(0x1d6b);
	udev->descriptor.idProduct = cpu_to_le16(0x0104);
	udev->descriptor.bDeviceClass = 0;
	for (i = 0; i < ARRAY_SIZE(other); i++) {
		d->bInterfaceClass = other[i][0];
		d->bInterfaceSubClass = other[i][1];
		d->bInterfaceProtocol = other[i][2];
		KUNIT_EXPECT_NULL_MSG(test, usb_match_id(intf, obmf_usb_ids),
				      "%02x/%02x/%02x", other[i][0],
				      other[i][1], other[i][2]);
	}
}

#ifdef CONFIG_OBMF_DIALECTS
static ssize_t obmf_usb_test_encode(struct obmf_channel *ch, u8 *buf,
				    size_t len, size_t cap)
{
	return len;
}

static ssize_t obmf_usb_test_decode(struct obmf_channel *ch, const u8 *in,
				    size_t len, u8 *out, size_t cap,
				    u8 pending_cmd, unsigned long *levels)
{
	return -EPROTO;
}

/*
 * A dialect with one of encode and decode, or with nothing set: each of
 * the two checks warns once, inside obmf_test_warns()
 */
static void obmf_usb_test_bad_dialect(struct kunit *test)
{
	static const struct obmf_usb_profile pf = { .max_packet = 64 };
	static const struct obmf_dialect bad[] = {
		{ .encode = obmf_usb_test_encode },
		{ .decode = obmf_usb_test_decode },
		{},
	};
	struct usb_interface *intf = obmf_usb_test_intf(test);
	struct obmf_usb_proto proto = { .profile = &pf };
	const struct usb_device_id id = {
		.driver_info = (kernel_ulong_t)&proto,
	};
	struct usb_host_endpoint *ep;
	struct usb_device *udev;
	int i;

	ep = kunit_kcalloc(test, 2, sizeof(*ep), GFP_KERNEL);
	udev = kunit_kzalloc(test, sizeof(*udev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ep);
	KUNIT_ASSERT_NOT_NULL(test, udev);
	ep[0].desc.bEndpointAddress = USB_DIR_IN | 1;
	ep[1].desc.bEndpointAddress = USB_DIR_OUT | 2;
	for (i = 0; i < 2; i++) {
		ep[i].desc.bmAttributes = USB_ENDPOINT_XFER_BULK;
		ep[i].desc.wMaxPacketSize = cpu_to_le16(64);
	}
	intf->cur_altsetting->endpoint = ep;
	intf->cur_altsetting->desc.bNumEndpoints = 2;
	intf->dev.parent = &udev->dev;

	obmf_test_warns(test)
	{
		for (i = 0; i < ARRAY_SIZE(bad); i++) {
			proto.dialect = &bad[i];
			KUNIT_EXPECT_EQ_MSG(test, obmf_usb_probe(intf, &id),
					    -EINVAL, "table %d", i);
		}
	}
}

#endif /* CONFIG_OBMF_DIALECTS */
/* An interface with no USB device: the bulk OUT state of a probe */
static struct obmf_usb *obmf_usb_test_tx(struct kunit *test)
{
	struct obmf_usb *u = kunit_kzalloc(test, sizeof(*u), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, u);
	u->tp.core = kunit_kzalloc(test, sizeof(*u->tp.core), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, u->tp.core);
	u->intf = obmf_usb_test_intf(test);
	init_usb_anchor(&u->tx_anchor);
	spin_lock_init(&u->send_lock);
	init_waitqueue_head(&u->tx_idle);
	INIT_DELAYED_WORK(&u->recover, obmf_usb_recover);
	obmf_usb_fault_init(&u->fail_in);
	obmf_usb_fault_init(&u->fail_out);
	return u;
}

KUNIT_DEFINE_ACTION_WRAPPER(obmf_usb_test_free_urb, usb_free_urb, struct urb *);

/* A send's transfer with no device, which the USB core refuses */
static struct urb *obmf_usb_test_tx_urb(struct kunit *test,
					struct obmf_usb_tx *tx)
{
	struct urb *urb = usb_alloc_urb(0, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, urb);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, obmf_usb_test_free_urb,
						  urb),
			0);
	init_completion(&tx->done);
	usb_fill_bulk_urb(urb, NULL, 0, NULL, 0, obmf_usb_tx_complete, tx);
	return urb;
}

static long obmf_usb_test_tx_errors(struct obmf_usb *u)
{
	return atomic_long_read(&u->tp.core->cnt[OBMF_IF_TX_URB_ERRORS]);
}

/*
 * A send is refused, nothing submitted, by the stop with -ENODEV, by
 * the quiesce with -EAGAIN and while an OUT halt is marked with -EPIPE,
 * in that order. A submission the USB core refuses leaves nothing on
 * the anchor and nothing counted in flight; -ENOMEM is passed on.
 */
static void obmf_usb_test_tx_submit(struct kunit *test)
{
	static const struct {
		unsigned long flags;
		int ret;
	} cases[] = {
		{ BIT(OBMF_USB_STOPPED) | BIT(OBMF_USB_QUIESCED) |
			  BIT(OBMF_USB_STALL_OUT),
		  -ENODEV },
		{ BIT(OBMF_USB_QUIESCED) | BIT(OBMF_USB_STALL_OUT), -EAGAIN },
		{ BIT(OBMF_USB_STALL_OUT), -EPIPE },
		/* The USB core's refusal: no device */
		{ 0, -ENODEV },
	};
	struct obmf_usb *u = obmf_usb_test_tx(test);
	struct obmf_usb_tx tx = { .u = u };
	struct urb *urb = obmf_usb_test_tx_urb(test, &tx);
	int i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		u->flags = cases[i].flags;
		KUNIT_EXPECT_EQ_MSG(test, obmf_usb_tx_submit(u, urb),
				    cases[i].ret, "flags %#lx", cases[i].flags);
		KUNIT_EXPECT_TRUE_MSG(test, usb_anchor_empty(&u->tx_anchor),
				      "flags %#lx", cases[i].flags);
		KUNIT_EXPECT_EQ(test, u->tx_count, 0);
	}
	KUNIT_EXPECT_EQ(test, obmf_usb_test_tx_errors(u), 0);

	u->flags = 0;
	KUNIT_EXPECT_EQ(test, obmf_usb_tx_refused(u, -ENOMEM), -ENOMEM);
	KUNIT_EXPECT_EQ(test, obmf_usb_tx_refused(u, -EMSGSIZE), -EIO);
	KUNIT_EXPECT_EQ(test, obmf_usb_test_tx_errors(u), 2);
	/* A poisoned anchor: the error of the path that poisoned it */
	KUNIT_EXPECT_EQ(test, obmf_usb_tx_refused(u, -EPERM), -EPIPE);
	KUNIT_EXPECT_EQ(test, obmf_usb_tx_refused(u, -ENODEV), -ENODEV);
	set_bit(OBMF_USB_STOPPED, &u->flags);
	KUNIT_EXPECT_EQ(test, obmf_usb_tx_refused(u, -EPERM), -ENODEV);
	KUNIT_EXPECT_EQ(test, obmf_usb_test_tx_errors(u), 2);
}

/*
 * A host controller that stopped is refused as a gone device, -ENODEV,
 * nothing counted, whatever the device's state; an endpoint disabled is
 * that only under a device the USB core has marked gone, and under a
 * device still attached a transfer error, -EIO, counted.
 */
static void obmf_usb_test_tx_refused_gone(struct kunit *test)
{
	static const struct {
		int refusal;
		enum usb_device_state state;
		int ret;
		long errors;
	} cases[] = {
		{ -ENOENT, USB_STATE_NOTATTACHED, -ENODEV, 0 },
		{ -ENOENT, USB_STATE_CONFIGURED, -EIO, 1 },
		{ -ESHUTDOWN, USB_STATE_NOTATTACHED, -ENODEV, 1 },
		{ -ESHUTDOWN, USB_STATE_CONFIGURED, -ENODEV, 1 },
	};
	struct obmf_usb *u = obmf_usb_test_tx(test);
	int i;

	u->udev = kunit_kzalloc(test, sizeof(*u->udev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, u->udev);
	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		u->udev->state = cases[i].state;
		KUNIT_EXPECT_EQ_MSG(test,
				    obmf_usb_tx_refused(u, cases[i].refusal),
				    cases[i].ret, "case %d", i);
		KUNIT_EXPECT_EQ_MSG(test, obmf_usb_test_tx_errors(u),
				    cases[i].errors, "case %d", i);
	}
}

/*
 * The completion marks an OUT halt before it wakes the sender, so that
 * no later send reaches the endpoint; a transfer that succeeded marks
 * nothing. A transfer another path cancelled is -EPIPE, or -ENODEV once
 * the stop has begun. One the USB core ended as the device went
 * (-ESHUTDOWN) stays -ESHUTDOWN; one unlinked or failing for a gone
 * device is -ENODEV; none is counted.
 */
static void obmf_usb_test_tx_complete(struct kunit *test)
{
	struct obmf_usb *u = obmf_usb_test_tx(test);
	struct obmf_usb_tx tx = { .u = u };
	struct urb *urb = obmf_usb_test_tx_urb(test, &tx);

	urb->status = 0;
	obmf_usb_tx_complete(urb);
	KUNIT_EXPECT_TRUE(test, completion_done(&tx.done));
	KUNIT_EXPECT_FALSE(test, test_bit(OBMF_USB_STALL_OUT, &u->flags));

	reinit_completion(&tx.done);
	urb->status = -EPIPE;
	obmf_usb_tx_complete(urb);
	KUNIT_EXPECT_TRUE(test, completion_done(&tx.done));
	KUNIT_EXPECT_TRUE(test, test_bit(OBMF_USB_STALL_OUT, &u->flags));

	KUNIT_EXPECT_EQ(test, obmf_usb_tx_cancelled(u), -EPIPE);
	set_bit(OBMF_USB_STOPPED, &u->flags);
	KUNIT_EXPECT_EQ(test, obmf_usb_tx_cancelled(u), -ENODEV);

	urb->status = -ESHUTDOWN;
	KUNIT_EXPECT_EQ(test, obmf_usb_tx_status(u, urb, 1), -ESHUTDOWN);
	urb->status = -ECONNRESET;
	KUNIT_EXPECT_EQ(test, obmf_usb_tx_status(u, urb, 1), -ENODEV);
	urb->status = -ENODEV;
	KUNIT_EXPECT_EQ(test, obmf_usb_tx_status(u, urb, 1), -ENODEV);
	KUNIT_EXPECT_EQ(test, obmf_usb_test_tx_errors(u), 0);
}

/*
 * A bulk IN transfer longer than its buffer, which holds the read size
 * the device declares, is logged at warn and counted as an overflow and
 * as a transfer error, which counts towards failing the device; the
 * buffer is idle until the retry
 */
static void obmf_usb_test_rx_overflow(struct kunit *test)
{
	struct obmf_usb *u = obmf_usb_test_tx(test);
	struct obmf_usb_test_lines lines = {
		.text = "bulk in overflow: more than 4104 bytes",
	};
	struct obmf_core *core = u->tp.core;
	struct urb *urb;
	long n;
	int ret;

	if (!IS_ENABLED(CONFIG_PRINTK) || !IS_ENABLED(CONFIG_TRACEPOINTS))
		kunit_skip(test, "needs CONFIG_PRINTK and CONFIG_TRACEPOINTS");
	urb = usb_alloc_urb(0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, urb);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, obmf_usb_test_free_urb,
						  urb),
			0);
	usb_fill_bulk_urb(urb, NULL, 0, NULL, OBMF_MAX_MSG + OBMF_HDR_LEN,
			  obmf_usb_rx_complete, u);
	u->rx_urb[0] = urb;
	urb->status = -EOVERFLOW;
	atomic_set(&lines.n, 0);
	ret = register_trace_console(obmf_usb_test_line, &lines);
	KUNIT_ASSERT_EQ(test, ret, 0);
	obmf_usb_rx_complete(urb);
	unregister_trace_console(obmf_usb_test_line, &lines);
	tracepoint_synchronize_unregister();
	cancel_delayed_work_sync(&u->recover);

	KUNIT_EXPECT_EQ(test, atomic_read(&lines.n), 1);
	n = atomic_long_read(&core->events[OBMF_EV_IN_OVERFLOW]);
	KUNIT_EXPECT_EQ(test, n, 1);
	n = atomic_long_read(&core->cnt[OBMF_IF_RX_URB_ERRORS]);
	KUNIT_EXPECT_EQ(test, n, 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&u->errors), 1);
	KUNIT_EXPECT_TRUE(test, test_bit(0, &u->rx_idle));
}

static atomic_t obmf_usb_test_fail_runs;

static void obmf_usb_test_fail_fn(struct work_struct *work)
{
	atomic_inc(&obmf_usb_test_fail_runs);
}

static atomic_t obmf_usb_test_state_runs;

/* Stands in for the core's obmf/state work: this core has no channel 0 */
static void obmf_usb_test_state_fn(struct work_struct *work)
{
	atomic_inc(&obmf_usb_test_state_runs);
}

/*
 * A bulk IN halt that the device never lets go of: each stall marks the
 * halt and schedules its clear, until the tenth in a row fails the core
 * once. The transport is then left with no bulk IN queued and no clear
 * scheduled, so nothing waits on the halted endpoint; a later stall
 * changes neither.
 */
static void obmf_usb_test_rx_stall(struct kunit *test)
{
	struct obmf_usb *u = obmf_usb_test_tx(test);
	struct obmf_core *core = u->tp.core;
	bool pending, failed;
	struct urb *urb;
	long stalls;
	int i;

	urb = usb_alloc_urb(0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, urb);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, obmf_usb_test_free_urb,
						  urb),
			0);
	usb_fill_bulk_urb(urb, NULL, 0, NULL, 0, obmf_usb_rx_complete, u);
	u->rx_urb[0] = urb;
	init_waitqueue_head(&core->state_wq);
	core->wq = system_dfl_wq;
	INIT_WORK(&core->fail_work, obmf_usb_test_fail_fn);
	INIT_WORK(&core->state_work, obmf_usb_test_state_fn);
	core->state = OBMF_LIVE;
	atomic_set(&obmf_usb_test_fail_runs, 0);
	atomic_set(&obmf_usb_test_state_runs, 0);

	for (i = 1; i <= OBMF_USB_MAX_ERRORS + 1; i++) {
		urb->status = -EPIPE;
		obmf_usb_rx_complete(urb);
		pending = delayed_work_pending(&u->recover);
		cancel_delayed_work_sync(&u->recover);
		stalls = atomic_long_read(&core->cnt[OBMF_IF_STALLS]);
		failed = test_bit(OBMF_USB_FAILED, &u->flags);
		KUNIT_EXPECT_TRUE_MSG(test,
				      test_bit(OBMF_USB_STALL_IN, &u->flags),
				      "stall %d", i);
		KUNIT_EXPECT_TRUE_MSG(test, test_bit(0, &u->rx_idle),
				      "stall %d", i);
		KUNIT_EXPECT_EQ_MSG(test, stalls, i, "stall %d", i);
		if (i < OBMF_USB_MAX_ERRORS) {
			KUNIT_EXPECT_TRUE_MSG(test, pending, "stall %d", i);
			KUNIT_EXPECT_FALSE_MSG(test, failed, "stall %d", i);
			KUNIT_EXPECT_EQ_MSG(test, READ_ONCE(core->state),
					    OBMF_LIVE, "stall %d", i);
			continue;
		}
		KUNIT_EXPECT_FALSE_MSG(test, pending, "stall %d", i);
		KUNIT_EXPECT_TRUE_MSG(test, failed, "stall %d", i);
		KUNIT_EXPECT_EQ_MSG(test, READ_ONCE(core->state), OBMF_FAILED,
				    "stall %d", i);
	}
	flush_work(&core->fail_work);
	flush_work(&core->state_work);
	KUNIT_EXPECT_EQ(test, atomic_read(&obmf_usb_test_fail_runs), 1);
	/* From the completion, the failure is signalled once */
	KUNIT_EXPECT_EQ(test, atomic_read(&obmf_usb_test_state_runs), 1);
	KUNIT_EXPECT_EQ(test,
			atomic_long_read(&core->cnt[OBMF_IF_FATAL_ERRORS]), 1);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&core->events[OBMF_EV_FATAL]),
			1);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&core->events[OBMF_EV_IN_STALL]),
			OBMF_USB_MAX_ERRORS + 1);
}

/* The retry work's submissions, as the USB core takes them */
struct obmf_usb_test_rx_hold {
	/* stop reading at this submission point, before the core; 0: never */
	unsigned int stop;
	unsigned int points;
	unsigned int submits;
};

/*
 * The USB core refuses a transfer while its reject count is raised
 * (usb_hcd_link_urb_to_ep()); these transfers have no device, so the
 * refusal is modelled here
 */
static int obmf_usb_test_rx_urb_submit(struct obmf_usb *u, int i, gfp_t gfp)
{
	struct obmf_usb_test_rx_hold *h = kunit_get_current_test()->priv;

	if (++h->points == h->stop)
		obmf_usb_stop_rx(&u->tp);
	if (atomic_read(&u->rx_urb[i]->reject))
		return -EPERM;
	h->submits++;
	return 0;
}

/* Bulk IN transfers with no device, as obmf_usb_probe() fills them */
static void obmf_usb_test_rx_urbs(struct kunit *test, struct obmf_usb *u)
{
	struct urb *urb;
	int i, ret;

	for (i = 0; i < OBMF_USB_RX_URBS; i++) {
		urb = usb_alloc_urb(0, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, urb);
		ret = kunit_add_action_or_reset(test, obmf_usb_test_free_urb,
						urb);
		KUNIT_ASSERT_EQ(test, ret, 0);
		usb_fill_bulk_urb(urb, NULL, 0, NULL, 0, obmf_usb_rx_complete,
				  u);
		u->rx_urb[i] = urb;
		set_bit(i, &u->rx_idle);
	}
}

/*
 * The retry work past its check of the stop, before its submission of
 * one transfer, while the stop of reading runs, for each transfer: that
 * transfer and those after it are left idle, neither counted as an error
 * nor retried, and a later run submits nothing. The same work first
 * submits both idle transfers.
 */
static void obmf_usb_test_rx_stop_retry(struct kunit *test)
{
	const unsigned long all = GENMASK(OBMF_USB_RX_URBS - 1, 0);
	struct obmf_usb_test_rx_hold h;
	struct obmf_core *core;
	struct obmf_usb *u;
	long errors;
	int k;

	test->priv = &h;
	kunit_activate_static_stub(test, obmf_usb_rx_urb_submit,
				   obmf_usb_test_rx_urb_submit);
	for (k = 0; k < OBMF_USB_RX_URBS; k++) {
		u = obmf_usb_test_tx(test);
		core = u->tp.core;
		obmf_usb_test_rx_urbs(test, u);
		h = (struct obmf_usb_test_rx_hold){};

		u->rx_idle = all;
		obmf_usb_recover(&u->recover.work);
		KUNIT_EXPECT_EQ_MSG(test, h.points, OBMF_USB_RX_URBS, "at %d",
				    k);
		KUNIT_EXPECT_EQ_MSG(test, h.submits, OBMF_USB_RX_URBS, "at %d",
				    k);
		KUNIT_EXPECT_EQ_MSG(test, u->rx_idle, 0, "at %d", k);

		u->rx_idle = all;
		h.stop = OBMF_USB_RX_URBS + k + 1;
		obmf_usb_recover(&u->recover.work);
		KUNIT_EXPECT_TRUE_MSG(test,
				      test_bit(OBMF_USB_RX_STOPPED, &u->flags),
				      "at %d", k);
		KUNIT_EXPECT_EQ_MSG(test, h.points, h.stop, "at %d", k);
		KUNIT_EXPECT_EQ_MSG(test, h.submits, OBMF_USB_RX_URBS + k,
				    "at %d", k);
		KUNIT_EXPECT_EQ_MSG(test, u->rx_idle, all & ~(BIT(k) - 1),
				    "at %d", k);
		errors = atomic_long_read(&core->cnt[OBMF_IF_RX_URB_ERRORS]);
		KUNIT_EXPECT_EQ_MSG(test, errors, 0, "at %d", k);
		KUNIT_EXPECT_FALSE_MSG(test, delayed_work_pending(&u->recover),
				       "at %d", k);

		/* A later run stops at the flag, before any submission */
		u->rx_idle = all;
		obmf_usb_recover(&u->recover.work);
		KUNIT_EXPECT_EQ_MSG(test, h.points, h.stop, "at %d", k);
		KUNIT_EXPECT_EQ_MSG(test, h.submits, OBMF_USB_RX_URBS + k,
				    "at %d", k);
		cancel_delayed_work_sync(&u->recover);
	}
	kunit_deactivate_static_stub(test, obmf_usb_rx_urb_submit);
}

struct obmf_usb_test_quiesce {
	struct work_struct work;
	struct obmf_usb *u;
	struct completion done;
};

static void obmf_usb_test_quiesce_fn(struct work_struct *work)
{
	struct obmf_usb_test_quiesce *q =
		container_of(work, struct obmf_usb_test_quiesce, work);

	obmf_usb_quiesce(&q->u->tp);
	complete(&q->done);
}

/*
 * The quiesce refuses new sends at once and returns only when the send
 * in flight has returned. Only expectations between the queueing and the
 * flush: the work must not outlive the case.
 */
static void obmf_usb_test_tx_quiesce(struct kunit *test)
{
	struct obmf_usb *u = obmf_usb_test_tx(test);
	struct obmf_usb_test_quiesce q = { .u = u };
	unsigned long left;
	bool idle;
	int set;

	u->tx_count = 1;
	init_completion(&q.done);
	INIT_WORK_ONSTACK(&q.work, obmf_usb_test_quiesce_fn);
	queue_work(system_dfl_wq, &q.work);
	KUNIT_EXPECT_EQ(test,
			read_poll_timeout(test_bit, set, set, 1000, 1000000,
					  false, OBMF_USB_QUIESCED, &u->flags),
			0);
	left = wait_for_completion_timeout(&q.done, msecs_to_jiffies(50));
	KUNIT_EXPECT_EQ(test, left, 0);

	/* The send returns, as obmf_usb_send() does */
	scoped_guard(spinlock, &u->send_lock)
		idle = !--u->tx_count;
	if (idle)
		wake_up(&u->tx_idle);
	left = wait_for_completion_timeout(&q.done, msecs_to_jiffies(1000));
	KUNIT_EXPECT_NE(test, left, 0);
	flush_work(&q.work);
	destroy_work_on_stack(&q.work);
}

/*
 * The stop marks the transport stopped, disables the recovery work and
 * poisons the anchor, so that a transfer submitted before it is
 * cancelled and none is submitted after it.
 */
static void obmf_usb_test_tx_stop(struct kunit *test)
{
	struct obmf_usb *u = obmf_usb_test_tx(test);

	obmf_usb_stop(&u->tp);
	KUNIT_EXPECT_TRUE(test, test_bit(OBMF_USB_STOPPED, &u->flags));
	KUNIT_EXPECT_TRUE(test, u->tx_anchor.poisoned);
	mod_delayed_work(system_dfl_wq, &u->recover, msecs_to_jiffies(60000));
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&u->recover));
	cancel_delayed_work_sync(&u->recover);
}

/* The bit of obmf_usb_test_io.live for the interrupt IN transfer */
#define OBMF_USB_TEST_INT OBMF_USB_RX_URBS

/* What the stand-in USB core did with the transport's transfers */
struct obmf_usb_test_io {
	unsigned int rx_submits;
	unsigned int int_submits;
	unsigned int rx_clears;
	int rx_clear_ret;
	/* what a bulk IN submission the core would take returns */
	int rx_ret;
	unsigned int clears;
	int clear_ret;
	/* what an interrupt IN submission the core would take returns */
	int int_ret;
	/* transfers queued: bit per bulk IN, OBMF_USB_TEST_INT */
	unsigned long live;
	/* submissions refused because the transfer was queued */
	unsigned int busy;
	/* transfers in their submission, at its point */
	unsigned long held;
	/* transfers a kill met in their submission, which then fails */
	unsigned long rejected;
	/* submissions refused for a kill that met them */
	unsigned int refused;
	unsigned int rx_kills;
	unsigned int int_kills;
	/* transfers a kill finds completed good, bulk IN ones with no data */
	unsigned long kill_good;
	/* what a killed interrupt IN transfer in @kill_good had received */
	const u8 *kill_msg;
	size_t kill_len;
	/* bulk IN transfers that stall at the retry work's point */
	unsigned long stall;
	/* the retry work runs within this submission point; 0: never */
	unsigned int work_at;
	unsigned int points;
};

/*
 * A submission point: the retry work may run here, as if from its queue,
 * after the stalls that queued it
 */
static void obmf_usb_test_io_point(struct obmf_usb *u)
{
	struct obmf_usb_test_io *io = kunit_get_current_test()->priv;
	struct urb *urb;
	int i;

	if (++io->points != io->work_at)
		return;
	for (i = 0; i < OBMF_USB_RX_URBS; i++) {
		if (!test_bit(i, &io->stall) ||
		    !test_and_clear_bit(i, &io->live))
			continue;
		urb = u->rx_urb[i];
		urb->status = -EPIPE;
		urb->actual_length = 0;
		urb->complete(urb);
	}
	/* The run queued is the one that runs here */
	cancel_delayed_work(&u->recover);
	obmf_usb_recover(&u->recover.work);
}

/*
 * The USB core refuses a poisoned transfer, one a kill met in its
 * submission (usb_hcd_link_urb_to_ep(), drivers/usb/core/hcd.c:1133-1136
 * @ v7.3), and one that is queued (usb_submit_urb(), urb.c:378-381)
 */
static int obmf_usb_test_io_rx(struct obmf_usb *u, int i, gfp_t gfp)
{
	struct obmf_usb_test_io *io = kunit_get_current_test()->priv;

	set_bit(i, &io->held);
	obmf_usb_test_io_point(u);
	clear_bit(i, &io->held);
	if (test_and_clear_bit(i, &io->rejected)) {
		io->refused++;
		return -EPERM;
	}
	if (atomic_read(&u->rx_urb[i]->reject))
		return -EPERM;
	if (test_bit(i, &io->live)) {
		io->busy++;
		return -EBUSY;
	}
	if (io->rx_ret)
		return io->rx_ret;
	io->rx_submits++;
	set_bit(i, &io->live);
	return 0;
}

/*
 * usb_kill_urb(): a queued transfer completes with -ENOENT, or with what
 * it had already received, before the kill returns; a submission in
 * progress fails, as the kill waits for it with the transfer's reject
 * count raised (urb.c:708-718 @ v7.3)
 */
static void obmf_usb_test_io_kill(struct obmf_usb *u, struct urb *urb)
{
	struct obmf_usb_test_io *io = kunit_get_current_test()->priv;
	bool is_int = urb == u->int_urb;
	int bit = is_int ? OBMF_USB_TEST_INT : obmf_usb_rx_index(u, urb);

	if (is_int)
		io->int_kills++;
	else
		io->rx_kills++;
	if (test_bit(bit, &io->held))
		set_bit(bit, &io->rejected);
	if (!test_and_clear_bit(bit, &io->live))
		return;
	urb->status = test_bit(bit, &io->kill_good) ? 0 : -ENOENT;
	urb->actual_length = 0;
	if (is_int && !urb->status && io->kill_msg) {
		memcpy(urb->transfer_buffer, io->kill_msg, io->kill_len);
		urb->actual_length = io->kill_len;
	}
	urb->complete(urb);
}

static int obmf_usb_test_io_rx_clear(struct obmf_usb *u)
{
	struct obmf_usb_test_io *io = kunit_get_current_test()->priv;

	io->rx_clears++;
	return io->rx_clear_ret;
}

/*
 * A transport with both bulk IN transfers, idle, its USB core stubbed:
 * submissions, cancels and clears of a halt are counted in @io, and a
 * transfer whose reject count is raised is refused
 */
static struct obmf_usb *obmf_usb_test_rx_io(struct kunit *test,
					    struct obmf_usb_test_io *io)
{
	struct obmf_usb *u = obmf_usb_test_tx(test);
	struct obmf_core *core = u->tp.core;

	*io = (struct obmf_usb_test_io){};
	test->priv = io;
	core->tp = &u->tp;
	core->dev = &u->intf->dev;
	init_waitqueue_head(&core->state_wq);
	core->wq = system_dfl_wq;
	INIT_WORK(&core->fail_work, obmf_usb_test_fail_fn);
	INIT_WORK(&core->state_work, obmf_usb_test_state_fn);
	core->state = OBMF_LIVE;
	atomic_set(&obmf_usb_test_fail_runs, 0);
	atomic_set(&obmf_usb_test_state_runs, 0);
	obmf_usb_test_rx_urbs(test, u);
	kunit_activate_static_stub(test, obmf_usb_rx_urb_submit,
				   obmf_usb_test_io_rx);
	kunit_activate_static_stub(test, obmf_usb_kill, obmf_usb_test_io_kill);
	kunit_activate_static_stub(test, obmf_usb_rx_clear_halt,
				   obmf_usb_test_io_rx_clear);
	return u;
}

KUNIT_DEFINE_ACTION_WRAPPER(obmf_usb_test_free, obmf_usb_free,
			    struct obmf_usb *);

/*
 * The bulk IN transfers obmf_usb_probe() allocates are idle, so the start
 * at bind submits both
 */
static void obmf_usb_test_rx_alloc(struct kunit *test)
{
	struct obmf_usb_test_io io = {};
	struct usb_device *udev;
	struct obmf_usb *u;
	int ret;

	udev = kunit_kzalloc(test, sizeof(*udev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, udev);
	u = kzalloc_obj(*u, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, u);
	ret = kunit_add_action_or_reset(test, obmf_usb_test_free, u);
	KUNIT_ASSERT_EQ(test, ret, 0);
	u->udev = udev;
	u->rx_len = 64;
	test->priv = &io;
	kunit_activate_static_stub(test, obmf_usb_rx_urb_submit,
				   obmf_usb_test_io_rx);
	KUNIT_ASSERT_EQ(test, obmf_usb_alloc_urbs(u, NULL, 0), 0);
	KUNIT_EXPECT_EQ(test, obmf_usb_start(&u->tp), 0);
	KUNIT_EXPECT_EQ(test, io.rx_submits, OBMF_USB_RX_URBS);
	KUNIT_EXPECT_EQ(test, io.live, GENMASK(OBMF_USB_RX_URBS - 1, 0));
	KUNIT_EXPECT_EQ(test, u->rx_idle, 0);
}

/*
 * Whichever path clears a bulk IN transfer's idle bit submits it. The
 * retry work, run while a resume's start is held in its first submission
 * (as a bulk IN error during the start queues it), takes the transfer
 * still idle; the start leaves it to the work and succeeds, and no
 * transfer is submitted twice.
 */
static void obmf_usb_test_rx_own(struct kunit *test)
{
	struct obmf_usb_test_io io;
	struct obmf_usb *u = obmf_usb_test_rx_io(test, &io);

	KUNIT_ASSERT_EQ(test, obmf_usb_start(&u->tp), 0);
	obmf_usb_quiesce(&u->tp);
	KUNIT_EXPECT_EQ(test, io.live, 0);
	KUNIT_EXPECT_EQ(test, u->rx_idle, GENMASK(OBMF_USB_RX_URBS - 1, 0));

	io.points = 0;
	io.work_at = 1;
	KUNIT_EXPECT_EQ(test, obmf_usb_resume_rx(&u->tp), 0);
	KUNIT_EXPECT_EQ(test, io.points, OBMF_USB_RX_URBS);
	KUNIT_EXPECT_EQ(test, io.rx_submits, 2 * OBMF_USB_RX_URBS);
	KUNIT_EXPECT_EQ(test, io.busy, 0);
	KUNIT_EXPECT_EQ(test, u->rx_idle, 0);
	cancel_delayed_work_sync(&u->recover);
}

/*
 * A bulk IN transfer that completed good while the quiesce cancelled it:
 * what it received is delivered, it is not queued again, and it is idle,
 * so the resume submits it with the other one
 */
static void obmf_usb_test_rx_quiesce(struct kunit *test)
{
	struct obmf_usb_test_io io;
	struct obmf_usb *u = obmf_usb_test_rx_io(test, &io);
	long n;

	KUNIT_ASSERT_EQ(test, obmf_usb_start(&u->tp), 0);
	io.kill_good = BIT(0);
	obmf_usb_quiesce(&u->tp);
	KUNIT_EXPECT_EQ(test, io.rx_kills, OBMF_USB_RX_URBS);
	KUNIT_EXPECT_EQ(test, io.live, 0);
	KUNIT_EXPECT_EQ(test, io.rx_submits, OBMF_USB_RX_URBS);
	/* No data: the core counts a message too short */
	n = atomic_long_read(&u->tp.core->cnt[OBMF_IF_RX_MALFORMED]);
	KUNIT_EXPECT_EQ(test, n, 1);
	KUNIT_EXPECT_EQ(test, u->rx_idle, GENMASK(OBMF_USB_RX_URBS - 1, 0));

	KUNIT_EXPECT_EQ(test, obmf_usb_resume_rx(&u->tp), 0);
	KUNIT_EXPECT_EQ(test, io.rx_submits, 2 * OBMF_USB_RX_URBS);
	KUNIT_EXPECT_EQ(test, io.busy, 0);
	KUNIT_EXPECT_EQ(test, u->rx_idle, 0);
	cancel_delayed_work_sync(&u->recover);
}

static atomic_t obmf_usb_test_retry_runs;

/* The retry work as its queue runs it, counted only */
static void obmf_usb_test_retry_fn(struct work_struct *work)
{
	atomic_inc(&obmf_usb_test_retry_runs);
}

/*
 * obmf_usb_test_rx_io() with a USB device and the retry work's queued
 * runs counted: the stand-in core runs the work at its points
 */
static struct obmf_usb *obmf_usb_test_rx_halt_io(struct kunit *test,
						 struct obmf_usb_test_io *io)
{
	struct obmf_usb *u = obmf_usb_test_rx_io(test, io);

	u->udev = kunit_kzalloc(test, sizeof(*u->udev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, u->udev);
	INIT_DELAYED_WORK(&u->recover, obmf_usb_test_retry_fn);
	atomic_set(&obmf_usb_test_retry_runs, 0);
	return u;
}

/*
 * The first bulk IN transfer stalls, and the retry work runs while the
 * start is held in its submission of the second: the work's kill for
 * the halt clear makes that submission fail with -EPERM. The start
 * hands the transfer back to the work, queues it and succeeds, at bind
 * and at resume, and the work's next run submits it. After a failed
 * clear the work's own retry, 250 ms later, is left as it is. Once the
 * work has failed the transport, the start returns the -EPERM; any other
 * refusal fails it, with nothing queued.
 */
static void obmf_usb_test_rx_halt(struct kunit *test)
{
	const unsigned long all = GENMASK(OBMF_USB_RX_URBS - 1, 0);
	unsigned int submits, kills;
	struct obmf_usb_test_io io;
	struct obmf_usb *u;
	const char *at;
	int k, ret;

	for (k = 0; k < 2; k++) {
		at = k ? "resume" : "bind";
		u = obmf_usb_test_rx_halt_io(test, &io);
		if (k) {
			KUNIT_ASSERT_EQ(test, obmf_usb_start(&u->tp), 0);
			obmf_usb_quiesce(&u->tp);
		}
		submits = io.rx_submits;
		kills = io.rx_kills;
		io.points = 0;
		io.stall = BIT(0);
		io.work_at = 2;
		ret = k ? obmf_usb_resume_rx(&u->tp) : obmf_usb_start(&u->tp);
		KUNIT_EXPECT_EQ_MSG(test, ret, 0, "%s", at);
		KUNIT_EXPECT_EQ_MSG(test, io.rx_kills, kills + OBMF_USB_RX_URBS,
				    "%s", at);
		KUNIT_EXPECT_EQ_MSG(test, io.rx_clears, 1, "%s", at);
		KUNIT_EXPECT_EQ_MSG(test, io.refused, 1, "%s", at);
		KUNIT_EXPECT_EQ_MSG(test, io.rx_submits, submits + 2, "%s", at);
		KUNIT_EXPECT_EQ_MSG(test, io.live, BIT(0), "%s", at);
		KUNIT_EXPECT_EQ_MSG(test, u->rx_idle, BIT(1), "%s", at);
		flush_delayed_work(&u->recover);
		ret = atomic_read(&obmf_usb_test_retry_runs);
		KUNIT_EXPECT_EQ_MSG(test, ret, 1, "%s", at);

		/* That run, on this thread */
		obmf_usb_recover(&u->recover.work);
		KUNIT_EXPECT_EQ_MSG(test, io.rx_submits, submits + 3, "%s", at);
		KUNIT_EXPECT_EQ_MSG(test, io.live, all, "%s", at);
		KUNIT_EXPECT_EQ_MSG(test, u->rx_idle, 0, "%s", at);
		KUNIT_EXPECT_EQ_MSG(test, io.busy, 0, "%s", at);
		cancel_delayed_work_sync(&u->recover);
	}

	/* A failed clear keeps its later retry, which takes the transfer */
	u = obmf_usb_test_rx_halt_io(test, &io);
	io.rx_clear_ret = -EPROTO;
	io.stall = BIT(0);
	io.work_at = 2;
	KUNIT_EXPECT_EQ(test, obmf_usb_start(&u->tp), 0);
	KUNIT_EXPECT_EQ(test, io.refused, 1);
	KUNIT_EXPECT_EQ(test, u->rx_idle, all);
	KUNIT_EXPECT_TRUE(test, test_bit(OBMF_USB_STALL_IN, &u->flags));
	KUNIT_EXPECT_TRUE(test, timer_pending(&u->recover.timer));
	cancel_delayed_work_sync(&u->recover);

	/* The clear fails the transport: the tenth bulk IN error in a row */
	u = obmf_usb_test_rx_halt_io(test, &io);
	atomic_set(&u->errors, OBMF_USB_MAX_ERRORS - 2);
	io.rx_clear_ret = -EPROTO;
	io.stall = BIT(0);
	io.work_at = 2;
	KUNIT_EXPECT_EQ(test, obmf_usb_start(&u->tp), -EPERM);
	KUNIT_EXPECT_TRUE(test, test_bit(OBMF_USB_FAILED, &u->flags));
	KUNIT_EXPECT_EQ(test, io.refused, 1);
	KUNIT_EXPECT_EQ(test, u->rx_idle, all);
	flush_delayed_work(&u->recover);
	KUNIT_EXPECT_EQ(test, atomic_read(&obmf_usb_test_retry_runs), 0);
	flush_work(&u->tp.core->fail_work);
	flush_work(&u->tp.core->state_work);
	KUNIT_EXPECT_EQ(test, READ_ONCE(u->tp.core->state), OBMF_FAILED);

	u = obmf_usb_test_rx_halt_io(test, &io);
	io.rx_ret = -ENOMEM;
	KUNIT_EXPECT_EQ(test, obmf_usb_start(&u->tp), -ENOMEM);
	KUNIT_EXPECT_EQ(test, u->rx_idle, all);
	KUNIT_EXPECT_EQ(test, io.rx_submits, 0);
	flush_delayed_work(&u->recover);
	KUNIT_EXPECT_EQ(test, atomic_read(&obmf_usb_test_retry_runs), 0);
}

/* An OBMF-ICP interface: bulk IN 1, bulk OUT 2, interrupt IN 3 */
struct obmf_usb_test_intf3 {
	struct usb_interface *intf;
	struct usb_device *udev;
	struct usb_host_endpoint *ep;
	struct obmf_usb_func_desc *d;
};

static void obmf_usb_test_intf3(struct kunit *test,
				struct obmf_usb_test_intf3 *t)
{
	t->intf = obmf_usb_test_intf(test);
	t->udev = kunit_kzalloc(test, sizeof(*t->udev), GFP_KERNEL);
	t->ep = kunit_kcalloc(test, 3, sizeof(*t->ep), GFP_KERNEL);
	t->d = kunit_kzalloc(test, sizeof(*t->d), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t->udev);
	KUNIT_ASSERT_NOT_NULL(test, t->ep);
	KUNIT_ASSERT_NOT_NULL(test, t->d);
	t->udev->speed = USB_SPEED_HIGH;
	t->intf->dev.parent = &t->udev->dev;
	t->ep[0].desc.bEndpointAddress = USB_DIR_IN | 1;
	t->ep[0].desc.bmAttributes = USB_ENDPOINT_XFER_BULK;
	t->ep[0].desc.wMaxPacketSize = cpu_to_le16(512);
	t->ep[1].desc.bEndpointAddress = USB_DIR_OUT | 2;
	t->ep[1].desc.bmAttributes = USB_ENDPOINT_XFER_BULK;
	t->ep[1].desc.wMaxPacketSize = cpu_to_le16(512);
	t->ep[2].desc.bEndpointAddress = USB_DIR_IN | 3;
	t->ep[2].desc.bmAttributes = USB_ENDPOINT_XFER_INT;
	t->ep[2].desc.wMaxPacketSize = cpu_to_le16(64);
	t->ep[2].desc.bInterval = 4;
	t->intf->cur_altsetting->endpoint = t->ep;
	t->intf->cur_altsetting->desc.bNumEndpoints = 3;
	t->d->length = sizeof(*t->d);
	t->d->descriptor_type = USB_DT_CS_INTERFACE;
	t->d->descriptor_subtype = OBMF_USB_FUNCTIONAL;
	t->d->max_wr_transfer_size = cpu_to_le16(512);
	t->d->max_rd_transfer_size = cpu_to_le16(512);
	t->d->bcd_obmf_version = cpu_to_le16(0x0100);
	t->intf->cur_altsetting->extra = (u8 *)t->d;
	t->intf->cur_altsetting->extralen = sizeof(*t->d);
}

/*
 * OBMF-ICP over USB 1.0, 5.2: the interrupt IN endpoint is read when
 * wMaxRdInterruptSize is non-zero and fits what the endpoint moves per
 * service interval: a high-bandwidth or SuperSpeed endpoint fits more
 * than one packet. A size of 0 with the endpoint, a size that does not
 * fit, and a size without the endpoint are one warning each, the
 * endpoint unread; no endpoint and a size of 0 is no line, as is an
 * interface without the functional descriptor (another protocol's).
 */
static void obmf_usb_test_int_endpoint(struct kunit *test)
{
	static const struct {
		enum usb_device_speed speed;
		u16 maxp, per_interval, rd;
		u8 eps;
		bool read;
		const char *line;
	} vecs[] = {
		{ USB_SPEED_HIGH, 64, 0, 64, 3, true, NULL },
		{ USB_SPEED_HIGH, 64, 0, 63, 3, true, NULL },
		{ USB_SPEED_FULL, 64, 0, 16, 3, true, NULL },
		{ USB_SPEED_HIGH, 64, 0, 0, 3, false,
		  "interrupt in endpoint with wMaxRdInterruptSize 0, not read" },
		{ USB_SPEED_HIGH, 64, 0, 65, 3, false,
		  "wMaxRdInterruptSize 65 over the interrupt in endpoint's 64 bytes, not read" },
		{ USB_SPEED_HIGH, 64, 0, 0xffff, 3, false,
		  "wMaxRdInterruptSize 65535 over the interrupt in endpoint's 64 bytes, not read" },
		/* Three packets per microframe */
		{ USB_SPEED_HIGH, 64 | (2 << 11), 0, 192, 3, true, NULL },
		{ USB_SPEED_HIGH, 64 | (2 << 11), 0, 193, 3, false,
		  "wMaxRdInterruptSize 193 over the interrupt in endpoint's 192 bytes, not read" },
		/* As the USB core leaves it: bMaxBurst 2, three packets */
		{ USB_SPEED_SUPER, 1024, 3072, 2048, 3, true, NULL },
		{ USB_SPEED_HIGH, 64, 0, 64, 2, false,
		  "wMaxRdInterruptSize 64 without an interrupt in endpoint" },
		{ USB_SPEED_HIGH, 64, 0, 0, 2, false, NULL },
	};
	static const struct obmf_usb_profile icp = { .func_desc = true };
	static const struct obmf_usb_profile bare = { .max_packet = 512 };
	const struct usb_host_endpoint *ep;
	struct obmf_usb_test_intf3 t;
	struct obmf_usb_test_lines lines;
	size_t len;
	int i, ret;

	if (!IS_ENABLED(CONFIG_PRINTK) || !IS_ENABLED(CONFIG_TRACEPOINTS))
		kunit_skip(test, "needs CONFIG_PRINTK and CONFIG_TRACEPOINTS");
	obmf_usb_test_intf3(test, &t);
	for (i = 0; i < ARRAY_SIZE(vecs); i++) {
		t.udev->speed = vecs[i].speed;
		t.ep[2].desc.wMaxPacketSize = cpu_to_le16(vecs[i].maxp);
		t.ep[2].ss_ep_comp.wBytesPerInterval =
			cpu_to_le16(vecs[i].per_interval);
		t.ep[2].ss_ep_comp.bMaxBurst =
			vecs[i].per_interval ? vecs[i].per_interval / 1024 - 1 :
					       0;
		t.intf->cur_altsetting->desc.bNumEndpoints = vecs[i].eps;
		t.d->max_rd_interrupt_size = cpu_to_le16(vecs[i].rd);
		lines.text = vecs[i].line ? vecs[i].line :
					    "wMaxRdInterruptSize";
		atomic_set(&lines.n, 0);
		len = 0;
		ret = register_trace_console(obmf_usb_test_line, &lines);
		KUNIT_ASSERT_EQ(test, ret, 0);
		ep = obmf_usb_int_in(t.intf, &icp, &len);
		unregister_trace_console(obmf_usb_test_line, &lines);
		tracepoint_synchronize_unregister();
		KUNIT_EXPECT_PTR_EQ_MSG(test, ep,
					vecs[i].read ? &t.ep[2] : NULL,
					"vector %d", i);
		KUNIT_EXPECT_EQ_MSG(test, len, vecs[i].read ? vecs[i].rd : 0,
				    "vector %d", i);
		KUNIT_EXPECT_EQ_MSG(test, atomic_read(&lines.n),
				    vecs[i].line ? 1 : 0, "vector %d", i);
	}

	t.intf->cur_altsetting->desc.bNumEndpoints = 3;
	t.intf->cur_altsetting->extra = NULL;
	t.intf->cur_altsetting->extralen = 0;
	lines.text = "nterrupt";
	atomic_set(&lines.n, 0);
	len = 0;
	ret = register_trace_console(obmf_usb_test_line, &lines);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ep = obmf_usb_int_in(t.intf, &bare, &len);
	unregister_trace_console(obmf_usb_test_line, &lines);
	tracepoint_synchronize_unregister();
	KUNIT_EXPECT_NULL(test, ep);
	KUNIT_EXPECT_EQ(test, atomic_read(&lines.n), 0);
}

/*
 * The transfers obmf_usb_probe() allocates for the interface: two bulk
 * IN and, for the endpoint obmf_usb_int_in() took, one interrupt IN
 * transfer of wMaxRdInterruptSize bytes at the endpoint's interval; none
 * without that endpoint. Each is marked not queued, so the start submits
 * it. Freed with the transport.
 */
static void obmf_usb_test_int_urb(struct kunit *test)
{
	struct obmf_usb_test_intf3 t;
	struct obmf_usb *u;
	struct urb *urb;
	int k;

	obmf_usb_test_intf3(test, &t);
	for (k = 0; k < 2; k++) {
		u = kzalloc_obj(*u, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, u);
		u->udev = t.udev;
		u->rx_len = 64;
		KUNIT_EXPECT_EQ(test,
				obmf_usb_alloc_urbs(u, k ? NULL : &t.ep[2], 48),
				0);
		KUNIT_EXPECT_NOT_NULL(test, u->rx_urb[0]);
		KUNIT_EXPECT_NOT_NULL(test, u->rx_urb[1]);
		KUNIT_EXPECT_EQ(test, u->rx_idle,
				GENMASK(OBMF_USB_RX_URBS - 1, 0));
		urb = u->int_urb;
		if (k) {
			KUNIT_EXPECT_NULL(test, urb);
			KUNIT_EXPECT_FALSE(test, test_bit(OBMF_USB_INT_IDLE,
							  &u->flags));
		} else if (!urb) {
			KUNIT_FAIL(test, "no interrupt IN transfer");
		} else {
			KUNIT_EXPECT_EQ(test, urb->pipe,
					usb_rcvintpipe(t.udev, 3));
			KUNIT_EXPECT_EQ(test, urb->transfer_buffer_length, 48);
			KUNIT_EXPECT_NOT_NULL(test, urb->transfer_buffer);
			KUNIT_EXPECT_TRUE(test, urb->complete ==
							obmf_usb_int_complete);
			KUNIT_EXPECT_PTR_EQ(test, urb->context, u);
			/* High speed: 2^(bInterval - 1) microframes */
			KUNIT_EXPECT_EQ(test, urb->interval, 8);
			KUNIT_EXPECT_TRUE(test, test_bit(OBMF_USB_INT_IDLE,
							 &u->flags));
		}
		obmf_usb_free(u);
	}
}

static int obmf_usb_test_io_int(struct obmf_usb *u, gfp_t gfp)
{
	struct obmf_usb_test_io *io = kunit_get_current_test()->priv;

	set_bit(OBMF_USB_TEST_INT, &io->held);
	obmf_usb_test_io_point(u);
	clear_bit(OBMF_USB_TEST_INT, &io->held);
	if (test_and_clear_bit(OBMF_USB_TEST_INT, &io->rejected)) {
		io->refused++;
		return -EPERM;
	}
	if (atomic_read(&u->int_urb->reject))
		return -EPERM;
	if (test_bit(OBMF_USB_TEST_INT, &io->live)) {
		io->busy++;
		return -EBUSY;
	}
	if (io->int_ret)
		return io->int_ret;
	io->int_submits++;
	set_bit(OBMF_USB_TEST_INT, &io->live);
	return 0;
}

static int obmf_usb_test_io_clear(struct obmf_usb *u)
{
	struct obmf_usb_test_io *io = kunit_get_current_test()->priv;

	io->clears++;
	return io->clear_ret;
}

/* An interrupt IN transfer with no device, as obmf_usb_probe() fills one */
static struct urb *obmf_usb_test_int_urb_of(struct kunit *test,
					    struct obmf_usb *u)
{
	struct urb *urb = usb_alloc_urb(0, GFP_KERNEL);
	void *buf = kunit_kzalloc(test, 64, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, urb);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, obmf_usb_test_free_urb,
						  urb),
			0);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	usb_fill_bulk_urb(urb, NULL, 0, buf, 64, obmf_usb_int_complete, u);
	u->int_urb = urb;
	set_bit(OBMF_USB_INT_IDLE, &u->flags);
	return urb;
}

/*
 * A transport with both bulk IN transfers and an interrupt IN one, its
 * USB core stubbed: submissions and clears are counted in @io, and a
 * transfer whose reject count is raised is refused
 */
static struct obmf_usb *obmf_usb_test_int(struct kunit *test,
					  struct obmf_usb_test_io *io)
{
	struct obmf_usb *u = obmf_usb_test_rx_io(test, io);

	obmf_usb_test_int_urb_of(test, u);
	kunit_activate_static_stub(test, obmf_usb_int_urb_submit,
				   obmf_usb_test_io_int);
	kunit_activate_static_stub(test, obmf_usb_int_clear_halt,
				   obmf_usb_test_io_clear);
	return u;
}

/* The interrupt IN transfer ends with @status and @len bytes of @msg */
static void obmf_usb_test_int_done(struct obmf_usb *u, int status,
				   const void *msg, size_t len)
{
	struct obmf_usb_test_io *io = kunit_get_current_test()->priv;
	struct urb *urb = u->int_urb;

	clear_bit(OBMF_USB_TEST_INT, &io->live);
	if (msg)
		memcpy(urb->transfer_buffer, msg, len);
	urb->actual_length = len;
	urb->status = status;
	obmf_usb_int_complete(urb);
}

/* Bulk IN transfer @i ends with @status, and no data */
static void obmf_usb_test_rx_done(struct obmf_usb *u, int i, int status)
{
	struct obmf_usb_test_io *io = kunit_get_current_test()->priv;
	struct urb *urb = u->rx_urb[i];

	clear_bit(i, &io->live);
	urb->actual_length = 0;
	urb->status = status;
	obmf_usb_rx_complete(urb);
}

static long obmf_usb_test_cnt(struct obmf_usb *u, enum obmf_if_counter c)
{
	return atomic_long_read(&u->tp.core->cnt[c]);
}

static long obmf_usb_test_ev(struct obmf_usb *u, enum obmf_event ev)
{
	return atomic_long_read(&u->tp.core->events[ev]);
}

/* A response from the device on channel 2 */
static const u8 obmf_usb_test_resp[] = { 2, OBMF_HDR_RQRESP, 1, 0, 0x55 };

/*
 * A good transfer goes to the core as a notification and the transfer
 * is queued again at once: a response is dropped and counted, a transfer
 * shorter than the header is malformed. Neither touches the bulk IN
 * error count.
 */
static void obmf_usb_test_int_rx(struct kunit *test)
{
	static const u8 shrt[] = { 2, 0 };
	struct obmf_usb_test_io io;
	struct obmf_usb *u = obmf_usb_test_int(test, &io);

	clear_bit(OBMF_USB_INT_IDLE, &u->flags);
	obmf_usb_test_int_done(u, 0, obmf_usb_test_resp,
			       sizeof(obmf_usb_test_resp));
	KUNIT_EXPECT_EQ(test, obmf_usb_test_ev(u, OBMF_EV_NOTIFY_RESPONSE), 1);
	KUNIT_EXPECT_EQ(test, io.int_submits, 1);
	KUNIT_EXPECT_FALSE(test, test_bit(OBMF_USB_INT_IDLE, &u->flags));

	obmf_usb_test_int_done(u, 0, shrt, sizeof(shrt));
	KUNIT_EXPECT_EQ(test, obmf_usb_test_cnt(u, OBMF_IF_RX_MALFORMED), 1);
	KUNIT_EXPECT_EQ(test, io.int_submits, 2);
	KUNIT_EXPECT_EQ(test, obmf_usb_test_cnt(u, OBMF_IF_RX_URB_ERRORS), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&u->errors), 0);
	KUNIT_EXPECT_EQ(test, io.rx_submits, 0);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&u->recover));
}

/*
 * An interrupt IN halt that the device never lets go of: each stall is
 * counted, marks the halt and schedules its clear, until the tenth in a
 * row fails the core once; the bulk IN count is untouched
 */
static void obmf_usb_test_int_stall(struct kunit *test)
{
	struct obmf_usb_test_io io;
	struct obmf_usb *u = obmf_usb_test_int(test, &io);
	struct obmf_core *core = u->tp.core;
	bool pending, failed;
	int i;

	for (i = 1; i <= OBMF_USB_MAX_ERRORS + 1; i++) {
		clear_bit(OBMF_USB_INT_IDLE, &u->flags);
		obmf_usb_test_int_done(u, -EPIPE, NULL, 0);
		pending = delayed_work_pending(&u->recover);
		cancel_delayed_work_sync(&u->recover);
		failed = test_bit(OBMF_USB_FAILED, &u->flags);
		KUNIT_EXPECT_TRUE_MSG(test,
				      test_bit(OBMF_USB_STALL_INT, &u->flags),
				      "stall %d", i);
		KUNIT_EXPECT_TRUE_MSG(test,
				      test_bit(OBMF_USB_INT_IDLE, &u->flags),
				      "stall %d", i);
		KUNIT_EXPECT_EQ_MSG(test, obmf_usb_test_cnt(u, OBMF_IF_STALLS),
				    i, "stall %d", i);
		KUNIT_EXPECT_EQ_MSG(test, pending, i < OBMF_USB_MAX_ERRORS,
				    "stall %d", i);
		KUNIT_EXPECT_EQ_MSG(test, failed, i >= OBMF_USB_MAX_ERRORS,
				    "stall %d", i);
	}
	flush_work(&core->fail_work);
	flush_work(&core->state_work);
	KUNIT_EXPECT_EQ(test, READ_ONCE(core->state), OBMF_FAILED);
	KUNIT_EXPECT_EQ(test, atomic_read(&obmf_usb_test_fail_runs), 1);
	KUNIT_EXPECT_EQ(test, obmf_usb_test_ev(u, OBMF_EV_IN_STALL),
			OBMF_USB_MAX_ERRORS + 1);
	KUNIT_EXPECT_EQ(test, obmf_usb_test_ev(u, OBMF_EV_FATAL), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&u->errors), 0);
	KUNIT_EXPECT_EQ(test, io.int_submits, 0);
}

/*
 * Interrupt IN errors count in a run: one more than OBMF_USB_INT_QUIET_MS
 * after the last starts a new run, as does a good transfer, so errors
 * spread over hours of an idle endpoint never fail the core. Each is
 * counted and retried; an overflow is also an event.
 */
static void obmf_usb_test_int_quiet(struct kunit *test)
{
	struct obmf_usb_test_io io;
	struct obmf_usb *u = obmf_usb_test_int(test, &io);
	unsigned long quiet = msecs_to_jiffies(OBMF_USB_INT_QUIET_MS);

	obmf_usb_test_int_done(u, -EPROTO, NULL, 0);
	obmf_usb_test_int_done(u, -EOVERFLOW, NULL, 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&u->int_errors), 2);
	KUNIT_EXPECT_EQ(test, obmf_usb_test_ev(u, OBMF_EV_IN_OVERFLOW), 1);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&u->recover));
	KUNIT_EXPECT_FALSE(test, test_bit(OBMF_USB_STALL_INT, &u->flags));

	WRITE_ONCE(u->int_error_at, jiffies - quiet - HZ);
	obmf_usb_test_int_done(u, -EPROTO, NULL, 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&u->int_errors), 1);
	obmf_usb_test_int_done(u, -EILSEQ, NULL, 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&u->int_errors), 2);

	obmf_usb_test_int_done(u, 0, obmf_usb_test_resp,
			       sizeof(obmf_usb_test_resp));
	KUNIT_EXPECT_EQ(test, atomic_read(&u->int_errors), 0);
	KUNIT_EXPECT_EQ(test, obmf_usb_test_cnt(u, OBMF_IF_RX_URB_ERRORS), 4);
	KUNIT_EXPECT_FALSE(test, test_bit(OBMF_USB_FAILED, &u->flags));
	cancel_delayed_work_sync(&u->recover);
}

/*
 * The retry work clears an interrupt IN halt, then queues the transfer
 * again; a failed clear is counted, logged unless the device is gone,
 * kept marked and retried, with nothing queued. An error that is no
 * stall is queued again with no clear. Bulk IN is left as it is.
 */
static void obmf_usb_test_int_recover(struct kunit *test)
{
	struct obmf_usb_test_io io;
	struct obmf_usb *u = obmf_usb_test_int(test, &io);

	/* Both bulk IN transfers queued */
	u->rx_idle = 0;
	obmf_usb_test_int_done(u, -EPIPE, NULL, 0);
	cancel_delayed_work_sync(&u->recover);
	obmf_usb_recover(&u->recover.work);
	KUNIT_EXPECT_EQ(test, io.clears, 1);
	KUNIT_EXPECT_EQ(test, io.int_submits, 1);
	KUNIT_EXPECT_FALSE(test, test_bit(OBMF_USB_STALL_INT, &u->flags));
	KUNIT_EXPECT_FALSE(test, test_bit(OBMF_USB_INT_IDLE, &u->flags));

	io.clear_ret = -EPROTO;
	obmf_usb_test_int_done(u, -EPIPE, NULL, 0);
	cancel_delayed_work_sync(&u->recover);
	obmf_usb_recover(&u->recover.work);
	KUNIT_EXPECT_EQ(test, io.clears, 2);
	KUNIT_EXPECT_EQ(test, io.int_submits, 1);
	KUNIT_EXPECT_TRUE(test, test_bit(OBMF_USB_STALL_INT, &u->flags));
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&u->recover));
	KUNIT_EXPECT_EQ(test, obmf_usb_test_ev(u, OBMF_EV_IN_CLEAR_HALT), 1);
	KUNIT_EXPECT_EQ(test, obmf_usb_test_cnt(u, OBMF_IF_RX_URB_ERRORS), 1);

	io.clear_ret = -ENODEV;
	cancel_delayed_work_sync(&u->recover);
	obmf_usb_recover(&u->recover.work);
	KUNIT_EXPECT_EQ(test, io.clears, 3);
	KUNIT_EXPECT_EQ(test, obmf_usb_test_ev(u, OBMF_EV_IN_CLEAR_HALT), 1);
	KUNIT_EXPECT_EQ(test, obmf_usb_test_cnt(u, OBMF_IF_RX_URB_ERRORS), 2);

	io.clear_ret = 0;
	cancel_delayed_work_sync(&u->recover);
	obmf_usb_recover(&u->recover.work);
	KUNIT_EXPECT_EQ(test, io.int_submits, 2);

	obmf_usb_test_int_done(u, -EPROTO, NULL, 0);
	cancel_delayed_work_sync(&u->recover);
	obmf_usb_recover(&u->recover.work);
	KUNIT_EXPECT_EQ(test, io.clears, 4);
	KUNIT_EXPECT_EQ(test, io.int_submits, 3);
	KUNIT_EXPECT_EQ(test, io.rx_submits, 0);
	KUNIT_EXPECT_EQ(test, obmf_usb_test_ev(u, OBMF_EV_IN_STALL), 2);
}

/*
 * Suspend and resume with the interrupt IN transfer queued: the quiesce
 * cancels it after it has disabled the retry work, and neither its
 * completion nor a stall queues it again; a message that completed
 * first is still delivered, and the transfer is idle. The resume forgets
 * the halt and the errors the suspend left, and queues it after both
 * bulk IN transfers.
 */
static void obmf_usb_test_int_suspend(struct kunit *test)
{
	struct obmf_usb_test_io io;
	struct obmf_usb *u = obmf_usb_test_int(test, &io);

	KUNIT_ASSERT_EQ(test, obmf_usb_start(&u->tp), 0);
	KUNIT_EXPECT_EQ(test, io.rx_submits, OBMF_USB_RX_URBS);
	KUNIT_EXPECT_EQ(test, io.int_submits, 1);
	KUNIT_EXPECT_FALSE(test, test_bit(OBMF_USB_INT_IDLE, &u->flags));

	io.kill_good = BIT(OBMF_USB_TEST_INT);
	io.kill_msg = obmf_usb_test_resp;
	io.kill_len = sizeof(obmf_usb_test_resp);
	obmf_usb_quiesce(&u->tp);
	KUNIT_EXPECT_TRUE(test, test_bit(OBMF_USB_QUIESCED, &u->flags));
	KUNIT_EXPECT_EQ(test, io.int_kills, 1);
	KUNIT_EXPECT_EQ(test, io.rx_kills, OBMF_USB_RX_URBS);
	KUNIT_EXPECT_EQ(test, io.live, 0);
	KUNIT_EXPECT_EQ(test, obmf_usb_test_ev(u, OBMF_EV_NOTIFY_RESPONSE), 1);
	KUNIT_EXPECT_TRUE(test, test_bit(OBMF_USB_INT_IDLE, &u->flags));
	obmf_usb_test_int_done(u, -EPIPE, NULL, 0);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&u->recover));
	KUNIT_EXPECT_EQ(test, io.int_submits, 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&u->int_errors), 1);

	KUNIT_EXPECT_EQ(test, obmf_usb_resume_rx(&u->tp), 0);
	KUNIT_EXPECT_FALSE(test, test_bit(OBMF_USB_QUIESCED, &u->flags));
	KUNIT_EXPECT_FALSE(test, test_bit(OBMF_USB_STALL_INT, &u->flags));
	KUNIT_EXPECT_EQ(test, atomic_read(&u->int_errors), 0);
	KUNIT_EXPECT_EQ(test, io.rx_submits, 2 * OBMF_USB_RX_URBS);
	KUNIT_EXPECT_EQ(test, io.int_submits, 2);
	KUNIT_EXPECT_EQ(test, io.busy, 0);
	KUNIT_EXPECT_FALSE(test, test_bit(OBMF_USB_INT_IDLE, &u->flags));
	KUNIT_EXPECT_EQ(test, io.clears, 0);
	cancel_delayed_work_sync(&u->recover);
}

/*
 * A disconnect with the interrupt IN transfer queued: the stop disables
 * the retry work and poisons the transfer, so its cancelled completion,
 * a good one that raced the stop and an error queue nothing, now or
 * later. The stop of reading at an attached unbind poisons it too, and
 * the retry work leaves a later halt of the endpoint uncleared.
 */
static void obmf_usb_test_int_disconnect(struct kunit *test)
{
	struct obmf_usb_test_io io;
	struct obmf_usb *u = obmf_usb_test_int(test, &io);

	KUNIT_ASSERT_EQ(test, obmf_usb_start(&u->tp), 0);
	obmf_usb_stop(&u->tp);
	KUNIT_EXPECT_EQ(test, atomic_read(&u->int_urb->reject), 1);
	obmf_usb_test_int_done(u, -ENOENT, NULL, 0);
	KUNIT_EXPECT_TRUE(test, test_bit(OBMF_USB_INT_IDLE, &u->flags));
	obmf_usb_test_int_done(u, 0, obmf_usb_test_resp,
			       sizeof(obmf_usb_test_resp));
	obmf_usb_test_int_done(u, -EPROTO, NULL, 0);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&u->recover));
	KUNIT_EXPECT_EQ(test, obmf_usb_int_urb_submit(u, GFP_KERNEL), -EPERM);
	KUNIT_EXPECT_EQ(test, io.int_submits, 1);

	u = obmf_usb_test_int(test, &io);
	KUNIT_ASSERT_EQ(test, obmf_usb_start(&u->tp), 0);
	obmf_usb_stop_rx(&u->tp);
	KUNIT_EXPECT_EQ(test, atomic_read(&u->int_urb->reject), 1);
	obmf_usb_test_int_done(u, 0, obmf_usb_test_resp,
			       sizeof(obmf_usb_test_resp));
	obmf_usb_recover(&u->recover.work);
	KUNIT_EXPECT_EQ(test, io.int_submits, 1);
	obmf_usb_test_int_done(u, -EPIPE, NULL, 0);
	cancel_delayed_work_sync(&u->recover);
	obmf_usb_recover(&u->recover.work);
	KUNIT_EXPECT_EQ(test, io.int_kills, 0);
	KUNIT_EXPECT_EQ(test, io.clears, 0);
	KUNIT_EXPECT_EQ(test, io.int_submits, 1);
	cancel_delayed_work_sync(&u->recover);
}

/*
 * Whichever path clears a reading transfer's idle bit submits it. The
 * retry work, run while a start is held between two submissions (as a
 * bulk IN error during the start queues it), takes the transfers still
 * idle, and the start leaves those to it and succeeds: no transfer is
 * submitted twice, at bind for interrupt IN, at resume for bulk IN and
 * interrupt IN.
 */
static void obmf_usb_test_int_own(struct kunit *test)
{
	struct obmf_usb_test_io io;
	struct obmf_usb *u = obmf_usb_test_int(test, &io);

	io.work_at = 2;
	KUNIT_EXPECT_EQ(test, obmf_usb_start(&u->tp), 0);
	KUNIT_EXPECT_EQ(test, io.points, OBMF_USB_RX_URBS + 1);
	KUNIT_EXPECT_EQ(test, io.rx_submits, OBMF_USB_RX_URBS);
	KUNIT_EXPECT_EQ(test, io.int_submits, 1);
	KUNIT_EXPECT_EQ(test, io.busy, 0);
	KUNIT_EXPECT_FALSE(test, test_bit(OBMF_USB_INT_IDLE, &u->flags));

	obmf_usb_quiesce(&u->tp);
	KUNIT_EXPECT_EQ(test, io.live, 0);
	io.points = 0;
	io.work_at = 1;
	KUNIT_EXPECT_EQ(test, obmf_usb_resume_rx(&u->tp), 0);
	KUNIT_EXPECT_EQ(test, io.points, OBMF_USB_RX_URBS + 1);
	KUNIT_EXPECT_EQ(test, io.rx_submits, 2 * OBMF_USB_RX_URBS);
	KUNIT_EXPECT_EQ(test, io.int_submits, 2);
	KUNIT_EXPECT_EQ(test, io.busy, 0);
	KUNIT_EXPECT_EQ(test, u->rx_idle, 0);
	KUNIT_EXPECT_FALSE(test, test_bit(OBMF_USB_INT_IDLE, &u->flags));
	cancel_delayed_work_sync(&u->recover);
}

/*
 * An interrupt IN submission the USB core refuses fails the start, at
 * bind and at resume, and leaves the transfer idle, so the next start
 * submits it; neither counts an error or retries, and bulk IN transfers
 * already queued are not submitted again
 */
static void obmf_usb_test_int_refused(struct kunit *test)
{
	struct obmf_usb_test_io io;
	struct obmf_usb *u = obmf_usb_test_int(test, &io);

	io.int_ret = -ENOMEM;
	KUNIT_EXPECT_EQ(test, obmf_usb_start(&u->tp), -ENOMEM);
	KUNIT_EXPECT_TRUE(test, test_bit(OBMF_USB_INT_IDLE, &u->flags));
	KUNIT_EXPECT_EQ(test, io.rx_submits, OBMF_USB_RX_URBS);
	KUNIT_EXPECT_EQ(test, io.int_submits, 0);
	KUNIT_EXPECT_EQ(test, obmf_usb_test_cnt(u, OBMF_IF_RX_URB_ERRORS), 0);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&u->recover));

	io.int_ret = 0;
	KUNIT_EXPECT_EQ(test, obmf_usb_start(&u->tp), 0);
	KUNIT_EXPECT_EQ(test, io.int_submits, 1);
	KUNIT_EXPECT_EQ(test, io.rx_submits, OBMF_USB_RX_URBS);
	KUNIT_EXPECT_EQ(test, io.busy, 0);

	obmf_usb_quiesce(&u->tp);
	io.int_ret = -ENOMEM;
	KUNIT_EXPECT_EQ(test, obmf_usb_resume_rx(&u->tp), -ENOMEM);
	KUNIT_EXPECT_TRUE(test, test_bit(OBMF_USB_INT_IDLE, &u->flags));
	KUNIT_EXPECT_EQ(test, io.rx_submits, 2 * OBMF_USB_RX_URBS);
	KUNIT_EXPECT_EQ(test, io.int_submits, 1);
	KUNIT_EXPECT_EQ(test, obmf_usb_test_cnt(u, OBMF_IF_RX_URB_ERRORS), 0);

	io.int_ret = 0;
	KUNIT_EXPECT_EQ(test, obmf_usb_start(&u->tp), 0);
	KUNIT_EXPECT_EQ(test, io.int_submits, 2);
	KUNIT_EXPECT_EQ(test, io.busy, 0);
	cancel_delayed_work_sync(&u->recover);
}

/*
 * A good transfer whose resubmission the USB core refuses: counted as an
 * interrupt IN error, the transfer idle, and the retry work submits it
 * again. A refusal of a poisoned transfer or of a gone device is neither
 * counted nor retried, and leaves the transfer idle.
 */
static void obmf_usb_test_int_resubmit(struct kunit *test)
{
	static const int quiet[] = { -EPERM, -ENODEV };
	struct obmf_usb_test_io io;
	struct obmf_usb *u = obmf_usb_test_int(test, &io);
	int i;

	clear_bit(OBMF_USB_INT_IDLE, &u->flags);
	io.int_ret = -ENOMEM;
	obmf_usb_test_int_done(u, 0, obmf_usb_test_resp,
			       sizeof(obmf_usb_test_resp));
	KUNIT_EXPECT_EQ(test, obmf_usb_test_cnt(u, OBMF_IF_RX_URB_ERRORS), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&u->int_errors), 1);
	KUNIT_EXPECT_TRUE(test, test_bit(OBMF_USB_INT_IDLE, &u->flags));
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&u->recover));
	KUNIT_EXPECT_EQ(test, io.int_submits, 0);

	io.int_ret = 0;
	cancel_delayed_work_sync(&u->recover);
	obmf_usb_recover(&u->recover.work);
	KUNIT_EXPECT_EQ(test, io.int_submits, 1);
	KUNIT_EXPECT_FALSE(test, test_bit(OBMF_USB_INT_IDLE, &u->flags));
	KUNIT_EXPECT_EQ(test, io.clears, 0);

	for (i = 0; i < ARRAY_SIZE(quiet); i++) {
		io.int_ret = quiet[i];
		obmf_usb_test_int_done(u, 0, obmf_usb_test_resp,
				       sizeof(obmf_usb_test_resp));
		KUNIT_EXPECT_EQ_MSG(test,
				    obmf_usb_test_cnt(u, OBMF_IF_RX_URB_ERRORS),
				    1, "%pe", ERR_PTR(quiet[i]));
		KUNIT_EXPECT_EQ_MSG(test, atomic_read(&u->int_errors), 0, "%pe",
				    ERR_PTR(quiet[i]));
		KUNIT_EXPECT_TRUE_MSG(test,
				      test_bit(OBMF_USB_INT_IDLE, &u->flags),
				      "%pe", ERR_PTR(quiet[i]));
		KUNIT_EXPECT_FALSE_MSG(test, delayed_work_pending(&u->recover),
				       "%pe", ERR_PTR(quiet[i]));
		clear_bit(OBMF_USB_INT_IDLE, &u->flags);
	}
	KUNIT_EXPECT_EQ(test, io.int_submits, 1);
}

/*
 * The two IN endpoints count their errors apart: interrupt IN errors
 * with a good bulk IN transfer between each two still fail the core at
 * the tenth, and bulk IN errors with a good interrupt IN transfer
 * between each two do too
 */
static void obmf_usb_test_int_interleave(struct kunit *test)
{
	static const u8 resp[] = { 2, OBMF_HDR_RQRESP, 1, 0, 0x55 };
	struct obmf_usb_test_io io;
	struct obmf_usb *u;
	bool failed;
	int i, k;

	for (k = 0; k < 2; k++) {
		u = obmf_usb_test_int(test, &io);
		for (i = 1; i <= OBMF_USB_MAX_ERRORS; i++) {
			if (k)
				obmf_usb_test_rx_done(u, 0, -EPROTO);
			else
				obmf_usb_test_int_done(u, -EPROTO, NULL, 0);
			cancel_delayed_work_sync(&u->recover);
			failed = test_bit(OBMF_USB_FAILED, &u->flags);
			KUNIT_EXPECT_EQ_MSG(test, failed,
					    i == OBMF_USB_MAX_ERRORS,
					    "%s error %d", k ? "bulk" : "int",
					    i);
			if (k)
				obmf_usb_test_int_done(u, 0, resp,
						       sizeof(resp));
			else
				obmf_usb_test_rx_done(u, 0, 0);
		}
		flush_work(&u->tp.core->fail_work);
		flush_work(&u->tp.core->state_work);
		KUNIT_EXPECT_EQ_MSG(test, READ_ONCE(u->tp.core->state),
				    OBMF_FAILED, "%s", k ? "bulk" : "int");
		KUNIT_EXPECT_EQ_MSG(test, obmf_usb_test_ev(u, OBMF_EV_FATAL), 1,
				    "%s", k ? "bulk" : "int");
	}
}

/*
 * For obmf-test.c: @msg completes, with success, the interrupt IN
 * transfer of a transport on @core, whose USB device is gone, so it is
 * not queued again
 */
void obmf_usb_kunit_int_rx(struct kunit *test, struct obmf_core *core,
			   const void *msg, size_t len)
{
	struct obmf_usb *u = obmf_usb_test_tx(test);
	struct urb *urb;

	KUNIT_ASSERT_LE(test, len, 64);
	u->tp.core = core;
	urb = obmf_usb_test_int_urb_of(test, u);
	memcpy(urb->transfer_buffer, msg, len);
	urb->actual_length = len;
	urb->status = 0;
	obmf_usb_int_complete(urb);
	KUNIT_EXPECT_TRUE(test, test_bit(OBMF_USB_INT_IDLE, &u->flags));
}

/* A transport whose discovery waits until the case lets it fail */
struct obmf_usb_test_slow {
	struct obmf_usb u;
	struct completion go;
	struct obmf_test_sl sl;
};

static struct obmf_usb_test_slow *
obmf_usb_test_slow_of(struct obmf_transport *tp)
{
	return container_of(to_obmf_usb(tp), struct obmf_usb_test_slow, u);
}

static int obmf_usb_test_slow_start(struct obmf_transport *tp)
{
	obmf_test_sl_add(&obmf_usb_test_slow_of(tp)->sl, OBMF_TEST_SL_START,
			 NULL, 0);
	return 0;
}

static void obmf_usb_test_slow_stop(struct obmf_transport *tp)
{
	obmf_test_sl_add(&obmf_usb_test_slow_of(tp)->sl, OBMF_TEST_SL_STOP,
			 NULL, 0);
}

static void obmf_usb_test_slow_quiesce(struct obmf_transport *tp)
{
	obmf_test_sl_add(&obmf_usb_test_slow_of(tp)->sl, OBMF_TEST_SL_QUIESCE,
			 NULL, 0);
}

static int obmf_usb_test_slow_resume(struct obmf_transport *tp)
{
	obmf_test_sl_add(&obmf_usb_test_slow_of(tp)->sl, OBMF_TEST_SL_RESUME,
			 NULL, 0);
	return 0;
}

static void obmf_usb_test_slow_release(struct obmf_transport *tp)
{
}

static int obmf_usb_test_slow_send(struct obmf_transport *tp, const void *buf,
				   size_t len, unsigned int timeout_ms)
{
	struct obmf_usb_test_slow *s = obmf_usb_test_slow_of(tp);

	obmf_test_sl_add(&s->sl, OBMF_TEST_SL_SEND, buf, len);
	wait_for_completion_timeout(&s->go, msecs_to_jiffies(5000));
	return -ENODEV;
}

static const struct obmf_transport_ops obmf_usb_test_slow_ops = {
	.start = obmf_usb_test_slow_start,
	.stop = obmf_usb_test_slow_stop,
	.quiesce = obmf_usb_test_slow_quiesce,
	.resume = obmf_usb_test_slow_resume,
	.send = obmf_usb_test_slow_send,
	.release = obmf_usb_test_slow_release,
};

static bool obmf_usb_test_has(struct dentry *dir, const char *name)
{
	struct dentry *d = debugfs_lookup(name, dir);

	dput(d);
	return !IS_ERR_OR_NULL(d);
}

/*
 * The fault injection directories are there once probe has bound the
 * core, while discovery still runs
 */
static void obmf_usb_test_fault_dirs(struct kunit *test)
{
	struct obmf_usb_test_slow *s;
	struct obmf_core *core;
	struct device *dev;

	if (!IS_ENABLED(CONFIG_FAULT_INJECTION_DEBUG_FS))
		kunit_skip(test, "needs CONFIG_FAULT_INJECTION_DEBUG_FS");
	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	obmf_test_sl_init(test, &s->sl);
	dev = kunit_device_register(test, "obmf_usb_test_faults");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	init_completion(&s->go);
	s->u.tp.ops = &obmf_usb_test_slow_ops;
	s->u.tp.dev = dev;
	s->u.tp.max_tx_msg = OBMF_USB_MIN_TRANSFER;
	s->u.tp.max_rx_msg = OBMF_USB_MIN_TRANSFER;
	obmf_usb_fault_init(&s->u.fail_in);
	obmf_usb_fault_init(&s->u.fail_out);
	core = obmf_core_create(&s->u.tp);
	KUNIT_ASSERT_NOT_NULL(test, core);
	KUNIT_ASSERT_EQ(test, obmf_core_bind(core), 0);

	/* As obmf_usb_probe() does after the bind */
	obmf_usb_fault_add(&s->u);
	KUNIT_EXPECT_NOT_ERR_OR_NULL(test, core->dbg);
	KUNIT_EXPECT_TRUE(test, obmf_usb_test_has(core->dbg, "fail_bulk_in"));
	KUNIT_EXPECT_TRUE(test, obmf_usb_test_has(core->dbg, "fail_bulk_out"));

	complete_all(&s->go);
	obmf_core_unbind(core, false);
}

static struct kunit_case obmf_usb_cases[] = {
	KUNIT_CASE(obmf_usb_test_no_proto),
	KUNIT_CASE(obmf_usb_test_limits),
	KUNIT_CASE(obmf_usb_test_func_desc),
	KUNIT_CASE(obmf_usb_test_max_transfer),
	KUNIT_CASE(obmf_usb_test_class_entry),
	KUNIT_CASE(obmf_usb_test_tx_submit),
	KUNIT_CASE(obmf_usb_test_tx_refused_gone),
	KUNIT_CASE(obmf_usb_test_tx_complete),
	KUNIT_CASE(obmf_usb_test_rx_overflow),
	KUNIT_CASE(obmf_usb_test_rx_stall),
	KUNIT_CASE(obmf_usb_test_rx_stop_retry),
	KUNIT_CASE(obmf_usb_test_tx_quiesce),
	KUNIT_CASE(obmf_usb_test_tx_stop),
	KUNIT_CASE(obmf_usb_test_fault_dirs),
	KUNIT_CASE(obmf_usb_test_rx_alloc),
	KUNIT_CASE(obmf_usb_test_rx_own),
	KUNIT_CASE(obmf_usb_test_rx_quiesce),
	KUNIT_CASE(obmf_usb_test_rx_halt),
	KUNIT_CASE(obmf_usb_test_int_endpoint),
	KUNIT_CASE(obmf_usb_test_int_urb),
	KUNIT_CASE(obmf_usb_test_int_rx),
	KUNIT_CASE(obmf_usb_test_int_stall),
	KUNIT_CASE(obmf_usb_test_int_quiet),
	KUNIT_CASE(obmf_usb_test_int_recover),
	KUNIT_CASE(obmf_usb_test_int_suspend),
	KUNIT_CASE(obmf_usb_test_int_disconnect),
	KUNIT_CASE(obmf_usb_test_int_own),
	KUNIT_CASE(obmf_usb_test_int_refused),
	KUNIT_CASE(obmf_usb_test_int_resubmit),
	KUNIT_CASE(obmf_usb_test_int_interleave),
#ifdef CONFIG_OBMF_DIALECTS
	KUNIT_CASE(obmf_usb_test_bad_dialect),
#endif
	{}
};

static struct kunit_suite obmf_usb_suite = {
	.name = "obmf-usb",
	.test_cases = obmf_usb_cases,
};

kunit_test_suite(obmf_usb_suite);

#endif /* CONFIG_OBMF_KUNIT_TEST */
