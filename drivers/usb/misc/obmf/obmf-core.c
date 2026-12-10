// SPDX-License-Identifier: GPL-2.0-only
/*
 * OBMF-ICP over USB: message layer
 *
 * One request in flight per channel, matched to its response by the
 * channel number. Requests the device sends are queued per channel and
 * delivered to the bound function driver, or answered by the core with
 * the channel type's default answer.
 */

#include <kunit/static_stub.h>
#include <linux/bitmap.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/kobject.h>
#include <linux/math.h>
#include <linux/minmax.h>
#include <linux/overflow.h>
#include <linux/property.h>
#include <linux/ratelimit.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/unaligned.h>

#include "obmf-core.h"
#include "obmf-dialect.h"

/*
 * OBMF-ICP 1.0.0, 5.2, Table 4 and the channel-specific tables. A timeout
 * the device reports is -ETIME, so that it differs from -ETIMEDOUT, the
 * host's wait for the answer running out.
 */
static int obmf_status_errno(u8 type, u8 status)
{
	switch (status) {
	case OBMF_STATUS_SUCCESS:
		return 0;
	case OBMF_STATUS_TIMEOUT:
		return -ETIME;
	case OBMF_STATUS_BUSY:
		return -EBUSY;
	case OBMF_STATUS_UNKNOWN_CHANNEL:
		return -ECHRNG;
	case OBMF_STATUS_SIZE_UNSUPPORTED:
		return -EMSGSIZE;
	case OBMF_STATUS_INVALID:
	case OBMF_STATUS_PERMANENT_ERROR:
		return -EIO;
	}
	if (status < 0x40)
		return -EIO;

	switch (type) {
	case OBMF_TYPE_I2C_CONTROLLER:
		switch (status) {
		case OBMF_STATUS_I2C_TIMEOUT:
			return -ETIME;
		case OBMF_STATUS_I2C_ARB_LOST:
			return -EAGAIN;
		case OBMF_STATUS_I2C_BUS_BUSY:
			return -EBUSY;
		case OBMF_STATUS_I2C_NACK:
			return -ENXIO;
		}
		break;
	case OBMF_TYPE_I3C:
		switch (status) {
		case OBMF_STATUS_I3C_TIMEOUT:
			return -ETIME;
		case OBMF_STATUS_I3C_ARB_LOST:
			return -EAGAIN;
		case OBMF_STATUS_I3C_BUS_BUSY:
			return -EBUSY;
		case OBMF_STATUS_I3C_BAD_CCC_REPLY:
			return -EPROTO;
		}
		break;
	case OBMF_TYPE_SERIAL:
		if (status == OBMF_STATUS_SERIAL_LINE_TIMEOUT)
			return -ETIME;
		break;
	case OBMF_TYPE_GPIO:
		switch (status) {
		case OBMF_STATUS_GPIO_INDEX_UNSUPPORTED:
			return -EINVAL;
		case OBMF_STATUS_GPIO_IRQ_UNSUPPORTED:
			return -EOPNOTSUPP;
		case OBMF_STATUS_GPIO_INVALID_OPERATION:
			return -EPERM;
		case OBMF_STATUS_GPIO_FAILED:
			return -EIO;
		}
		break;
	case OBMF_TYPE_CONFIG:
	case OBMF_TYPE_MMIO:
		/* OBMF-ICP 1.0.0, 5.3, Table 7 */
		if (status == 0x40)
			return -EINVAL;
		if (status == 0x41)
			return -EACCES;
		break;
	case OBMF_TYPE_IO:
		if (status == OBMF_STATUS_IO_OUT_OF_RANGE)
			return -EINVAL;
		if (status == OBMF_STATUS_IO_ACCESS_DENIED)
			return -EACCES;
		break;
	case OBMF_TYPE_MEMDEV:
		switch (status) {
		case OBMF_STATUS_MEMDEV_ACCESS_DENIED:
			return -EACCES;
		case OBMF_STATUS_MEMDEV_SIZE_UNSUPPORTED:
		case OBMF_STATUS_MEMDEV_ERASE_MISALIGNED:
			return -EINVAL;
		case OBMF_STATUS_MEMDEV_WRITE_PROTECTED:
			return -EROFS;
		}
		break;
	}
	return -EIO;
}

/*
 * Bits of payload byte 0 a response echoes from its request; 0 for the
 * types whose response does not start with an echo. OBMF-ICP 1.0.0 makes
 * the command the whole byte on GPIO and IPMI (Tables 19 and 47), bits
 * [6:0] on I2C (Table 28) and bits [3:0] on SPI (Table 51).
 */
static u8 obmf_echo_mask(u8 type)
{
	switch (type) {
	case OBMF_TYPE_GPIO:
	case OBMF_TYPE_IPMI:
		return GENMASK(7, 0);
	case OBMF_TYPE_I2C_CONTROLLER:
		return GENMASK(6, 0);
	case OBMF_TYPE_SPI:
		return GENMASK(3, 0);
	}
	return 0;
}

static bool obmf_is_mmio(u8 type)
{
	return type == OBMF_TYPE_CONFIG || type == OBMF_TYPE_MMIO;
}

/*
 * Every MMIO response starts with the head of Table 5, then a read's
 * data; a write's response is the head alone. Some devices leave the
 * head out: that form is taken too, as a departure from the
 * specification, and reported once per binding. A head must echo the
 * transaction. The length is the request's.
 */
static bool obmf_mmio_strip(struct obmf_channel *ch, u8 cmd, const u8 **body,
			    size_t *len, size_t want)
{
	struct obmf_core *core = ch->core;
	int form;

	if (*len == want + OBMF_MMIO_HEAD_LEN &&
	    ((*body)[0] & OBMF_MMIO_TRANSACTION) ==
		    (cmd & OBMF_MMIO_TRANSACTION)) {
		*body += OBMF_MMIO_HEAD_LEN;
		*len = want;
		form = OBMF_MMIO_FORM_HEAD;
	} else if (*len == want) {
		form = OBMF_MMIO_FORM_DATA;
	} else {
		return false;
	}
	if (form == OBMF_MMIO_FORM_DATA && !xchg(&core->mmio_warned, 1))
		obmf_report_bounded(core, core->dev, OBMF_EV_MMIO_NO_HEAD,
				    ch->info.number, want, !want);
	if (want && xchg(&core->mmio_form, form) != form)
		dev_dbg(core->dev, "MMIO read responses: %s\n",
			form == OBMF_MMIO_FORM_HEAD ? "2-byte head, then data" :
						      "data only");
	return true;
}

int obmf_core_state(struct obmf_core *core)
{
	return READ_ONCE(core->state);
}

static int obmf_state_errno(int state)
{
	switch (state) {
	case OBMF_INIT:
	case OBMF_LIVE:
	case OBMF_UNBINDING:
		return 0;
	case OBMF_QUIESCED:
		return -EAGAIN;
	case OBMF_FAILED:
		return -EIO;
	}
	return -ENODEV;
}

/**
 * obmf_fdev_errno - what a request on the function device fails with now
 * @fdev: the function device
 *
 * Any context. Return: 0 while requests go out, -EAGAIN while the device
 * is suspended, -EIO after a transport error
 * stopped it, -ENODEV once it is gone.
 */
int obmf_fdev_errno(struct obmf_fdev *fdev)
{
	return obmf_state_errno(READ_ONCE(fdev->ch->core->state));
}
EXPORT_SYMBOL_NS_GPL(obmf_fdev_errno, "OBMF");

static const char *const obmf_intf_states[OBMF_INTF_NR] = {
	[OBMF_INTF_LIVE] = "live",
	[OBMF_INTF_NEEDS_RESET] = "needs_reset",
};

const char *obmf_intf_state_name(int state)
{
	return obmf_intf_states[state];
}

/*
 * The value of obmf/state: needs_reset while a state holds that a reset
 * of the USB device ends and that may last until one, the reason being
 * in its log line: the
 * core failed; channel 0 is held and a request was refused for the reply
 * it owes (a late reply that comes before is no fault; one that comes
 * after ends it too); or a channel reset failed (an answer sent on that
 * channel, or a later reset that succeeds, ends it). A core not yet added
 * reads live: discovery either ends live or gives the interface up, which
 * unbinds it. Any context; each input is read once.
 */
int obmf_core_intf_state(struct obmf_core *core)
{
	struct obmf_slot *slot0 = &core->ch0->slot;

	if (!READ_ONCE(core->added))
		return OBMF_INTF_LIVE;
	if (READ_ONCE(core->state) == OBMF_FAILED ||
	    (READ_ONCE(slot0->held) && READ_ONCE(slot0->held_told)) ||
	    atomic_read(&core->nr_reset_failed))
		return OBMF_INTF_NEEDS_RESET;
	return OBMF_INTF_LIVE;
}

#if IS_ENABLED(CONFIG_OBMF_KUNIT_TEST)
void (*obmf_core_kunit_state_hook)(struct obmf_core *core, const char *env);
void (*obmf_core_kunit_live_hook)(struct obmf_core *core);
void (*obmf_core_kunit_publish_hook)(struct obmf_core *core, bool published);
void (*obmf_core_kunit_early_hook)(struct obmf_core *core);

static void obmf_core_kunit_live_point(struct obmf_core *core)
{
	void (*fn)(struct obmf_core *core) =
		READ_ONCE(obmf_core_kunit_live_hook);

	if (fn)
		fn(core);
}

static void obmf_core_kunit_publish_point(struct obmf_core *core,
					  bool published)
{
	void (*fn)(struct obmf_core *core, bool published) =
		READ_ONCE(obmf_core_kunit_publish_hook);

	if (fn)
		fn(core, published);
}

static void obmf_core_kunit_early_point(struct obmf_core *core)
{
	void (*fn)(struct obmf_core *core) =
		READ_ONCE(obmf_core_kunit_early_hook);

	if (fn)
		fn(core);
}

static void obmf_core_kunit_state_point(struct obmf_core *core, const char *env)
{
	void (*fn)(struct obmf_core *core, const char *env) =
		READ_ONCE(obmf_core_kunit_state_hook);

	if (fn)
		fn(core, env);
}
#else
static inline void obmf_core_kunit_state_point(struct obmf_core *core,
					       const char *env)
{
}

static inline void obmf_core_kunit_live_point(struct obmf_core *core)
{
}

static inline void obmf_core_kunit_publish_point(struct obmf_core *core,
						 bool published)
{
}

static inline void obmf_core_kunit_early_point(struct obmf_core *core)
{
}
#endif

/*
 * Sends a change of obmf/state, from its work only, which the unbind
 * disables first: a poll() on the file wakes, and a change uevent carries
 * the new value. A value that changed and changed back since the last one
 * sent sends nothing, nor does a new cause while it stays needs_reset. A
 * uevent that cannot be sent is not sent again. Sleeps.
 */
static void obmf_core_state_notify(struct obmf_core *core)
{
	char env[sizeof("OBMF_STATE=needs_reset")];
	char *envp[2] = { env, NULL };
	int state;

	state = obmf_core_intf_state(core);
	if (state == core->state_sent)
		return;
	core->state_sent = state;
	snprintf(env, sizeof(env), "OBMF_STATE=%s", obmf_intf_states[state]);
	obmf_core_kunit_state_point(core, env);
	sysfs_notify(&core->dev->kobj, "obmf", "state");
	kobject_uevent_env(&core->dev->kobj, KOBJ_CHANGE, envp);
}

static void obmf_core_state_work(struct work_struct *work)
{
	struct obmf_core *core =
		container_of(work, struct obmf_core, state_work);

	obmf_core_state_notify(core);
}

/* An input of obmf/state changed. Any context. */
void obmf_core_signal(struct obmf_core *core)
{
	queue_work(core->wq, &core->state_work);
}

/* The hold on @slot ended: on channel 0, obmf/state may change */
void obmf_slot_ended(struct obmf_slot *slot)
{
	struct obmf_channel *ch = container_of(slot, struct obmf_channel, slot);

	if (!ch->info.number)
		obmf_core_signal(ch->core);
}

/* The failed operation of every published driver, once, after the stop */
static void obmf_core_fail_work(struct work_struct *work)
{
	struct obmf_core *core =
		container_of(work, struct obmf_core, fail_work);
	struct obmf_channel *ch;
	int i;

	/* Pairs with obmf_bus_publish(): the table is complete */
	if (!smp_load_acquire(&core->table))
		return;
	for (i = 1; i < OBMF_NR_CHANNELS; i++) {
		ch = core->chans[i];
		if (!ch)
			continue;
		guard(mutex)
			(&ch->dispatch_lock);
		if (ch->ops && ch->ops->failed)
			ch->ops->failed(ch->publisher);
	}
}

/*
 * Whether @state ends every hold: after a transport error, or once the
 * core stops, no request waits for a late reply. The device may still
 * send one, to this core until the transport stops reading, or to the
 * next binding. A suspend keeps every request the device holds, so it
 * keeps every hold.
 */
static bool obmf_state_ends_holds(int state)
{
	return state == OBMF_FAILED || state == OBMF_STOPPING ||
	       state == OBMF_STOPPED;
}

/*
 * Every state edge writes the state, wakes @state_wq, then takes each
 * slot's rx_lock, so a waiter that armed its slot before the edge is seen
 * by @err. An edge to a state that ends every hold
 * (obmf_state_ends_holds()) ends a hold of obmf_slot_wait_late(); one to
 * another state that fails requests wakes its waiter and keeps the hold.
 */
static void obmf_core_wake(struct obmf_core *core, int err)
{
	int state = READ_ONCE(core->state);
	bool ends = obmf_state_ends_holds(state);
	bool fails = err || obmf_state_errno(state);
	struct obmf_channel *ch;
	int i;

	wake_up_all(&core->state_wq);
	for (i = 0; i < OBMF_NR_CHANNELS; i++) {
		ch = core->ch0;
		if (i) {
			/* Pairs with obmf_bus_publish(): the table is complete */
			if (!smp_load_acquire(&core->table))
				break;
			ch = core->chans[i];
		}
		if (!ch)
			continue;
		guard(spinlock_irqsave)(&ch->slot.rx_lock);
		if (err && ch->slot.armed) {
			ch->slot.armed = false;
			ch->slot.err = err;
			complete(&ch->slot.done);
		} else if (ends) {
			obmf_slot_late(&ch->slot);
		} else if (fails && ch->slot.held) {
			complete(&ch->slot.done);
		}
	}
}

static void obmf_core_enter(struct obmf_core *core, int state, int err)
{
	/* A full barrier, as every other edge's compare-and-exchange */
	smp_store_mb(core->state, state);
	obmf_core_wake(core, err);
}

/* The edge from @from to @to, if @core is still in @from */
static bool obmf_core_move(struct obmf_core *core, int from, int to, int err)
{
	if (cmpxchg(&core->state, from, to) != from)
		return false;
	obmf_core_wake(core, err);
	return true;
}

void obmf_core_fatal(struct obmf_core *core, int err)
{
	int state = READ_ONCE(core->state);

	do {
		if (state == OBMF_FAILED || state == OBMF_STOPPING ||
		    state == OBMF_STOPPED)
			return;
	} while (!try_cmpxchg(&core->state, &state, OBMF_FAILED));
	obmf_count(core, OBMF_IF_FATAL_ERRORS);
	obmf_report_bounded(core, core->dev, OBMF_EV_FATAL, -1, err, 0);
	obmf_core_wake(core, -EIO);
	/* Any context: the bulk IN completion stops the device too */
	queue_work(core->wq, &core->fail_work);
	obmf_core_signal(core);
}

/**
 * obmf_report_log - log one event of obmf_report()
 * @dev: the device the line names
 * @ev: the event
 * @ch: its channel, or -1
 * @a: its first value
 * @b: its second value
 * @rs: the call site's ratelimit state, NULL for an event the state
 *	machine bounds
 * @func: the call site, named in the line on suppressed events
 *
 * Any context. A KUnit case can redirect it, so it sees the events raised
 * on its own thread, an interrupt taken on that thread included.
 */
void obmf_report_log(struct device *dev, enum obmf_event ev, int ch, long a,
		     long b, struct ratelimit_state *rs, const char *func)
{
	KUNIT_STATIC_STUB_REDIRECT(obmf_report_log, dev, ev, ch, a, b, rs,
				   func);

	if (rs && !___ratelimit(rs, func))
		return;
	switch (ev) {
	case OBMF_EV_FATAL:
		dev_err(dev, "transport failed: %pe, device stopped\n",
			ERR_PTR(a));
		break;
	case OBMF_EV_IN_STALL:
		if (a)
			dev_warn(dev, "interrupt in stalled\n");
		else
			dev_warn(dev, "bulk in stalled\n");
		break;
	case OBMF_EV_OUT_STALL:
		dev_warn(dev, "bulk out stalled\n");
		break;
	case OBMF_EV_IN_CLEAR_HALT:
		if (b)
			dev_warn(dev, "interrupt in clear halt failed: %pe\n",
				 ERR_PTR(a));
		else
			dev_warn(dev, "bulk in clear halt failed: %pe\n",
				 ERR_PTR(a));
		break;
	case OBMF_EV_OUT_CLEAR_HALT:
		dev_warn(dev, "bulk out clear halt failed: %pe\n", ERR_PTR(a));
		break;
	case OBMF_EV_IN_OVERFLOW:
		if (b)
			dev_warn(dev,
				 "interrupt in overflow: more than %ld bytes\n",
				 a);
		else
			dev_warn(dev, "bulk in overflow: more than %ld bytes\n",
				 a);
		break;
	case OBMF_EV_NO_RESPONSE:
		dev_warn(dev, "channel %d: no response in %ld ms\n", ch, a);
		break;
	case OBMF_EV_DEVICE_ERROR:
		dev_warn(dev, "channel %d: device error %#lx\n", ch, a);
		break;
	case OBMF_EV_BAD_RESPONSE:
		if (a < 0)
			dev_warn(dev, "channel %d: bad response\n", ch);
		else
			dev_warn(dev, "channel %d: bad response, %ld bytes\n",
				 ch, a);
		break;
	case OBMF_EV_RX_SHORT:
		dev_warn(dev, "malformed message: short, %ld bytes\n", a);
		break;
	case OBMF_EV_RX_OVERSIZE:
		dev_warn(dev, "malformed message: size over the transfer, %ld of %ld bytes\n",
			 a, b);
		break;
	case OBMF_EV_RX_TRAILING:
		dev_warn(dev, "malformed message: trailing bytes, %ld\n", a);
		break;
	case OBMF_EV_RX_NO_CHANNEL:
		dev_warn(dev, "message for unknown channel %d\n", ch);
		break;
	case OBMF_EV_BAD_DREQ:
		dev_warn(dev, "channel %d: bad device request, %ld bytes\n", ch,
			 a);
		break;
	case OBMF_EV_ANSWER_NOT_SENT:
		dev_warn(dev, "channel %d: answer not sent: %pe\n", ch,
			 ERR_PTR(a));
		break;
	case OBMF_EV_CH_HEALTH:
		dev_warn(dev, "channel %d: health %ld, error indicator %ld\n",
			 ch, a, b);
		break;
	case OBMF_EV_QUEUE_FULL:
		dev_warn(dev,
			 "channel %d: device request queue full, request %s\n",
			 ch, a ? "refused" : "dropped");
		break;
	case OBMF_EV_DREQ_TOO_LARGE:
		dev_warn(dev,
			 "channel %d: device request of %ld bytes, limit %ld\n",
			 ch, a, b);
		break;
	case OBMF_EV_CH_HELD:
		dev_warn(dev, "channel %d: reply owed, request refused\n", ch);
		break;
	case OBMF_EV_CH_RESET:
		dev_warn(dev,
			 "channel %d: reset: %ld device requests discarded\n",
			 ch, a);
		break;
	case OBMF_EV_CH_RESET_FAILED:
		dev_warn(dev, "channel %d: reset failed: %pe\n", ch,
			 ERR_PTR(a));
		break;
	case OBMF_EV_MMIO_NO_HEAD:
		if (b)
			dev_warn(dev, "channel %d: MMIO write response without the 2-byte head of OBMF-ICP 1.0.0 Table 5, accepted\n",
				 ch);
		else
			dev_warn(dev, "channel %d: MMIO read response of %ld bytes without the 2-byte head of OBMF-ICP 1.0.0 Table 5, accepted as data only\n",
				 ch, a);
		break;
	case OBMF_EV_EARLY_UNANSWERED:
		dev_warn(dev,
			 "%ld device requests not answered: reset the device\n",
			 a);
		break;
	case OBMF_EV_NOTIFY_RESPONSE:
		dev_warn(dev, "channel %d: response on interrupt in, dropped\n",
			 ch);
		break;
	case OBMF_EV_NOTIFY_UNEXPECTED:
		dev_warn(dev,
			 "channel %d: unexpected request on interrupt in, delivered\n",
			 ch);
		break;
	case OBMF_EV_TX_DROPPED:
		dev_warn(dev, "dropped %ld bytes: %pe\n", a, ERR_PTR(b));
		break;
	case OBMF_EV_GPIO_SET:
		if (a < 0)
			dev_err(dev, "cannot set lines: %pe\n", ERR_PTR(b));
		else
			dev_err(dev, "cannot set line %ld: %pe\n", a,
				ERR_PTR(b));
		break;
	case OBMF_EV_GPIO_IRQ:
		dev_err(dev,
			"cannot configure the interrupt of line %ld: %pe\n", a,
			ERR_PTR(b));
		break;
	case OBMF_EV_MEMDEV_REFUSED:
		dev_warn(dev, "request refused: status %#lx, address %#lx\n", a,
			 b);
		break;
	case OBMF_EV_SWITCH_FAILED:
		dev_warn(dev, "channel %d: not switched %s: %pe\n", ch,
			 a ? "on" : "off", ERR_PTR(b));
		break;
	case OBMF_EV_MEMDEV_NO_IMAGE:
		dev_warn(dev, "no image committed %ld s after bind\n", a);
		break;
	case OBMF_EV_I2C_SCL_HELD:
		dev_warn(dev, "SCL held low, no bus recovery\n");
		break;
	case OBMF_EV_I2C_DEVICE_RECOVERS:
		dev_info(dev, "SDA held low, the device recovers the bus\n");
		break;
	case OBMF_EV_I2C_RECOVERED:
		dev_info(dev, "bus recovered\n");
		break;
	case OBMF_EV_I2C_RECOVERY_FAILED:
		if (a)
			dev_warn(dev, "bus recovery failed: %pe\n", ERR_PTR(a));
		else
			dev_warn(dev, "bus recovery failed on the device\n");
		break;
	case OBMF_EV_I2C_RECOVERY_NO_RESULT:
		dev_warn(dev, "bus recovery: no result in %ld ms\n", a);
		break;
	case OBMF_EV_MMIO_DISC_NOT_READY:
		dev_warn(dev,
			 "window not ready at discovery, accesses may fail\n");
		break;
	case OBMF_EV_MMIO_DISC_SIZE_ERROR:
		dev_warn(dev,
			 "window size error set by the device at discovery\n");
		break;
	case OBMF_EV_MMIO_DEVICE_WRITE: {
		/* @a < 0: -@a bytes at an address @b cannot hold */
		char at[20] = "4 GiB or above";

		if (a >= 0)
			snprintf(at, sizeof(at), "%#lx", (unsigned long)b);
		dev_warn(dev, "device write of %ld bytes at %s acknowledged\n",
			 abs(a), at);
		break;
	}
	case OBMF_EV_MMIO_DEVICE_REFUSED:
		dev_warn(dev, "device request %#lx of %ld bytes refused\n", a,
			 b);
		break;
	case OBMF_EV_GPIO_IRQ_UNUSED:
	case OBMF_EV_MEMDEV_NOT_READY:
	case OBMF_EV_MMIO_PARTIAL:
	case OBMF_EV_NR:
		break;
	}
}

/* Returns @core, or NULL once the core has stopped */
struct obmf_core *obmf_inflight_enter(struct obmf_core *core)
{
	guard(spinlock)(&core->inflight_lock);
	if (READ_ONCE(core->state) == OBMF_STOPPED)
		return NULL;
	core->inflight++;
	return core;
}

/* Takes the result of obmf_inflight_enter() */
void obmf_inflight_exit(struct obmf_core *core)
{
	if (!core)
		return;
	guard(spinlock)(&core->inflight_lock);
	if (!--core->inflight)
		wake_up(&core->inflight_wq);
}

static bool obmf_inflight_idle(struct obmf_core *core)
{
	guard(spinlock)(&core->inflight_lock);
	return !core->inflight;
}

static void obmf_dreq_work(struct work_struct *work);
static void obmf_ch_reset_work(struct work_struct *work);

static void obmf_recs_free(struct obmf_dreq_rec **recs)
{
	int i;

	for (i = 0; i < OBMF_DREQ_RESERVE; i++)
		kfree(recs[i]);
}

/*
 * OBMF-ICP 1.0.0, 5.15, Table 65 bounds each kind of message, whichever
 * end sends it: a request by MAX_REQUEST_PAYLOAD_SIZE, a response by
 * MAX_RESPONSE_PAYLOAD_SIZE.
 * @max_req: largest request payload the core sends on the channel
 * @max_resp: largest response payload: function drivers ask for up to
 *	this, and the core answers device requests with up to this
 * @rx_cap: largest response payload the core accepts on the channel
 * @dreq_cap: largest device request payload the core accepts; a longer
 *	one is refused from its command byte
 * All four are cut to the transport's limits, unless the device's own
 * limits are kept, and always to %OBMF_MAX_PAYLOAD and %OBMF_MAX_MSG:
 * each by the size of the direction it travels, so @max_resp twice, as
 * the response limit to the host and as the answer limit to the device.
 * The buffers of size @max_req, @rx_cap and @dreq_cap come with
 * obmf_ch_bufs_alloc().
 */
struct obmf_channel *obmf_ch_alloc(struct obmf_core *core, u8 number,
				   size_t max_req, size_t max_resp,
				   size_t rx_cap, size_t dreq_cap)
{
	struct obmf_channel *ch __free(obmf_ch) = kzalloc_obj(*ch, GFP_KERNEL);
	const struct obmf_dialect *dialect = obmf_dialect(core);
	struct obmf_transport *tp = core->tp;
	size_t max_answer;

	if (!ch)
		return NULL;

	ch->core = core;
	ch->info.number = number;
	max_answer = max_resp;
	if (!dialect || !dialect->keep_ch_limits) {
		max_req = min(max_req, tp->max_tx_msg - OBMF_HDR_LEN);
		max_answer = min(max_resp, tp->max_tx_msg - OBMF_HDR_LEN);
		max_resp = min(max_resp, tp->max_rx_msg - OBMF_HDR_LEN);
		rx_cap = min(rx_cap, tp->max_rx_msg);
		dreq_cap = min(dreq_cap, tp->max_rx_msg);
	}
	ch->info.max_req = min(max_req, OBMF_MAX_PAYLOAD);
	ch->info.max_resp = min(max_resp, OBMF_MAX_PAYLOAD);
	ch->info.max_answer = min(max_answer, OBMF_MAX_PAYLOAD);
	rx_cap = clamp(rx_cap, ch->info.max_resp, OBMF_MAX_MSG);
	dreq_cap = min(dreq_cap, OBMF_MAX_MSG);

	mutex_init(&ch->slot.lock);
	spin_lock_init(&ch->slot.rx_lock);
	init_completion(&ch->slot.done);
	spin_lock_init(&ch->dreq_lock);
	INIT_LIST_HEAD(&ch->queue);
	INIT_LIST_HEAD(&ch->kept);
	INIT_WORK(&ch->work, obmf_dreq_work);
	INIT_WORK(&ch->reset_work, obmf_ch_reset_work);
	mutex_init(&ch->dispatch_lock);
	mutex_init(&ch->ctl_lock);

	ch->rx_cap = rx_cap;
	ch->dreq_cap = dreq_cap;
	if (obmf_dialect_ch_alloc(ch, max(rx_cap, dreq_cap)))
		return NULL;
	return_ptr(ch);
}

/*
 * The send buffer, the reply buffer and the reserved records: channel 0
 * gets them with the core, every other channel when a function driver
 * enables it, and loses them when it is disabled. Without them a request
 * fails with -ENODEV and a device request is answered from its command
 * byte. A channel that has them keeps them. Sleeps. A KUnit case can
 * redirect it, to fail an enable.
 */
int obmf_ch_bufs_alloc(struct obmf_channel *ch)
{
	struct obmf_dreq_rec *recs[OBMF_DREQ_RESERVE] = {};
	size_t tx_cap = OBMF_HDR_LEN + ch->info.max_req;
	int i;

	KUNIT_STATIC_STUB_REDIRECT(obmf_ch_bufs_alloc, ch);

	u8 *tx __free(kfree) = kmalloc(tx_cap, GFP_KERNEL);
	u8 *rx __free(kfree) = kmalloc(ch->rx_cap, GFP_KERNEL);
	if (!tx || !rx)
		return -ENOMEM;
	for (i = 0; i < OBMF_DREQ_RESERVE; i++) {
		recs[i] = kzalloc_flex(*recs[i], buf, ch->dreq_cap);
		if (!recs[i]) {
			obmf_recs_free(recs);
			return -ENOMEM;
		}
		recs[i]->cap = ch->dreq_cap;
		recs[i]->prealloc = true;
	}

	guard(mutex)(&ch->slot.lock);
	if (ch->tx_buf) {
		obmf_recs_free(recs);
		return 0;
	}
	ch->tx_cap = tx_cap;
	ch->tx_buf = no_free_ptr(tx);
	scoped_guard(spinlock_irqsave, &ch->slot.rx_lock) {
		ch->slot.cap = ch->rx_cap;
		ch->slot.buf = no_free_ptr(rx);
	}
	/* The receive path queues under dreq_lock */
	scoped_guard(spinlock_irqsave, &ch->dreq_lock) {
		ch->bufs_gen++;
		for (i = 0; i < OBMF_DREQ_RESERVE; i++)
			recs[i]->gen = ch->bufs_gen;
		memcpy(ch->reserve, recs, sizeof(recs));
		ch->has_bufs = true;
	}
	return 0;
}

/*
 * A record still in use keeps its memory until it is done: it is freed
 * then (obmf_rec_free()). Sleeps.
 */
void obmf_ch_bufs_free(struct obmf_channel *ch)
{
	struct obmf_dreq_rec *recs[OBMF_DREQ_RESERVE];
	u8 *tx, *rx;

	scoped_guard(mutex, &ch->slot.lock) {
		tx = ch->tx_buf;
		ch->tx_buf = NULL;
		ch->tx_cap = 0;
		scoped_guard(spinlock_irqsave, &ch->slot.rx_lock) {
			rx = ch->slot.buf;
			ch->slot.buf = NULL;
			ch->slot.cap = 0;
		}
		scoped_guard(spinlock_irqsave, &ch->dreq_lock) {
			memcpy(recs, ch->reserve, sizeof(recs));
			memset(ch->reserve, 0, sizeof(ch->reserve));
			ch->has_bufs = false;
		}
	}
	obmf_recs_free(recs);
	kfree(rx);
	kfree(tx);
}

/*
 * A reserved record goes back to the reserve, unless the channel lost its
 * buffers since it was taken (an unbind, maybe a new enable): then it is
 * freed.
 */
static void obmf_rec_free(struct obmf_channel *ch, struct obmf_dreq_rec *rec)
{
	int i;

	ch->used--;
	if (rec->prealloc && ch->has_bufs && rec->gen == ch->bufs_gen) {
		for (i = 0; i < OBMF_DREQ_RESERVE; i++) {
			if (!ch->reserve[i]) {
				ch->reserve[i] = rec;
				return;
			}
		}
		/* More records out than taken: a double put */
		WARN_ON_ONCE(1);
		return;
	}
	kfree(rec);
}

void obmf_ch_free(struct obmf_channel *ch)
{
	struct obmf_dreq_rec *rec, *tmp;
	int i;

	if (!ch)
		return;
	list_for_each_entry_safe(rec, tmp, &ch->queue, node) {
		list_del(&rec->node);
		obmf_ch_count(ch, OBMF_CH_RX_DROPPED);
		obmf_rec_free(ch, rec);
	}
	list_for_each_entry_safe(rec, tmp, &ch->kept, node) {
		list_del(&rec->node);
		obmf_rec_free(ch, rec);
	}
	for (i = 0; i < OBMF_DREQ_RESERVE; i++)
		kfree(ch->reserve[i]);
	obmf_dialect_ch_free(ch);
	kfree(ch->slot.buf);
	kfree(ch->tx_buf);
	kfree(ch->config);
	fwnode_handle_put(ch->fwnode);
	mutex_destroy(&ch->ctl_lock);
	mutex_destroy(&ch->dispatch_lock);
	mutex_destroy(&ch->slot.lock);
	kfree(ch);
}

static int obmf_reply_status(struct obmf_channel *ch, int err)
{
	struct obmf_core *core = ch->core;

	obmf_ch_count(ch, OBMF_CH_STATUS_ERRORS);
	/* The device's own failure; every other status is an answer */
	if ((err == -EIO || err == -ECHRNG) && !obmf_core_discovering(core))
		obmf_report(core, core->dev, OBMF_EV_DEVICE_ERROR,
			    ch->info.number, ch->slot.status, 0);
	return err;
}

/*
 * Sets *@status, when given, to the status of the device's answer if the
 * status has an OBMF-ICP code
 */
static int obmf_reply(struct obmf_channel *ch, u8 cmd, void *resp,
		      size_t resp_cap, size_t *resp_len, u8 *status)
{
	struct obmf_slot *slot = &ch->slot;
	struct obmf_core *core = ch->core;
	u8 mask = obmf_echo_mask(ch->info.type);
	const u8 *body = slot->buf;
	size_t len = slot->len;
	int err;

	err = obmf_dialect_status_errno(ch);
	if (err)
		return obmf_reply_status(ch, err);
	if (status)
		*status = slot->status;
	if (slot->status)
		return obmf_reply_status(ch, obmf_status_errno(ch->info.type,
							       slot->status));
	if (obmf_is_mmio(ch->info.type)) {
		if (!obmf_mmio_strip(ch, cmd, &body, &len, resp_cap))
			goto proto;
	} else if (mask) {
		if (!len || (body[0] & mask) != (cmd & mask))
			goto proto;
		body++;
		len--;
	}
	/* For forward compatibility within a protocol version */
	if (len > resp_cap) {
		dev_dbg_ratelimited(core->dev,
				    "channel %u: %zu bytes, %zu used\n",
				    ch->info.number, len, resp_cap);
		len = resp_cap;
	}
	if (!resp_len && len != resp_cap)
		goto proto;
	if (len)
		memcpy(resp, body, len);
	if (resp_len)
		*resp_len = len;
	return 0;

proto:
	obmf_ch_count(ch, OBMF_CH_PROTOCOL_ERRORS);
	if (!obmf_core_discovering(core))
		obmf_report(core, core->dev, OBMF_EV_BAD_RESPONSE,
			    ch->info.number, slot->len, 0);
	else if (!ch->info.number)
		dev_dbg(core->dev,
			"channel 0: %zu bytes, %zu or %zu expected\n",
			slot->len, resp_cap, resp_cap + OBMF_MMIO_HEAD_LEN);
	return -EPROTO;
}

/*
 * A device that stops answering during a software unbind would hold every
 * function driver's remove for a timeout per request or answer: the first
 * timeout, or the first request refused on a channel held for a reply
 * that never came, or the end of a wait for that reply, stops the core
 * instead. One function driver's unbind leaves the core live, and each
 * of its requests ends on its own timeout. A live core starts nothing
 * here: a channel held for a reply that never comes refuses its requests
 * until that reply or a state edge ends the hold. For channel 0, which
 * has no reset of its own, that edge is on the host the unbind, a new
 * binding of the interface or a transport failure; the device sees only
 * a reset of the USB device or a replug, which also give the new
 * binding.
 */
static void obmf_core_timed_out(struct obmf_core *core)
{
	if (obmf_core_move(core, OBMF_UNBINDING, OBMF_STOPPING, -ENODEV))
		dev_warn(core->dev,
			 "no response during unbind, device stopped\n");
}

static unsigned int obmf_wait_ms(struct obmf_core *core,
				 unsigned int timeout_ms)
{
	unsigned int wait;

	wait = min(timeout_ms ?: OBMF_DEFAULT_TIMEOUT_MS, OBMF_MAX_TIMEOUT_MS);
	return max(wait, core->tp->resp_timeout_floor_ms);
}

/*
 * No request carries a tag (OBMF-ICP 1.0.0, Table 3) and the channel
 * carries one at a time (Table 1 #15): after a reply timeout the channel
 * is held, nothing is sent on it, until the late reply comes, which
 * answers only the request that timed out (obmf_ch_owed()), or a state
 * edge ends the hold (on the host only for the unbind and a transport
 * failure); no timer ends it. The next request waits up to @wait_ms for
 * that, then fails with -EBUSY. One that finds the core suspended fails
 * at once with the state's errno, the hold kept: it must not arm, as a
 * resume would let the late reply answer it.
 */
int obmf_slot_wait_late(struct obmf_core *core, struct obmf_slot *slot,
			unsigned int wait_ms)
{
	unsigned long end = jiffies + msecs_to_jiffies(wait_ms);
	long left;
	int ret;

	KUNIT_STATIC_STUB_REDIRECT(obmf_slot_wait_late, core, slot, wait_ms);

	for (;;) {
		scoped_guard(spinlock_irqsave, &slot->rx_lock) {
			if (!slot->held)
				return 0;
		}
		ret = obmf_state_errno(READ_ONCE(core->state));
		if (ret)
			return ret;
		left = (long)(end - jiffies);
		if (left <= 0)
			return -EBUSY;
		wait_for_completion_timeout(&slot->done, left);
	}
}

/* A request refused on a held channel: counted, one line per held period */
static void obmf_slot_refused(struct obmf_channel *ch)
{
	struct obmf_slot *slot = &ch->slot;
	bool tell;

	obmf_ch_count(ch, OBMF_CH_HELD_REFUSED);
	scoped_guard(spinlock_irqsave, &slot->rx_lock) {
		tell = slot->held && !slot->held_told;
		if (slot->held)
			slot->held_told = true;
	}
	if (tell && !obmf_core_discovering(ch->core))
		obmf_report(ch->core, ch->core->dev, OBMF_EV_CH_HELD,
			    ch->info.number, 0, 0);
	else if (tell)
		atomic_long_inc(&ch->core->events[OBMF_EV_CH_HELD]);
	/* The first refusal of a held period: obmf/state shows it */
	if (tell && !ch->info.number)
		obmf_core_signal(ch->core);
}

/*
 * Waits out a hold, under the slot lock, before a request is written to
 * tx_buf. A dialect's encode keeps what the decode of the reply needs,
 * and the late reply of a held channel is decoded with it; the encode
 * runs only after that. The hold is read under rx_lock, as the decode
 * runs under it, and none starts meanwhile: this caller holds the slot
 * lock.
 */
int obmf_slot_wait_hold(struct obmf_channel *ch, unsigned int timeout_ms)
{
	struct obmf_core *core = ch->core;
	int ret;

	ret = obmf_slot_wait_late(core, &ch->slot,
				  obmf_wait_ms(core, timeout_ms));
	if (ret == -EBUSY) {
		obmf_slot_refused(ch);
		/* An unbinding core stops; a live one keeps the hold */
		obmf_core_timed_out(core);
	}
	return ret;
}

/*
 * Arms the slot, sends the @len bytes in tx_buf and waits for the reply,
 * under the slot lock, the hold waited out (obmf_slot_wait_hold()).
 * Returns 0 with the reply in the slot.
 */
int obmf_slot_xfer(struct obmf_channel *ch, u8 cmd, size_t len,
		   unsigned int timeout_ms)
{
	struct obmf_core *core = ch->core;
	struct obmf_slot *slot = &ch->slot;
	unsigned int wait = obmf_wait_ms(core, timeout_ms);
	unsigned long deadline;
	int ret, state;
	long left;

	scoped_guard(spinlock_irqsave, &slot->rx_lock) {
		ret = obmf_state_errno(READ_ONCE(core->state));
		if (!ret) {
			slot->armed = true;
			slot->owed = false;
			slot->owed_got = false;
			slot->cmd = cmd;
			slot->err = 0;
			slot->len = 0;
			reinit_completion(&slot->done);
		}
	}
	if (ret)
		return ret;

	obmf_ch_count(ch, OBMF_CH_TX_REQUESTS);
	deadline = jiffies + msecs_to_jiffies(wait);
	ret = core->tp->ops->send(core->tp, ch->tx_buf, len, wait);
	if (ret) {
		scoped_guard(spinlock_irqsave, &slot->rx_lock)
			slot->armed = false;
		obmf_ch_count(ch, OBMF_CH_TX_ERRORS);
		if (ret == -ETIMEDOUT)
			obmf_core_timed_out(core);
		return ret;
	}

	left = max_t(long, (long)(deadline - jiffies), 1);
	if (!wait_for_completion_timeout(&slot->done, left)) {
		scoped_guard(spinlock_irqsave, &slot->rx_lock) {
			if (slot->armed) {
				slot->armed = false;
				slot->held = true;
				slot->held_told = false;
				slot->owed = true;
				obmf_dialect_hold(slot);
				ret = -ETIMEDOUT;
			}
		}
		if (ret) {
			obmf_ch_count(ch, OBMF_CH_TIMEOUTS);
			state = READ_ONCE(core->state);
			if (state == OBMF_LIVE || state == OBMF_QUIESCED)
				obmf_report(core, core->dev,
					    OBMF_EV_NO_RESPONSE,
					    ch->info.number, wait, 0);
			obmf_core_timed_out(core);
			return ret;
		}
	}
	/* Set under rx_lock; reported here, where the caller may sleep */
	if (slot->err == -EPROTO && !obmf_core_discovering(core))
		obmf_report(core, core->dev, OBMF_EV_BAD_RESPONSE,
			    ch->info.number, slot->len, 0);
	return slot->err;
}

/* Whether the unbind or the unplug has stopped the core */
static bool obmf_state_stops(int state)
{
	return state == OBMF_STOPPING || state == OBMF_STOPPED;
}

/**
 * obmf_ended - the errno of a request the stop failed
 * @core: the core
 * @began: the core had not stopped when the request began
 * @ret: what the request got, -ENODEV where the stop failed it
 *
 * Inside the core -ENODEV means stopped, whatever the request was doing
 * on its channel: waiting for its turn on the slot, for a held channel,
 * for its transfer or for its reply. A request that began before the
 * stop ended with it and gets -ESHUTDOWN; one that began after it is
 * refused with -ENODEV. Before the stop, a transport that finds the
 * device gone gives -ENODEV, kept: the unplug is known to the core only
 * when the disconnect stops it.
 *
 * Return: -ESHUTDOWN for such a request, else @ret.
 */
int obmf_ended(struct obmf_core *core, bool began, int ret)
{
	if (ret == -ENODEV && began && obmf_state_stops(READ_ONCE(core->state)))
		return -ESHUTDOWN;
	return ret;
}

/*
 * Whether a request beginning now begins before the stop; a request
 * stopped later is one that ended with it (obmf_ended())
 */
bool obmf_begins(struct obmf_core *core)
{
	return !obmf_state_stops(READ_ONCE(core->state));
}

/* Sets *@status, when given, as obmf_reply() does */
static int obmf_ch_request_one(struct obmf_channel *ch, u8 cmd, const void *req,
			       size_t req_len, void *resp, size_t resp_cap,
			       size_t *resp_len, unsigned int timeout_ms,
			       u8 *status)
{
	struct obmf_hdr *hdr;
	size_t plen = 1 + req_len;
	size_t len = OBMF_HDR_LEN + plen;
	int ret;

	guard(mutex)(&ch->slot.lock);
	/* Not enabled, or disabled at its driver's unbind */
	if (!ch->tx_buf)
		return -ENODEV;
	ret = obmf_slot_wait_hold(ch, timeout_ms);
	if (ret)
		return ret;

	hdr = (struct obmf_hdr *)ch->tx_buf;
	hdr->channel = ch->info.number;
	hdr->status = 0;
	hdr->size = cpu_to_le16(plen);
	ch->tx_buf[OBMF_HDR_LEN] = cmd;
	if (req_len)
		memcpy(ch->tx_buf + OBMF_HDR_LEN + 1, req, req_len);

	ret = obmf_dialect_encode_request(ch, &len);
	if (ret)
		return ret;

	ret = obmf_slot_xfer(ch, cmd, len, timeout_ms);
	if (ret)
		return ret;
	return obmf_reply(ch, cmd, resp, resp_cap, resp_len, status);
}

/* obmf_ch_request(), with *@status as obmf_ch_request_one() sets it */
static int obmf_ch_request_status(struct obmf_channel *ch, u8 cmd,
				  const void *req, size_t req_len, void *resp,
				  size_t resp_cap, size_t *resp_len,
				  unsigned int timeout_ms, u8 *status)
{
	struct obmf_core *core = ch->core;
	bool began;

	if (1 + req_len > ch->info.max_req)
		return -EMSGSIZE;

	CLASS(obmf_inflight, inflight)(core);
	if (!inflight)
		return -ENODEV;
	began = obmf_begins(core);
	return obmf_ended(core, began,
			  obmf_ch_request_one(ch, cmd, req, req_len, resp,
					      resp_cap, resp_len, timeout_ms,
					      status));
}

int obmf_ch_request(struct obmf_channel *ch, u8 cmd, const void *req,
		    size_t req_len, void *resp, size_t resp_cap,
		    size_t *resp_len, unsigned int timeout_ms)
{
	return obmf_ch_request_status(ch, cmd, req, req_len, resp, resp_cap,
				      resp_len, timeout_ms, NULL);
}

static int obmf_ch_owed_one(struct obmf_channel *ch, u8 cmd, void *resp,
			    size_t resp_cap, size_t *resp_len,
			    unsigned int timeout_ms)
{
	struct obmf_core *core = ch->core;
	struct obmf_slot *slot = &ch->slot;
	unsigned int wait = obmf_wait_ms(core, timeout_ms);
	bool got;
	int ret;

	guard(mutex)(&slot->lock);
	if (!ch->tx_buf)
		return -ENODEV;
	if (READ_ONCE(slot->held)) {
		ret = obmf_slot_wait_late(core, slot, wait);
		/* Suspended: the hold stays */
		if (ret && ret != -EBUSY)
			return ret;
		if (ret) {
			/* An unbinding core stops; a live one keeps the hold */
			obmf_core_timed_out(core);
			return -EINPROGRESS;
		}
	}
	/* No hold now, and none starts: this caller holds the slot mutex */
	scoped_guard(spinlock_irqsave, &slot->rx_lock) {
		got = slot->owed_got;
		ret = slot->owed && slot->cmd == cmd ? 0 : -ENOENT;
		slot->owed = false;
	}
	if (ret)
		return ret;
	/*
	 * The hold ended without the response: the device dropped it, or
	 * the stop ended the wait
	 */
	if (!got)
		return obmf_state_stops(READ_ONCE(core->state)) ? -ENODEV :
								  -ECONNRESET;
	/* Set under rx_lock; reported here, as obmf_slot_xfer() does */
	if (slot->err == -EPROTO && !obmf_core_discovering(core))
		obmf_report(core, core->dev, OBMF_EV_BAD_RESPONSE,
			    ch->info.number, slot->len, 0);
	return slot->err ?: obmf_reply(ch, cmd, resp, resp_cap, resp_len, NULL);
}

int obmf_ch_owed(struct obmf_channel *ch, u8 cmd, void *resp, size_t resp_cap,
		 size_t *resp_len, unsigned int timeout_ms)
{
	struct obmf_core *core = ch->core;
	bool began;

	CLASS(obmf_inflight, inflight)(core);
	if (!inflight)
		return -ENODEV;
	began = obmf_begins(core);
	return obmf_ended(core, began,
			  obmf_ch_owed_one(ch, cmd, resp, resp_cap, resp_len,
					   timeout_ms));
}

/**
 * obmf_request - send a request on the function device's channel and wait
 * @fdev: the function device
 * @cmd: payload byte 0
 * @req: payload after byte 0
 * @req_len: length of @req
 * @resp: response payload after the echo byte on types that echo, and
 *	after the MMIO head where the device sends one
 * @resp_cap: size of @resp; on MMIO the length of every response
 * @resp_len: length of the response, at most @resp_cap: a longer one is
 *	cut to @resp_cap; or NULL if it must be at least @resp_cap
 * @timeout_ms: response wait, 0 for the default, capped at
 *	%OBMF_MAX_TIMEOUT_MS
 *
 * After a response timeout the channel is held: the device still owes
 * that response, and nothing else is sent on the channel until it comes
 * or the device fails or goes; no timer ends the hold. The late response
 * answers no other request: obmf_request_owed() collects it. A request on
 * a held channel waits up to its own wait for the late response, then
 * fails with -EBUSY, nothing sent; if the response comes, the request is
 * sent with its full wait, so it can take up to twice @timeout_ms. A
 * request also waits for the one in flight on its channel, as the
 * channel carries one at a time. Beyond these, it waits for no other
 * channel's request: it ends within its own waits whatever the device
 * and the other channels do, also in its driver's unbind.
 *
 * Context: Sleeps.
 * Return: 0 when the device answers success, else:
 * * %-ETIMEDOUT - no response came in time, or the transfer of the
 *   request did not end in time; the device may have taken it
 * * %-ETIME - the device reports a timeout
 * * %-EPROTO - the response is malformed, or the device reports a bad I3C
 *   CCC reply
 * * %-EMSGSIZE - the request is above the channel's or the transport's
 *   limit, or the device does not support its size
 * * %-EINVAL - the device's wire protocol cannot carry the request, or
 *   the device refuses its index, address, size or alignment
 * * %-EOPNOTSUPP - the wire protocol has no form for the command, or the
 *   device does not support it
 * * %-EBUSY - the device or the bus behind the channel is busy, or the
 *   channel is held: an earlier request's response is still owed
 * * %-EAGAIN - the device is suspended, or the device lost the I2C or I3C
 *   arbitration
 * * %-ENXIO - the I2C target did not acknowledge
 * * %-EPERM - the device refuses the GPIO operation on the line
 * * %-EACCES - the device denies the access
 * * %-EROFS - the memory device is write protected
 * * %-ECHRNG - the device does not know the channel
 * * %-EIO - the device answers Invalid, Permanent Error or a status with
 *   no errno above; the transfer of the request failed, and the device may
 *   have taken it; or a transport error stopped the device
 * * %-EPIPE - the transport's OUT endpoint is halted, until the halt is
 *   cleared: the request was not sent; or its transfer stalled, and the
 *   device may have taken it
 * * %-ENOMEM - no memory for the transfer
 * * %-ESHUTDOWN - the unbind of the interface or the unplug stopped the
 *   device while the request was in progress, or the transfer of the
 *   request was ended as the device went
 * * %-ENODEV - the device was gone or being removed when the request
 *   began, or the transport found it gone before the unbind ran, or the
 *   channel is not enabled (before devm_obmf_enable(), after the
 *   driver's unbind)
 */
int obmf_request(struct obmf_fdev *fdev, u8 cmd, const void *req,
		 size_t req_len, void *resp, size_t resp_cap, size_t *resp_len,
		 unsigned int timeout_ms)
{
	return obmf_ch_request(fdev->ch, cmd, req, req_len, resp, resp_cap,
			       resp_len, timeout_ms);
}
EXPORT_SYMBOL_NS_GPL(obmf_request, "OBMF");

/**
 * obmf_request_status - obmf_request(), with the status the device answered
 * @fdev: the function device
 * @cmd: as for obmf_request()
 * @req: as for obmf_request()
 * @req_len: as for obmf_request()
 * @resp: as for obmf_request()
 * @resp_cap: as for obmf_request()
 * @resp_len: as for obmf_request()
 * @timeout_ms: as for obmf_request()
 * @status: the status byte of the device's answer (OBMF-ICP 1.0.0, Table 4
 *	and the channel type's own table), 0 for success; also 0 when the
 *	device sent no answer to this request, or one whose status has no
 *	OBMF-ICP code
 *
 * For a driver that acts on one status rather than on its errno, which
 * other events give too: a generic Request timeout and a channel type's
 * own timeout both end in -ETIME; a generic busy channel, a channel
 * type's busy status and a request refused on a held channel all end in
 * -EBUSY.
 *
 * Context: Sleeps.
 * Return: as obmf_request().
 */
int obmf_request_status(struct obmf_fdev *fdev, u8 cmd, const void *req,
			size_t req_len, void *resp, size_t resp_cap,
			size_t *resp_len, unsigned int timeout_ms, u8 *status)
{
	*status = 0;
	return obmf_ch_request_status(fdev->ch, cmd, req, req_len, resp,
				      resp_cap, resp_len, timeout_ms, status);
}
EXPORT_SYMBOL_NS_GPL(obmf_request_status, "OBMF");

/**
 * obmf_request_owed - wait for the late response to a request that timed out
 * @fdev: the function device
 * @cmd: payload byte 0 of the request that timed out
 * @resp: as for obmf_request()
 * @resp_cap: as for obmf_request()
 * @resp_len: as for obmf_request()
 * @timeout_ms: how long to wait, 0 for the default, capped at
 *	%OBMF_MAX_TIMEOUT_MS
 *
 * After obmf_request() fails with -ETIMEDOUT the device may still act on
 * the request and answer it late. This waits for that response, without
 * sending, as long as no other request was sent on the channel since.
 * A wire request's late reply stays in the slot as received; this parses
 * it as a response to @cmd and does not return it raw.
 *
 * Context: Sleeps.
 * Return: what obmf_request() returns for the response when it comes;
 * else:
 * * %-EINPROGRESS - the response is still owed; call again
 * * %-ECONNRESET - the device failed before it answered: the request is
 *   lost
 * * %-ESHUTDOWN - the unbind of the interface or the unplug stopped the
 *   device during the wait: the request is lost
 * * %-ENOENT - no response to @cmd is owed
 * * %-EAGAIN - the device is suspended; the response is still owed
 * * %-ENODEV - the device was gone or being removed when the call began,
 *   or the channel is not enabled
 */
int obmf_request_owed(struct obmf_fdev *fdev, u8 cmd, void *resp,
		      size_t resp_cap, size_t *resp_len,
		      unsigned int timeout_ms)
{
	return obmf_ch_owed(fdev->ch, cmd, resp, resp_cap, resp_len,
			    timeout_ms);
}
EXPORT_SYMBOL_NS_GPL(obmf_request_owed, "OBMF");

/*
 * A response with no request waiting is late. The one a held channel
 * owes ends the hold and stays in the slot for the request that timed
 * out (obmf_ch_owed()); it answers no other request.
 */
static void obmf_rx_response(struct obmf_channel *ch, u8 status, const u8 *data,
			     size_t len)
{
	struct obmf_slot *slot = &ch->slot;
	bool owed;

	guard(spinlock_irqsave)(&slot->rx_lock);
	owed = !slot->armed && slot->held;
	if (!slot->armed) {
		obmf_ch_count(ch, OBMF_CH_RX_LATE);
		dev_dbg_ratelimited(ch->core->dev,
				    "channel %u: late response\n",
				    ch->info.number);
		if (!owed)
			return;
		slot->err = 0;
	}
	/* The channel reset's answer: device requests after it are new */
	if (!owed && !ch->info.number && ch->core->reset_clear &&
	    slot->cmd == OBMF_MMIO_SHORT_WRITE) {
		WRITE_ONCE(ch->core->reset_clear->reset_drop, false);
		ch->core->reset_clear = NULL;
	}
	slot->armed = false;
	slot->status = status;
	slot->len = len;
	if (len > slot->cap) {
		slot->err = -EPROTO;
		obmf_ch_count(ch, OBMF_CH_PROTOCOL_ERRORS);
	} else {
		memcpy(slot->buf, data, len);
	}
	if (owed) {
		slot->owed_got = true;
		obmf_slot_late(slot);
		return;
	}
	obmf_ch_count(ch, OBMF_CH_RX_RESPONSES);
	complete(&slot->done);
}

/* OBMF-ICP 1.0.0, 5.5.2, Table 23 */
#define OBMF_SERIAL_RESP_NACK BIT(0)

static bool obmf_answer_due(const struct obmf_channel *ch, u8 cmd)
{
	return !(ch->info.type == OBMF_TYPE_GPIO &&
		 cmd == OBMF_GPIO_INTERRUPT_NOTIFY_DATAGRAM);
}

/* Shortest well-formed device request payload per type */
bool obmf_dreq_len_ok(const struct obmf_channel *ch, const u8 *data, size_t len)
{
	u16 count;

	if (!len)
		return false;
	/* OBMF-ICP 1.0.0, 5.12.1, Table 61: Command, Address, Data Size */
	if (ch->info.type == OBMF_TYPE_MEMDEV)
		return len >= 1 + sizeof(struct obmf_memdev_req);
	if (ch->info.type != OBMF_TYPE_SERIAL)
		return true;
	/* OBMF-ICP 1.0.0, 5.5.1, Table 22 */
	if (len < 3)
		return false;
	count = get_unaligned_le16(data + 1);
	if (count > len - 3)
		return false;
	if (len > 3 + count)
		dev_dbg_ratelimited(ch->core->dev,
				    "channel %u: %zu bytes past the count\n",
				    ch->info.number, len - 3 - count);
	return true;
}

/* Ends the failed reset mark of @ch, if any; returns whether it did */
static bool obmf_ch_answered(struct obmf_channel *ch)
{
	guard(spinlock_irqsave)(&ch->dreq_lock);
	return obmf_ch_mark_reset(ch, false);
}

static int obmf_answer_xmit(struct obmf_channel *ch, u8 cmd, u8 status,
			    const void *data, size_t len)
{
	struct obmf_core *core = ch->core;
	struct obmf_transport *tp = core->tp;
	bool echo = obmf_echo_mask(ch->info.type);
	size_t plen = len + echo;
	size_t mlen = OBMF_HDR_LEN + plen;
	struct obmf_hdr *hdr;
	int state, ret;

	/* Table 65: an answer is a Response */
	if (plen > ch->info.max_answer)
		return -EMSGSIZE;
	/*
	 * No answer starts once the core stops: the channel works run until
	 * after the transport's stop. One that passed this check just before
	 * reaches the transport, which refuses it.
	 */
	state = READ_ONCE(core->state);
	if (state == OBMF_STOPPING || state == OBMF_STOPPED)
		return -ENODEV;

	u8 *msg __free(kfree) = kmalloc(mlen, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;
	hdr = (struct obmf_hdr *)msg;
	hdr->channel = ch->info.number;
	hdr->status = OBMF_HDR_RQRESP | (status & OBMF_HDR_STATUS);
	hdr->size = cpu_to_le16(plen);
	if (echo)
		msg[OBMF_HDR_LEN] = cmd;
	if (len)
		memcpy(msg + OBMF_HDR_LEN + echo, data, len);

	ret = obmf_dialect_encode_answer(ch, msg, &mlen);
	if (ret || !mlen)
		return ret;

	ret = tp->ops->send(tp, msg, mlen, OBMF_DEFAULT_TIMEOUT_MS);
	if (ret == -ETIMEDOUT) {
		obmf_core_timed_out(core);
	} else if (!ret) {
		obmf_ch_count(ch, OBMF_CH_TX_ANSWERS);
		/* The device took an answer: it waits for none since a reset */
		if (obmf_ch_answered(ch))
			obmf_core_signal(core);
	}
	return ret;
}

static unsigned long obmf_ch_discard(struct obmf_channel *ch);

/*
 * A memory device's channel is reset alone after a lost answer, by its
 * CHANNEL_RESET (OBMF-ICP 1.0.0, 5.15, Table 65), which keeps the other
 * channels running. Errata 1 (3 Dec 2026), Issue 7, says the reset
 * drops the request the device waits for: "Channel reset is expected to
 * drop all pending requests and responses". The 1.0.0 text does not say
 * so; the host assumes the same of a 1.0.0 device.
 * In the 1.0.0 layout only where the host switches the channel on and
 * off, since the reset write carries CHANNEL_ENABLE, which on any other
 * channel is the device's. In the Errata 1 layout the reset write
 * carries no enable, so a channel the device switches is reset too after
 * a lost answer, which shows the device had it enabled: "Reset, clear
 * errors, recovery, etc. are available anytime via CHANNEL_CONTROL [...]
 * while the channel is enabled" (5.15, runtime step 5).
 */
static bool obmf_ch_resets_alone(struct obmf_channel *ch)
{
	return ch->info.type == OBMF_TYPE_MEMDEV &&
	       obmf_ch_switched(ch->core, ch->info.type, ch->info.role);
}

/*
 * From the lost answer on, device requests on @ch are dropped: one the
 * device sent before it takes the reset reaches the host before the
 * reset's answer and must not be answered after it
 */
static void obmf_ch_reset_due(struct obmf_channel *ch)
{
	bool due;

	scoped_guard(spinlock_irqsave, &ch->dreq_lock) {
		due = ch->reset_due;
		ch->reset_due = true;
		ch->reset_drop = true;
	}
	if (!due)
		queue_work(ch->core->wq, &ch->reset_work);
}

/* CHANNEL_STATUS as a channel reset last read it, every bit of its width */
struct obmf_ch_reset_read {
	struct obmf_channel *ch;
	u16 status;
};

/* One read of CHANNEL_STATUS, kept in @r; the bytes above it are not read */
static int obmf_ch_reset_read(struct obmf_ch_reset_read *r)
{
	struct obmf_channel *ch = r->ch;
	u8 st[OBMF_CH_STATUS_LEN];
	int ret;

	ret = obmf_ctrl_read(ch->core, obmf_ch_reg_addr(ch, OBMF_CH_REG_STATUS),
			     st, sizeof(st));
	if (ret)
		return ret;
	r->status = st[0];
	if (sizeof(st) > 1)
		r->status |= st[sizeof(st) - 1] << 8;
	return 0;
}

/*
 * Writes CHANNEL_RESET, in the 1.0.0 layout with CHANNEL_ENABLE @on: one
 * register, so the write also switches the channel (Table 65). In
 * Errata 1 (3 Dec 2026), Issue 7, Table 65, CHANNEL_ENABLE is a latch the reset
 * clears ("self-clearing after apply or reset"), and the reset
 * reapplies "the channel configuration from its persistent values (or
 * default values if no persistent configuration exists)": the write is
 * CHANNEL_RESET alone, and never carries APPLY_CONFIGURATION. Its answer
 * ends the drop of device requests in the receive path, in order with
 * them: those after it are new. Under the channel's ctl_lock, in order
 * with the switches, the record of the switch kept as obmf_ch_apply()
 * keeps it in the 1.0.0 layout. The reset clears what another party left
 * pending in the register (Errata 1, Issue 7, Table 65), so a
 * deferred switch checks the device again at its next call. Whether it
 * ends an apply in progress the text does not say: an apply of the
 * host's own stays its own until a read shows it complete.
 * CHANNEL_STATUS is read first, into @r: a RESET_DONE an earlier reset
 * set after its wait ended is cleared by the read, so the wait sees this
 * reset's own. *@sent is set once the write is submitted, answered or
 * not: the device may have taken it.
 *
 * Each register is read or written whole, little endian: Errata 1 (3 Dec 2026)
 * widens both to 2 bytes, whose high byte the host writes 0 ("Reserved. Read as
 * 0, write as 0", Issue 7).
 */
static int obmf_ch_reset_send(struct obmf_channel *ch, bool on,
			      struct obmf_ch_reset_read *r, bool *sent)
{
	bool v100 = IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0);
	struct obmf_core *core = ch->core;
	struct obmf_slot *slot0 = &core->ch0->slot;
	u32 addr = obmf_ch_reg_addr(ch, OBMF_CH_REG_CONTROL);
	u8 val[OBMF_CH_CONTROL_LEN] = { OBMF_CH_CONTROL_RESET |
					(v100 && on ? OBMF_CH_CONTROL_ENABLE :
						      0) };
	int ret;

	lockdep_assert_held(&ch->ctl_lock);
	*sent = false;
	guard(mutex)(&core->ch0_lock);
	ret = obmf_ch_reset_read(r);
	if (ret)
		return ret;
	if (v100 && on)
		WRITE_ONCE(ch->may_be_on, true);
	ch->deferring = false;
	ch->own_reset = false;
	scoped_guard(spinlock_irqsave, &slot0->rx_lock)
		core->reset_clear = ch;
	*sent = true;
	ret = obmf_ctrl_write(core, addr, val, sizeof(val));
	scoped_guard(spinlock_irqsave, &slot0->rx_lock)
		core->reset_clear = NULL;
	if (v100 && !on && !ret)
		WRITE_ONCE(ch->may_be_on, false);
	return ret;
}

/*
 * CHANNEL_RESET_DONE, cleared when read, within OBMF_CH_RESET_MS; the
 * last CHANNEL_STATUS read is kept in @r
 */
static int obmf_ch_reset_wait(struct obmf_ch_reset_read *r)
{
	int ret, err;

	err = read_poll_timeout(obmf_ch_reset_read, ret,
				ret || r->status & OBMF_CH_STATUS_RESET_DONE,
				OBMF_CH_RESET_POLL_MS * USEC_PER_MSEC,
				OBMF_CH_RESET_MS * USEC_PER_MSEC, false, r);
	return ret ?: err;
}

/*
 * Errata 1 (3 Dec 2026): the rest of a channel reset whose write was submitted
 * (@ret its result): the wait for CHANNEL_RESET_DONE, then what the last
 * CHANNEL_STATUS read says of the channel. Once the device confirmed the
 * reset, its CHANNEL_ENABLED is the record of the switch, and its
 * RUNTIME_CONFIG_SUPPORTED says again who switches the channel, as
 * discovery would. A reset not seen done may or may not have been taken,
 * and that read may precede it: it may only set the record
 * (CHANNEL_ENABLED 1) and give the switching to the device
 * (RUNTIME_CONFIG_SUPPORTED 0), and a CHANNEL_RESET the register still
 * reads 1 is taken for this reset's until it clears (obmf_ch_apply()).
 * Under the channel's ctl_lock, held across the wait, so that no switch
 * reads CHANNEL_STATUS, which clears RESET_DONE, meanwhile. With the read
 * and the write, at most three channel 0 exchanges, each bounded by its
 * own wait, and the wait of up to OBMF_CH_RESET_MS, which can overrun by
 * one exchange.
 */
static int obmf_ch_reset_done(struct obmf_channel *ch, int ret,
			      struct obmf_ch_reset_read *r, bool sent)
{
	bool dev;
	u16 st;

	lockdep_assert_held(&ch->ctl_lock);
	if (!sent)
		return ret;
	if (!ret)
		ret = obmf_ch_reset_wait(r);
	st = r->status;
	dev = !(st & OBMF_CH_STATUS_RUNTIME_SUPPORTED);
	if (!ret) {
		WRITE_ONCE(ch->may_be_on, st & OBMF_CH_STATUS_ENABLED);
		obmf_ch_set_dev_switched(ch, dev);
		return 0;
	}
	ch->own_reset = true;
	if (st & OBMF_CH_STATUS_ENABLED)
		WRITE_ONCE(ch->may_be_on, true);
	if (dev)
		obmf_ch_set_dev_switched(ch, true);
	return ret;
}

/**
 * obmf_fdev_reset - reset the channel by its CHANNEL_RESET
 * @fdev: the function device
 * @on: in the 1.0.0 layout, the CHANNEL_ENABLE to write with it, as the
 *	driver holds it
 * @sent: set when the write was submitted, answered or not; false when
 *	the reset failed before it, nothing written
 *
 * From the driver's channel_reset operation only, under the driver's
 * lock that orders its switches of the channel. In the 1.0.0 layout
 * CHANNEL_ENABLE is in the register CHANNEL_RESET is written to
 * (OBMF-ICP 1.0.0, 5.15, Table 65), so the write keeps the channel on
 * with @on true, and switches it off otherwise; the core waits for
 * CHANNEL_RESET_DONE after the operation. In the Errata 1 layout
 * (obmf_fdev_reset_keeps_enable() false) the write is CHANNEL_RESET
 * alone, which leaves the channel as the device's persistent or default
 * configuration has it, and the call waits for CHANNEL_RESET_DONE
 * itself: a driver that keeps the channel on switches it on again with
 * obmf_fdev_switch() after a reset whose write was sent, whatever the
 * result, as the device may have taken it. Sleeps.
 *
 * Return: 0 once the device answered the write (in the Errata 1 layout,
 * once it confirmed the reset), -EINVAL outside that operation, or the
 * errno of the channel 0 exchange that failed: the read of
 * CHANNEL_STATUS before the write, the write, or in the Errata 1 layout
 * a read of the wait, which gives -ETIMEDOUT if the device did not
 * confirm the reset in time.
 */
int obmf_fdev_reset(struct obmf_fdev *fdev, bool on, bool *sent)
{
	struct obmf_channel *ch = fdev->ch;
	struct obmf_ch_reset_read r = { .ch = ch };
	int ret;

	*sent = false;
	/* The drop and the wait for RESET_DONE are that reset's */
	if (WARN_ON_ONCE(current_work() != &ch->reset_work))
		return -EINVAL;
	guard(mutex)(&ch->ctl_lock);
	ret = obmf_ch_reset_send(ch, on, &r, sent);
	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		return ret;
	return obmf_ch_reset_done(ch, ret, &r, *sent);
}
EXPORT_SYMBOL_NS_GPL(obmf_fdev_reset, "OBMF");

/**
 * obmf_fdev_reset_keeps_enable - whether a channel reset keeps it on
 * @fdev: the function device
 *
 * Return: true in the 1.0.0 layout, where obmf_fdev_reset() writes
 * CHANNEL_ENABLE with CHANNEL_RESET; false in the Errata 1 layout, where
 * the reset leaves the channel as the device's persistent or default
 * configuration has it, and a driver that keeps the channel on switches
 * it on again.
 */
bool obmf_fdev_reset_keeps_enable(struct obmf_fdev *fdev)
{
	return IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0);
}
EXPORT_SYMBOL_NS_GPL(obmf_fdev_reset_keeps_enable, "OBMF");

/*
 * An answer the device asked for did not go out: it keeps waiting for it,
 * one request outstanding on the channel, and nothing it gets later can
 * be told apart from that answer. A memory device's channel the device
 * consumes is reset alone, after each such answer (obmf_ch_resets_alone());
 * a channel reset already due or running is not queued again. On any other
 * channel the answer stays lost, reported and counted by the caller, and
 * the device may hold the channel until a reset of the USB device or a
 * replug; the host's unbind and bind reset nothing on it. Any context
 * that may sleep; maybe under the channel's dispatch_lock.
 */
static void obmf_core_answer_lost(struct obmf_channel *ch)
{
	int state = READ_ONCE(ch->core->state);

	/* Discovery, the unbind and a stopped core reset nothing */
	if (state != OBMF_LIVE && state != OBMF_QUIESCED)
		return;
	if (obmf_ch_resets_alone(ch))
		obmf_ch_reset_due(ch);
}

#if IS_ENABLED(CONFIG_OBMF_KUNIT_TEST)
void (*obmf_core_kunit_ch_reset_start_hook)(struct obmf_core *core);
void (*obmf_core_kunit_unbind_hook)(struct obmf_core *core);
void (*obmf_core_kunit_ch_reset_hook)(struct obmf_channel *ch);
void (*obmf_core_kunit_ch_reset_op_hook)(struct obmf_channel *ch);
void (*obmf_core_kunit_ch_reset_core_hook)(struct obmf_channel *ch);

static void obmf_core_kunit_ch_reset_start_point(struct obmf_core *core)
{
	void (*fn)(struct obmf_core *core) =
		READ_ONCE(obmf_core_kunit_ch_reset_start_hook);

	if (fn)
		fn(core);
}

static void obmf_core_kunit_unbind_point(struct obmf_core *core)
{
	void (*fn)(struct obmf_core *core) =
		READ_ONCE(obmf_core_kunit_unbind_hook);

	if (fn)
		fn(core);
}

static void obmf_ch_kunit_reset_point(struct obmf_channel *ch)
{
	void (*fn)(struct obmf_channel *ch) =
		READ_ONCE(obmf_core_kunit_ch_reset_hook);

	if (fn)
		fn(ch);
}

static void obmf_ch_kunit_reset_op_point(struct obmf_channel *ch)
{
	void (*fn)(struct obmf_channel *ch) =
		READ_ONCE(obmf_core_kunit_ch_reset_op_hook);

	if (fn)
		fn(ch);
}

static void obmf_ch_kunit_reset_core_point(struct obmf_channel *ch)
{
	void (*fn)(struct obmf_channel *ch) =
		READ_ONCE(obmf_core_kunit_ch_reset_core_hook);

	if (fn)
		fn(ch);
}
#else
static inline void obmf_core_kunit_ch_reset_start_point(struct obmf_core *core)
{
}

static inline void obmf_core_kunit_unbind_point(struct obmf_core *core)
{
}

static inline void obmf_ch_kunit_reset_point(struct obmf_channel *ch)
{
}

static inline void obmf_ch_kunit_reset_op_point(struct obmf_channel *ch)
{
}

static inline void obmf_ch_kunit_reset_core_point(struct obmf_channel *ch)
{
}
#endif

/*
 * The CHANNEL_RESET write: the published driver's channel_reset
 * operation where it has one, which writes it under its own lock with
 * CHANNEL_ENABLE as it holds it in the 1.0.0 layout; the core's own
 * otherwise, ENABLE clear. The core's own write is made under
 * dispatch_lock, which a publish takes to set the operations: it reaches
 * the device before the driver that publishes can switch the channel on.
 * In the Errata 1 layout the wait for RESET_DONE follows under the
 * channel's ctl_lock alone, taken before dispatch_lock is released
 * (explicit calls: the two locks are released in that order), so the
 * request work, which takes dispatch_lock, is not held up by it, and a
 * publish's switch waits for the reset whole on ctl_lock. The operation
 * is called without dispatch_lock: it takes the driver's lock, whose
 * holder may wait for the request work, which takes dispatch_lock. The
 * unpublish waits for this work, so the driver stays for the call.
 */
static int obmf_ch_reset_issue(struct obmf_channel *ch)
{
	struct obmf_ch_reset_read r = { .ch = ch };
	int (*reset)(struct obmf_fdev *fdev);
	struct obmf_fdev *fdev;
	bool sent;
	int ret;

	mutex_lock(&ch->dispatch_lock);
	if (ch->ops && ch->ops->channel_reset) {
		reset = ch->ops->channel_reset;
		fdev = ch->publisher;
		mutex_unlock(&ch->dispatch_lock);
		obmf_ch_kunit_reset_op_point(ch);
		return reset(fdev);
	}
	obmf_ch_kunit_reset_core_point(ch);
	mutex_lock(&ch->ctl_lock);
	ret = obmf_ch_reset_send(ch, false, &r, &sent);
	mutex_unlock(&ch->dispatch_lock);
	if (!IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		ret = obmf_ch_reset_done(ch, ret, &r, sent);
	mutex_unlock(&ch->ctl_lock);
	return ret;
}

/*
 * The channel reset: the channel's request work stopped, device requests
 * dropped from here to the reset write's answer, and the requests read
 * on it and not answered dropped, as the device drops them; then
 * CHANNEL_RESET, written by the driver where it does its own, its
 * RESET_DONE (in the Errata 1 layout waited for within the write's call,
 * after which a driver switches its channel on again), and the request
 * work again. A suspend meanwhile fails the next step: the step in
 * flight ends at its answer or its timeout, then the resume runs the
 * reset again, whole. A reset the device does not confirm is reported
 * and the channel served as it is, CHANNEL_ENABLE as written in the
 * 1.0.0 layout, as the driver switches it in Errata 1: no wider reset
 * follows, which is the platform's to make.
 */
static void obmf_ch_reset_work(struct work_struct *work)
{
	struct obmf_channel *ch =
		container_of(work, struct obmf_channel, reset_work);
	struct obmf_ch_reset_read r = { .ch = ch };
	struct obmf_core *core = ch->core;
	unsigned long n;
	bool changed;
	int ret;

	obmf_core_kunit_ch_reset_start_point(core);
	/* Pairs with obmf_core_unbind(): a gone device gets no reset */
	if (READ_ONCE(core->state) != OBMF_LIVE ||
	    test_bit(OBMF_RESET_GONE, &core->reset_flags))
		return;
	disable_work_sync(&ch->work);
	/* Again for a run after a suspend, whose first write was answered */
	scoped_guard(spinlock_irqsave, &ch->dreq_lock)
		ch->reset_drop = true;
	n = obmf_ch_discard(ch);
	ret = obmf_ch_reset_issue(ch);
	if (!ret && IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		ret = obmf_ch_reset_wait(&r);
	/* The resume settles it */
	if (ret && obmf_state_errno(READ_ONCE(core->state))) {
		enable_and_queue_work(core->wq, &ch->work);
		return;
	}
	/*
	 * Settled before the request work runs again: an answer lost from
	 * then on is a trigger of its own, and one sent from then on ends a
	 * failure this reset records
	 */
	scoped_guard(spinlock_irqsave, &ch->dreq_lock) {
		ch->reset_due = false;
		changed = obmf_ch_mark_reset(ch, ret);
	}
	if (changed)
		obmf_core_signal(core);
	enable_and_queue_work(core->wq, &ch->work);
	obmf_ch_kunit_reset_point(ch);
	if (!ret) {
		obmf_ch_count(ch, OBMF_CH_RESETS);
		obmf_report(core, core->dev, OBMF_EV_CH_RESET, ch->info.number,
			    n, 0);
		return;
	}
	/* Not bounded, as every lost answer resets the channel: rate-limited */
	obmf_report(core, core->dev, OBMF_EV_CH_RESET_FAILED, ch->info.number,
		    ret, 0);
	scoped_guard(spinlock_irqsave, &ch->dreq_lock)
		ch->reset_drop = false;
	/* The request work runs after each clear: it leaves while dropping */
	queue_work(core->wq, &ch->work);
}

/*
 * No caller can act on a failure: report every one but the device's end,
 * before the answer (-ENODEV) or during it (-ESHUTDOWN)
 */
static int obmf_send_answer(struct obmf_channel *ch, u8 cmd, u8 status,
			    const void *data, size_t len)
{
	int ret = obmf_answer_xmit(ch, cmd, status, data, len);

	if (ret && ret != -ENODEV && ret != -ESHUTDOWN) {
		obmf_ch_count(ch, OBMF_CH_TX_ERRORS);
		obmf_report(ch->core, ch->core->dev, OBMF_EV_ANSWER_NOT_SENT,
			    ch->info.number, ret, 0);
		obmf_core_answer_lost(ch);
	}
	return ret;
}

/*
 * The answer for a device request no driver takes: a serial write is
 * refused with nothing accepted, a GPIO interrupt is acknowledged, a GPIO
 * command the device may not send is invalid (Table 16: a Producer
 * requests interrupts only; Table 18: commands 6 to 0xff are reserved),
 * as is any request on a memory device the device produces (Table 59: the
 * Producer is never the Requester), and everything else is answered busy.
 */
static void obmf_default_answer(struct obmf_channel *ch, u8 cmd)
{
	static const u8 serial_nack[3] = { OBMF_SERIAL_RESP_NACK, 0, 0 };
	u8 status = OBMF_STATUS_BUSY;
	const void *body = NULL;
	size_t len = 0;

	switch (ch->info.type) {
	case OBMF_TYPE_SERIAL:
		status = OBMF_STATUS_SUCCESS;
		body = serial_nack;
		len = sizeof(serial_nack);
		break;
	case OBMF_TYPE_GPIO:
		if (cmd == OBMF_GPIO_INTERRUPT_NOTIFY)
			status = OBMF_STATUS_SUCCESS;
		else if (cmd > OBMF_GPIO_INTERRUPT_NOTIFY_DATAGRAM ||
			 ch->info.role == OBMF_ROLE_PRODUCER)
			status = OBMF_STATUS_INVALID;
		break;
	case OBMF_TYPE_MEMDEV:
		if (ch->info.role == OBMF_ROLE_PRODUCER)
			status = OBMF_STATUS_INVALID;
		break;
	}
	obmf_ch_count(ch, OBMF_CH_DEFAULT_ANSWERS);
	obmf_send_answer(ch, cmd, status, body, len);
}

/*
 * The answer for a device request above the channel's request limit:
 * OBMF-ICP 1.0.0, 5.2, Table 4: "Request size not supported"; 5.12,
 * Table 60: "Unsupported transaction size" on a memory device
 */
static void obmf_size_answer(struct obmf_channel *ch, u8 cmd)
{
	u8 status = OBMF_STATUS_SIZE_UNSUPPORTED;

	if (ch->info.type == OBMF_TYPE_MEMDEV)
		status = OBMF_STATUS_MEMDEV_SIZE_UNSUPPORTED;
	obmf_ch_count(ch, OBMF_CH_DEFAULT_ANSWERS);
	obmf_send_answer(ch, cmd, status, NULL, 0);
}

/*
 * The answer for a device request that could not be decoded: invalid,
 * with no body past an echo, which unlike a NACK does not ask for the
 * request again, as a device that keeps a NACKed request may send it
 */
static void obmf_invalid_answer(struct obmf_channel *ch)
{
	obmf_ch_count(ch, OBMF_CH_DEFAULT_ANSWERS);
	obmf_send_answer(ch, 0, OBMF_STATUS_INVALID, NULL, 0);
}

static void obmf_rec_put(struct obmf_channel *ch, struct obmf_dreq_rec *rec)
{
	guard(spinlock_irqsave)(&ch->dreq_lock);
	if (!rec->prealloc)
		ch->queued--;
	obmf_rec_free(ch, rec);
}

static struct obmf_dreq_rec *obmf_rec_get(struct obmf_channel *ch, bool due,
					  size_t len)
{
	struct obmf_dreq_rec *rec = NULL;
	int i;

	for (i = 0; due && i < OBMF_DREQ_RESERVE; i++) {
		if (ch->reserve[i] && ch->reserve[i]->cap >= len) {
			rec = ch->reserve[i];
			ch->reserve[i] = NULL;
			return rec;
		}
	}
	if (ch->queued < OBMF_DREQ_QUEUE_MAX) {
		rec = kmalloc_flex(*rec, buf, len, GFP_ATOMIC);
		if (rec) {
			rec->cap = len;
			rec->prealloc = false;
			ch->queued++;
			return rec;
		}
	}
	for (i = 0; !due && i < OBMF_DREQ_RESERVE; i++) {
		if (ch->reserve[i] && ch->reserve[i]->cap >= len) {
			rec = ch->reserve[i];
			ch->reserve[i] = NULL;
			return rec;
		}
	}
	return NULL;
}

/*
 * Queues a device request, or owes its answer and returns false when the
 * queue is full; @due tells whether it waits for one; under dreq_lock.
 * On a channel without its buffers only the command byte is kept, for
 * the default answer, as for a request above the channel's request
 * limit, for its refusal.
 */
bool obmf_dreq_add(struct obmf_channel *ch, const u8 *data, size_t len,
		   bool *due)
{
	bool too_large = len > ch->dreq_cap;
	bool bare = !ch->has_bufs || too_large;
	size_t keep = bare ? 0 : len - 1;
	struct obmf_dreq_rec *rec;

	*due = obmf_answer_due(ch, data[0]);
	rec = obmf_rec_get(ch, *due, keep);
	if (rec) {
		rec->bare = bare;
		rec->too_large = too_large;
		rec->kept = false;
		rec->discarded = false;
		rec->done = false;
		rec->dreq.cmd = data[0];
		rec->dreq.answer_due = *due;
		rec->dreq.data = rec->buf;
		rec->dreq.len = keep;
		memcpy(rec->buf, data + 1, keep);
		list_add_tail(&rec->node, &ch->queue);
		if (++ch->used >
		    atomic_long_read(&ch->cnt[OBMF_CH_DREQ_MAX_DEPTH]))
			atomic_long_set(&ch->cnt[OBMF_CH_DREQ_MAX_DEPTH],
					ch->used);
		return true;
	}
	if (*due) {
		ch->owed++;
		ch->owed_cmd = data[0];
	}
	return false;
}

/* Counts and reports a dropped device request; not under dreq_lock */
void obmf_dreq_full(struct obmf_channel *ch, bool due)
{
	obmf_ch_count(ch, OBMF_CH_RX_DROPPED);
	obmf_report(ch->core, ch->core->dev, OBMF_EV_QUEUE_FULL,
		    ch->info.number, due, 0);
}

/*
 * Whether every device request of the type waits for an answer: a
 * serial write (5.5.1, Table 22), an IPMI request (5.9, Table 44) and a
 * memory device request (5.12, Table 59: the Producer responds). On GPIO
 * the command decides (5.4.1, Table 18).
 */
static bool obmf_type_answers(u8 type)
{
	return type == OBMF_TYPE_SERIAL || type == OBMF_TYPE_IPMI ||
	       type == OBMF_TYPE_MEMDEV;
}

/*
 * Owes the invalid answer to a device request that cannot be decoded,
 * where the type answers every request; under dreq_lock
 */
void obmf_dreq_owe_invalid(struct obmf_channel *ch)
{
	if (obmf_type_answers(ch->info.type))
		ch->owed_invalid++;
}

static void obmf_rx_dreq(struct obmf_channel *ch, const u8 *data, size_t len)
{
	bool bad, queued = true, due = false, drop;

	obmf_ch_count(ch, OBMF_CH_RX_DEVICE_REQUESTS);
	scoped_guard(spinlock_irqsave, &ch->dreq_lock) {
		/* Sent before the device took the channel reset: not answered */
		drop = READ_ONCE(ch->reset_drop);
		bad = !drop && !obmf_dreq_len_ok(ch, data, len);
		if (bad)
			obmf_dreq_owe_invalid(ch);
		else if (!drop)
			queued = obmf_dreq_add(ch, data, len, &due);
	}

	if (drop) {
		obmf_ch_count(ch, OBMF_CH_RESET_DROPPED);
		return;
	}
	if (bad) {
		obmf_count(ch->core, OBMF_IF_RX_MALFORMED);
		if (!obmf_core_discovering(ch->core))
			obmf_report(ch->core, ch->core->dev, OBMF_EV_BAD_DREQ,
				    ch->info.number, len, 0);
	} else if (!queued) {
		obmf_dreq_full(ch, due);
	}
	if (!bad && len > ch->dreq_cap)
		obmf_report(ch->core, ch->core->dev, OBMF_EV_DREQ_TOO_LARGE,
			    ch->info.number, len, ch->dreq_cap);
	queue_work(ch->core->wq, &ch->work);
}

static void obmf_dreq_deliver(struct obmf_channel *ch,
			      struct obmf_dreq_rec *rec)
{
	int ret = -ENODEV;
	bool answered;

	scoped_guard(mutex, &ch->dispatch_lock) {
		if (!rec->bare && ch->ops && ch->ops->device_request)
			ret = ch->ops->device_request(ch->publisher,
						      &rec->dreq);
	}

	scoped_guard(spinlock_irqsave, &ch->dreq_lock) {
		answered = rec->done;
		if (ret == -EINPROGRESS && !answered) {
			rec->kept = true;
			list_add_tail(&rec->node, &ch->kept);
			return;
		}
	}
	if (!answered && rec->dreq.answer_due) {
		if (!ret)
			dev_warn_once(ch->core->dev,
				      "channel %u: request not answered\n",
				      ch->info.number);
		if (rec->too_large)
			obmf_size_answer(ch, rec->dreq.cmd);
		else
			obmf_default_answer(ch, rec->dreq.cmd);
	} else if (!answered && ret) {
		/* A datagram no driver took */
		obmf_ch_count(ch, OBMF_CH_RX_DROPPED);
	}
	obmf_rec_put(ch, rec);
}

static void obmf_dreq_work(struct work_struct *work)
{
	struct obmf_channel *ch = container_of(work, struct obmf_channel, work);
	struct obmf_dreq_rec *rec;
	bool owed, invalid, left;
	u8 cmd = 0;

	for (;;) {
		owed = false;
		invalid = false;
		scoped_guard(spinlock_irqsave, &ch->dreq_lock) {
			/*
			 * A reset of the channel due, or one while the
			 * channel's requests are dropped, drops what is left,
			 * as the device: an answer sent ahead of it would be
			 * taken for the lost one. The unbind answers what is
			 * left.
			 */
			left = (ch->reset_due || READ_ONCE(ch->reset_drop)) &&
			       READ_ONCE(ch->core->state) != OBMF_UNBINDING;
			rec = list_first_entry_or_null(&ch->queue, typeof(*rec),
						       node);
			if (left)
				rec = NULL;
			if (rec) {
				list_del(&rec->node);
			} else if (!left && ch->owed) {
				ch->owed--;
				cmd = ch->owed_cmd;
				owed = true;
			} else if (!left && ch->owed_invalid) {
				ch->owed_invalid--;
				invalid = true;
			}
		}

		if (rec)
			obmf_dreq_deliver(ch, rec);
		else if (owed)
			obmf_default_answer(ch, cmd);
		else if (invalid)
			obmf_invalid_answer(ch);
		else
			break;
	}
}

/* Ends a kept or in-delivery record; returns it if the caller frees it */
static struct obmf_dreq_rec *obmf_dreq_finish(struct obmf_channel *ch,
					      struct obmf_dreq *dreq)
{
	struct obmf_dreq_rec *rec =
		container_of(dreq, struct obmf_dreq_rec, dreq);

	guard(spinlock_irqsave)(&ch->dreq_lock);
	rec->done = true;
	if (!rec->kept)
		return NULL;
	list_del(&rec->node);
	return rec;
}

/**
 * obmf_respond - answer a device request
 * @fdev: the function device
 * @dreq: the request, from the device_request operation
 * @status: header status
 * @data: response payload after the echo byte on types that echo
 * @len: length of @data
 *
 * Sleeps. Ends @dreq whether or not the answer could be sent; called from
 * the device_request operation, @dreq stays readable until it returns. A
 * request the driver kept across a reset of its channel is answered no
 * more: the device dropped it.
 *
 * Return: 0 when sent, -EINVAL when no answer is due, -ECONNRESET for a
 * request the reset dropped, or why the answer did not go out.
 */
int obmf_respond(struct obmf_fdev *fdev, struct obmf_dreq *dreq, u8 status,
		 const void *data, size_t len)
{
	struct obmf_dreq_rec *rec =
		container_of(dreq, struct obmf_dreq_rec, dreq);
	struct obmf_channel *ch = fdev->ch;
	int ret = -EINVAL;

	if (READ_ONCE(rec->discarded)) {
		ret = -ECONNRESET;
	} else if (dreq->answer_due) {
		CLASS(obmf_inflight, inflight)(ch->core);

		ret = -ENODEV;
		if (inflight)
			ret = obmf_send_answer(ch, dreq->cmd, status, data,
					       len);
	}
	rec = obmf_dreq_finish(ch, dreq);
	if (rec)
		obmf_rec_put(ch, rec);
	return ret;
}
EXPORT_SYMBOL_NS_GPL(obmf_respond, "OBMF");

/**
 * obmf_dreq_drop - end a device request the driver does not answer
 * @fdev: the function device
 * @dreq: the request
 *
 * A request that waits for an answer gets the one the core sends when no
 * driver takes it: the channel carries one request at a time, and the
 * device would wait for the dropped one. A request that waits for none is
 * counted dropped. Sleeps.
 */
void obmf_dreq_drop(struct obmf_fdev *fdev, struct obmf_dreq *dreq)
{
	struct obmf_dreq_rec *rec =
		container_of(dreq, struct obmf_dreq_rec, dreq);
	struct obmf_channel *ch = fdev->ch;

	/* One a reset of the channel dropped is not answered */
	if (dreq->answer_due && !READ_ONCE(rec->discarded)) {
		CLASS(obmf_inflight, inflight)(ch->core);

		if (inflight)
			obmf_default_answer(ch, dreq->cmd);
	} else if (!dreq->answer_due) {
		obmf_ch_count(ch, OBMF_CH_RX_DROPPED);
	}
	rec = obmf_dreq_finish(ch, dreq);
	if (rec)
		obmf_rec_put(ch, rec);
}
EXPORT_SYMBOL_NS_GPL(obmf_dreq_drop, "OBMF");

/* Answer what an unbound driver kept, with the default answers */
void obmf_ch_answer_leftovers(struct obmf_channel *ch)
{
	struct obmf_dreq_rec *rec;

	for (;;) {
		scoped_guard(spinlock_irqsave, &ch->dreq_lock) {
			rec = list_first_entry_or_null(&ch->kept, typeof(*rec),
						       node);
			if (rec) {
				list_del(&rec->node);
				rec->kept = false;
				rec->done = true;
			}
		}
		if (!rec)
			break;
		dev_warn_once(ch->core->dev,
			      "channel %u: device request kept at unbind\n",
			      ch->info.number);
		if (rec->dreq.answer_due && !READ_ONCE(rec->discarded))
			obmf_default_answer(ch, rec->dreq.cmd);
		obmf_rec_put(ch, rec);
	}
}

static struct obmf_channel *obmf_core_lookup(struct obmf_core *core, u8 nr)
{
	if (!nr)
		return core->ch0;
	/* Pairs with obmf_bus_publish(): the table is complete */
	if (!smp_load_acquire(&core->table))
		return NULL;
	return core->chans[nr];
}

/* A kept request that may need no answer gives way to a later one */
static bool obmf_early_yields(u8 early, u8 cmd)
{
	return early & OBMF_EARLY_EMPTY ||
	       cmd == OBMF_GPIO_INTERRUPT_NOTIFY_DATAGRAM;
}

/*
 * Keeps one request for channel @nr under early_lock; false once the table
 * is published. @lost: the channel already had one kept.
 */
static bool obmf_core_early_store(struct obmf_core *core, u8 nr, u8 early,
				  u8 cmd, bool *lost)
{
	guard(spinlock_irqsave)(&core->early_lock);
	/* Pairs with obmf_bus_publish(), before the sweep's lock */
	if (smp_load_acquire(&core->table))
		return false;
	*lost = core->early[nr];
	if (!*lost || obmf_early_yields(core->early[nr], core->early_cmd[nr])) {
		core->early[nr] = early;
		core->early_cmd[nr] = cmd;
	}
	return true;
}

/*
 * A device request for a channel above 0 that comes before the channel
 * table: the device waits for its answer, as a channel carries one
 * request at a time (Table 1 #15), so it is kept, one per channel, and
 * answered once the table is published (obmf_core_answer_early()). A
 * second one on the channel is dropped, unless the kept one may need no
 * answer (no payload, or a GPIO datagram's command): then that one is.
 * Returns false once the table is published: the caller looks the
 * channel up again.
 */
static bool obmf_core_keep_early(struct obmf_core *core, u8 nr, const u8 *data,
				 size_t len)
{
	u8 early = len ? OBMF_EARLY_KEPT : OBMF_EARLY_KEPT | OBMF_EARLY_EMPTY;
	u8 cmd = len ? data[0] : 0;
	bool lost;

	if (obmf_dialect(core)) {
		/* The command is in the dialect's form: the type alone decides */
		early = OBMF_EARLY_KEPT;
		cmd = 0;
	}
	if (!obmf_core_early_store(core, nr, early, cmd, &lost))
		return false;
	obmf_count(core, OBMF_IF_RX_EARLY);
	if (lost)
		obmf_count(core, OBMF_IF_RX_NO_CHANNEL);
	return true;
}

/**
 * obmf_core_rx - one message from the transport
 * @core: the core
 * @buf: the message, header included
 * @len: its length
 *
 * Any context.
 */
void obmf_core_rx(struct obmf_core *core, const u8 *buf, size_t len)
{
	const struct obmf_dialect *dialect = obmf_dialect(core);
	const struct obmf_hdr *hdr = (const struct obmf_hdr *)buf;
	struct obmf_channel *ch;
	size_t size;
	bool quiet;

	quiet = obmf_core_discovering(core);
	if (len < OBMF_HDR_LEN) {
		obmf_count(core, OBMF_IF_RX_MALFORMED);
		if (!quiet)
			obmf_report(core, core->dev, OBMF_EV_RX_SHORT, -1, len,
				    0);
		return;
	}
	size = le16_to_cpu(hdr->size);
	if (size > len - OBMF_HDR_LEN) {
		obmf_count(core, OBMF_IF_RX_MALFORMED);
		if (!quiet)
			obmf_report(core, core->dev, OBMF_EV_RX_OVERSIZE, -1,
				    size, len - OBMF_HDR_LEN);
		return;
	}
	/* Bytes after the payload the header gives are not part of it */
	if (size < len - OBMF_HDR_LEN) {
		obmf_count(core, OBMF_IF_RX_MALFORMED);
		if (!quiet)
			obmf_report(core, core->dev, OBMF_EV_RX_TRAILING, -1,
				    len - OBMF_HDR_LEN - size, 0);
	}
	obmf_count(core, OBMF_IF_RX_MESSAGES);

	ch = obmf_core_lookup(core, hdr->channel);
	if (!ch && hdr->channel && !(hdr->status & OBMF_HDR_RQRESP)) {
		obmf_core_kunit_early_point(core);
		if (obmf_core_keep_early(core, hdr->channel, buf + OBMF_HDR_LEN,
					 size))
			return;
		ch = obmf_core_lookup(core, hdr->channel);
	}
	if (!ch) {
		obmf_count(core, OBMF_IF_RX_NO_CHANNEL);
		if (!quiet)
			obmf_report(core, core->dev, OBMF_EV_RX_NO_CHANNEL,
				    hdr->channel, 0, 0);
		return;
	}
	if (dialect && dialect->decode) {
		obmf_dialect_rx(ch, buf, OBMF_HDR_LEN + size);
		return;
	}
	if (hdr->status & OBMF_HDR_RQRESP)
		obmf_rx_response(ch, hdr->status & OBMF_HDR_STATUS,
				 buf + OBMF_HDR_LEN, size);
	else
		obmf_rx_dreq(ch, buf + OBMF_HDR_LEN, size);
}

/* OBMF-ICP 1.0.0, Table 35: the I3C commands the device sends */
#define OBMF_I3C_EVT_IBI_NOTIFICATION 5
#define OBMF_I3C_EVT_BUS_ERROR 7

/*
 * OBMF-ICP over USB 1.0, 6: "The channel that allows the use of Interrupt
 * IN or Interrupt OUT MUST be defined in OBMF-ICP Specification". It names
 * the GPIO Interrupt Notify (OBMF-ICP 1.0.0, 5.4.1) and the I3C events
 * (Table 35, commands 5 to 7).
 */
static bool obmf_core_notify_allowed(const struct obmf_channel *ch,
				     const u8 *data, size_t len)
{
	switch (ch->info.type) {
	case OBMF_TYPE_GPIO:
		return true;
	case OBMF_TYPE_I3C:
		return len && data[0] >= OBMF_I3C_EVT_IBI_NOTIFICATION &&
		       data[0] <= OBMF_I3C_EVT_BUS_ERROR;
	default:
		return false;
	}
}

/* Report a device request of a published channel that @buf should not be */
static void obmf_core_notify_check(struct obmf_core *core, const u8 *buf,
				   size_t len)
{
	const struct obmf_hdr *hdr = (const struct obmf_hdr *)buf;
	size_t size = le16_to_cpu(hdr->size);
	struct obmf_channel *ch;

	/* obmf_core_rx() counts a size beyond the message as malformed */
	if (size > len - OBMF_HDR_LEN)
		return;
	ch = obmf_core_lookup(core, hdr->channel);
	if (ch && !obmf_core_notify_allowed(ch, buf + OBMF_HDR_LEN, size))
		obmf_report(core, core->dev, OBMF_EV_NOTIFY_UNEXPECTED,
			    hdr->channel, 0, 0);
}

/**
 * obmf_core_rx_notify - one message from the transport's notification pipe
 * @core: the core
 * @buf: the message, header included
 * @len: its length
 *
 * OBMF-ICP over USB 1.0, 6: the interrupt endpoints "are designated only
 * to pass OBMF-ICP Messages as a notification". A response there is
 * dropped, and the request it answers gets none. A device request of a
 * channel or command the protocol does not send there is reported, then
 * handled: the channel's driver still answers it. Any other message is
 * taken as obmf_core_rx() takes it; a request for a channel not yet
 * published is kept as there, unchecked.
 *
 * Any context.
 */
void obmf_core_rx_notify(struct obmf_core *core, const u8 *buf, size_t len)
{
	const struct obmf_hdr *hdr = (const struct obmf_hdr *)buf;

	if (len >= OBMF_HDR_LEN && hdr->status & OBMF_HDR_RQRESP) {
		obmf_report(core, core->dev, OBMF_EV_NOTIFY_RESPONSE,
			    hdr->channel, 0, 0);
		return;
	}
	if (len >= OBMF_HDR_LEN)
		obmf_core_notify_check(core, buf, len);
	obmf_core_rx(core, buf, len);
}

static void obmf_core_free(struct obmf_core *core)
{
	int i;

	if (!core)
		return;
	for (i = 1; i < OBMF_NR_CHANNELS; i++)
		obmf_ch_free(core->chans[i]);
	obmf_ch_free(core->ch0);
	if (core->wq)
		destroy_workqueue(core->wq);
	mutex_destroy(&core->ch0_lock);
	core->tp->core = NULL;
	kfree(core);
}

DEFINE_FREE(obmf_core, struct obmf_core *, obmf_core_free(_T))

static void obmf_core_bind_work(struct work_struct *work);

struct obmf_core *obmf_core_create(struct obmf_transport *tp)
{
	struct obmf_core *core __free(obmf_core) =
		kzalloc_obj(*core, GFP_KERNEL);
	const struct obmf_dialect *dialect;
	size_t resp, cap;

	if (!core)
		return NULL;

	core->tp = tp;
	core->dev = tp->dev;
	core->state = OBMF_INIT;
	spin_lock_init(&core->inflight_lock);
	spin_lock_init(&core->early_lock);
	init_waitqueue_head(&core->inflight_wq);
	init_waitqueue_head(&core->state_wq);
	mutex_init(&core->ch0_lock);
	core->state_sent = OBMF_INTF_LIVE;
	INIT_WORK(&core->state_work, obmf_core_state_work);

	/*
	 * OBMF-ICP 1.0.0, 5.15: channel 0 takes at least 64-byte payloads.
	 * A read's response payload is its MMIO head and the data (5.3,
	 * Table 5), within 64 bytes and the transfer size.
	 */
	core->ch0_chunk =
		min_t(size_t, OBMF_CH0_MIN_PAYLOAD - OBMF_MMIO_HEAD_LEN,
		      tp->max_rx_msg - OBMF_HDR_LEN - OBMF_MMIO_HEAD_LEN);
	/* The slot takes a chunk and its MMIO head within the header margin */
	BUILD_BUG_ON(OBMF_MMIO_HEAD_LEN > OBMF_HDR_LEN);

	core->wq =
		alloc_workqueue("obmf-%s", WQ_UNBOUND, 0, dev_name(core->dev));
	if (!core->wq)
		return NULL;
	INIT_WORK(&core->fail_work, obmf_core_fail_work);
	INIT_WORK(&core->bind_work, obmf_core_bind_work);
	resp = core->ch0_chunk;
	cap = core->ch0_chunk + OBMF_HDR_LEN;
	dialect = obmf_dialect(core);
	if (dialect && dialect->ch0_whole_msgs) {
		resp = tp->max_rx_msg;
		cap = tp->max_rx_msg;
	}
	core->ch0 = obmf_ch_alloc(core, 0, tp->max_tx_msg - OBMF_HDR_LEN, resp,
				  cap, cap);
	if (!core->ch0 || obmf_ch_bufs_alloc(core->ch0))
		return NULL;
	core->ch0->info.type = OBMF_TYPE_CONFIG;
	tp->core = core;
	return_ptr(core);
}

/* Room left at the end of the line for the count of the channels cut */
#define OBMF_INFO_MORE sizeof(" and 255 more")

static const char *const obmf_kinds[] = {
	[OBMF_TYPE_MMIO] = "MMIO",
	[OBMF_TYPE_GPIO] = "GPIO",
	[OBMF_TYPE_SERIAL] = "serial",
	[OBMF_TYPE_I2C_CONTROLLER] = "I2C",
	[OBMF_TYPE_I2C_TARGET] = "I2C-target",
	[OBMF_TYPE_I3C] = "I3C",
	[OBMF_TYPE_IPMI] = "IPMI",
	[OBMF_TYPE_SPI] = "SPI",
	[OBMF_TYPE_IO] = "IO",
	[OBMF_TYPE_MEMDEV] = "memory",
	[OBMF_TYPE_TPM] = "TPM",
	[OBMF_TYPE_RTC] = "RTC",
};

/**
 * obmf_core_layout - the register layout the driver was built for
 * @core: the device
 *
 * Named in the bind line and in a failed discovery's, as nothing on the
 * wire tells the layouts apart (Errata 1): a device of the other layout
 * mostly shows as one with no channel, or as a failed discovery, and a
 * 1.0.0 host can read an Errata 1 (3 Dec 2026) device's vendor region as
 * channel 1.
 *
 * Return: " (layout 1.0.0)" or " (layout errata1)", or "" for a device
 * of another wire protocol, which names no layout. The word is
 * OBMF_LAYOUT_WORD, the one the module information names for the
 * layout the driver was built for.
 */
const char *obmf_core_layout(const struct obmf_core *core)
{
	if (obmf_dialect(core))
		return "";
	return " (layout " OBMF_LAYOUT_WORD ")";
}

/*
 * The line of a bound device in @buf, OBMF_INFO_LEN bytes: the protocol
 * and its version, the device name and the register layout, then the
 * kind, number and name of each channel but channel 0, marked when it got
 * no function device. The channels that do not fit are counted at the end
 * instead.
 */
void obmf_core_info(struct obmf_core *core, char *buf)
{
	const struct obmf_dialect *dialect = obmf_dialect(core);
	const size_t room = OBMF_INFO_LEN - OBMF_INFO_MORE;
	char num[sizeof("type 0xff")];
	const char *sep = ": ", *kind;
	struct obmf_channel *ch;
	size_t len, n;
	int i, more = 0;
	u8 type;

	if (dialect && dialect->name)
		len = scnprintf(buf, room, "%s %u", dialect->name,
				core->version_major);
	else
		len = scnprintf(buf, room, "OBMF-ICP %x.%x",
				core->version_major, core->version_minor);
	len += scnprintf(buf + len, room - len, " device '%s'%s",
			 core->device_name, obmf_core_layout(core));
	for (i = 1; i < OBMF_NR_CHANNELS; i++) {
		ch = core->chans[i];
		if (!ch)
			continue;
		if (!more) {
			type = ch->info.type;
			if (type < ARRAY_SIZE(obmf_kinds) && obmf_kinds[type]) {
				kind = obmf_kinds[type];
			} else {
				snprintf(num, sizeof(num), "type 0x%02x", type);
				kind = num;
			}
			n = snprintf(buf + len, room - len, "%s%s ch%d '%s'%s",
				     sep, kind, i, ch->info.name,
				     ch->fdev ? "" : " (no driver)");
			if (n < room - len) {
				len += n;
				sep = ", ";
				continue;
			}
		}
		more++;
	}
	if (more)
		scnprintf(buf + len, OBMF_INFO_LEN - len, " and %d more", more);
}

/**
 * obmf_bind_warn - log a configuration anomaly found by the bind work
 * @core: the core
 * @fmt: printf format
 *
 * A device may list 255 channels, each with its anomaly: the first
 * OBMF_BIND_WARN_MAX of a bind work run are logged, the others only
 * counted, and the run ends with how many it left out. Only the bind
 * work calls this, one run at a time, so the count takes no lock.
 */
void obmf_bind_warn(struct obmf_core *core, const char *fmt, ...)
{
	struct va_format vaf;
	va_list args;

	if (core->bind_warns++ >= OBMF_BIND_WARN_MAX)
		return;
	va_start(args, fmt);
	vaf.fmt = fmt;
	vaf.va = &args;
	dev_warn(core->dev, "%pV", &vaf);
	va_end(args);
}

/*
 * A core that failed before its function devices were added gives the
 * device up, once. The bind work and resume never run at once: quiesce
 * waits for the bind work, and resume queues it only out of QUIESCED.
 */
static void obmf_core_release(struct obmf_core *core)
{
	if (core->added || core->released ||
	    READ_ONCE(core->state) != OBMF_FAILED)
		return;
	core->released = true;
	core->tp->ops->release(core->tp);
}

/*
 * A discovery read with no answer holds channel 0 (Table 1 #15): the
 * device may still answer it, and the next read would wait for that.
 * One more response wait lets the late answer end the hold, and
 * discovery runs once more; with no answer by then the bind fails, and
 * the transport gives the interface up.
 */
static int obmf_core_discover_late(struct obmf_core *core)
{
	struct obmf_slot *slot = &core->ch0->slot;
	int ret;

	if (!obmf_core_discovering(core))
		return -ETIMEDOUT;
	scoped_guard(mutex, &slot->lock)
		ret = obmf_slot_wait_late(core, slot, obmf_wait_ms(core, 0));
	/*
	 * An unbind, a suspend or a transport failure meanwhile is no
	 * answer; the unbind and a transport failure end the hold, and the
	 * transport failure is reported where it happens
	 */
	if (!ret && obmf_core_discovering(core)) {
		dev_warn(core->dev, "discovery: late response, retrying\n");
		return 0;
	}
	if (obmf_core_discovering(core))
		dev_err(core->dev, "discovery failed%s: %pe\n",
			obmf_core_layout(core), ERR_PTR(-ETIMEDOUT));
	return -ETIMEDOUT;
}

/* Whether a request kept before the table is owed an answer */
static bool obmf_early_due(const struct obmf_channel *ch, bool bad, u8 cmd)
{
	if (obmf_dialect(ch->core))
		return obmf_type_answers(ch->info.type);
	return !bad && obmf_answer_due(ch, cmd);
}

/*
 * Once the channel table is published, each device request kept before it
 * (obmf_core_keep_early()) is answered through its channel's work as one
 * on a channel with no driver: the default answer, for a serial write
 * the NACK of nothing taken (Table 23), which the device may send again;
 * one for a channel the table does not list is dropped. The request was
 * never decoded, so it is not delivered, and the answer is the default
 * one even if a driver takes the channel before the work runs.
 */
static void obmf_core_answer_early(struct obmf_core *core)
{
	struct obmf_channel *ch;
	bool bad, due;
	u8 early, cmd;
	int i;

	for (i = 1; i < OBMF_NR_CHANNELS; i++) {
		scoped_guard(spinlock_irqsave, &core->early_lock) {
			early = core->early[i];
			cmd = core->early_cmd[i];
			core->early[i] = 0;
		}
		if (!early)
			continue;
		ch = core->chans[i];
		if (!ch) {
			obmf_count(core, OBMF_IF_RX_NO_CHANNEL);
			continue;
		}
		obmf_ch_count(ch, OBMF_CH_RX_DEVICE_REQUESTS);
		bad = early & OBMF_EARLY_EMPTY;
		due = obmf_early_due(ch, bad, cmd);
		scoped_guard(spinlock_irqsave, &ch->dreq_lock) {
			if (bad) {
				obmf_dreq_owe_invalid(ch);
			} else if (due) {
				ch->owed++;
				ch->owed_cmd = cmd;
			}
		}
		if (bad)
			obmf_count(core, OBMF_IF_RX_MALFORMED);
		else if (!due)
			obmf_ch_count(ch, OBMF_CH_RX_DROPPED);
		queue_work(core->wq, &ch->work);
	}
}

/*
 * A bind that failed answers none of the device requests kept before the
 * table, as the channels' types are not known: on the device each one's
 * channel waits for its answer until a reset of the USB device or a
 * replug, which an unbind and bind do not give. Said once. An unbind or a
 * suspend that ended discovery says nothing: the unbind is the user's,
 * and the resume runs discovery again, which answers them.
 */
static void obmf_core_early_unanswered(struct obmf_core *core)
{
	long n = 0;
	int i;

	if (READ_ONCE(core->state) != OBMF_FAILED)
		return;
	scoped_guard(spinlock_irqsave, &core->early_lock) {
		for (i = 1; i < OBMF_NR_CHANNELS; i++)
			n += !!core->early[i];
	}
	if (n)
		obmf_report_bounded(core, core->dev, OBMF_EV_EARLY_UNANSWERED,
				    -1, n, 0);
}

/*
 * Discovery, the channel table and the function devices, out of probe: a
 * device can take seconds to answer. Unbind and suspend end a discovery
 * in progress by moving the core out of INIT, then wait for this work; a
 * resume runs it again, past a table already published. A discovery that
 * fails leaves the core failed, with no function device, and the transport
 * gives the device up, so that a new plug or bind runs it again.
 */
static void obmf_core_bind_work(struct work_struct *work)
{
	struct obmf_core *core =
		container_of(work, struct obmf_core, bind_work);
	atomic_long_t *timeouts = &core->ch0->cnt[OBMF_CH_TIMEOUTS];
	char info[OBMF_INFO_LEN];
	long t;
	int ret = 0;

	core->bind_warns = 0;
	if (!core->table) {
		t = atomic_long_read(timeouts);
		ret = obmf_ctrl_discover(core, true);
		/*
		 * A read with no answer ends discovery at once, so a timeout
		 * counted means one waits for its answer; else the time
		 * budget ran out, and the bind fails
		 */
		if (ret == -ETIMEDOUT && atomic_long_read(timeouts) != t)
			ret = obmf_core_discover_late(core) ?:
				      obmf_ctrl_discover(core, false);
		else if (ret == -ETIMEDOUT && obmf_core_discovering(core))
			dev_err(core->dev, "discovery failed%s: %pe\n",
				obmf_core_layout(core), ERR_PTR(ret));
		if (!ret) {
			obmf_core_kunit_publish_point(core, false);
			obmf_bus_publish(core);
			obmf_core_kunit_publish_point(core, true);
			obmf_core_answer_early(core);
		}
	}
	if (!ret && !obmf_core_move(core, OBMF_INIT, OBMF_LIVE, 0))
		ret = obmf_state_errno(READ_ONCE(core->state));
	core->bind_err = ret;
	if (ret) {
		obmf_core_move(core, OBMF_INIT, OBMF_FAILED, 0);
		obmf_core_early_unanswered(core);
		/*
		 * Not when an unbind or a suspend ended discovery; nothing
		 * leaves FAILED while this work runs
		 */
		obmf_core_release(core);
	} else {
		obmf_core_kunit_live_point(core);
		WRITE_ONCE(core->added, true);
		obmf_bus_add(core);
		/*
		 * Once the function devices are added; after added, so that a
		 * failure since the LIVE edge shows now
		 */
		obmf_core_signal(core);
		obmf_core_info(core, info);
		dev_info(core->dev, "%s\n", info);
	}
	if (core->bind_warns > OBMF_BIND_WARN_MAX)
		dev_warn(core->dev,
			 "%u more configuration warnings not logged\n",
			 core->bind_warns - OBMF_BIND_WARN_MAX);
}

/*
 * Adds the interface's obmf group, starts the transport and adds the
 * debugfs directory, so that the transport can add its files at probe
 * and the counters show discovery; the bind work does the rest, after
 * probe. A failure leaves the rest to obmf_core_unbind().
 */
int obmf_core_bind(struct obmf_core *core)
{
	struct obmf_transport *tp = core->tp;
	int ret;

	/*
	 * Before anything can queue the state work, which may run before
	 * probe returns: a change is sent only while obmf/state exists
	 */
	ret = device_add_groups(core->dev, obmf_intf_groups);
	if (ret)
		return ret;
	/*
	 * Answers a binding before this one left on the device are read and
	 * dropped before discovery (obmf_ctrl_discover())
	 */
	ret = tp->ops->start(tp);
	if (ret)
		return ret;
	obmf_debugfs_add(core);
	queue_work(core->wq, &core->bind_work);
	return 0;
}

/* Process context, after discovery or with the transport stopped */
static struct obmf_channel *obmf_core_ch(struct obmf_core *core, int i)
{
	return i ? core->chans[i] : core->ch0;
}

/*
 * Unbind steps 1 and 2: stop the transport, wake and drain the callers;
 * a request that began gets -ESHUTDOWN, one that begins after the stop
 * or waits for the channel 0 lock across it -ENODEV (obmf_ended()), as
 * does one the USB core refused before the disconnect ran
 */
static void obmf_core_stop(struct obmf_core *core)
{
	obmf_core_enter(core, OBMF_STOPPED, -ENODEV);
	core->tp->ops->stop(core->tp);
	wait_event(core->inflight_wq, obmf_inflight_idle(core));
}

/* Unbind step 3, quiesce step 1 */
static void obmf_core_disable_works(struct obmf_core *core)
{
	struct obmf_channel *ch;
	int i;

	for (i = 0; i < OBMF_NR_CHANNELS; i++) {
		ch = obmf_core_ch(core, i);
		if (ch)
			disable_work_sync(&ch->work);
	}
}

/*
 * After the state edge that fails a channel reset's channel 0 requests
 * at once, or at the attached unbind's start, while it still runs whole;
 * obmf_core_enable_works() enables them again
 */
static void obmf_core_disable_ch_resets(struct obmf_core *core)
{
	struct obmf_channel *ch;
	int i;

	for (i = 0; i < OBMF_NR_CHANNELS; i++) {
		ch = obmf_core_ch(core, i);
		if (ch)
			disable_work_sync(&ch->reset_work);
	}
}

/*
 * Unbind step 4b: no device request read from the device stays without
 * its answer, as the device would wait for it past this binding. The
 * transport reads no more; each request already read gets the default
 * answer, the function devices being gone, while sends still go out.
 */
static void obmf_core_answer_queued(struct obmf_core *core)
{
	struct obmf_channel *ch;
	int i;

	if (core->tp->ops->stop_rx)
		core->tp->ops->stop_rx(core->tp);
	for (i = 0; i < OBMF_NR_CHANNELS; i++) {
		ch = obmf_core_ch(core, i);
		if (!ch)
			continue;
		/* Those left for a channel reset the unbind stopped too */
		queue_work(core->wq, &ch->work);
		flush_work(&ch->work);
	}
}

/**
 * obmf_core_unbind - take the core down and free it
 * @core: the core
 * @attached: the device is still there: a software unbind
 *
 * A software unbind of a live core removes the function devices while
 * the transport still works, so their drivers can switch their channels
 * off, then answers the device requests read so far; otherwise the
 * transport stops first. A discovery in progress ends at its next
 * request, and the bind work is waited for first.
 */
void obmf_core_unbind(struct obmf_core *core, bool attached)
{
	/*
	 * Nothing is sent from here on, so obmf/state goes after its last
	 * change. Also after a failed obmf_core_bind(): a group it did not
	 * add is not there to remove.
	 */
	disable_work_sync(&core->state_work);
	device_remove_groups(core->dev, obmf_intf_groups);
	obmf_core_move(core, OBMF_INIT, OBMF_STOPPING, -ENODEV);
	/* A channel reset that starts after this sees the device gone */
	if (!attached)
		set_bit(OBMF_RESET_GONE, &core->reset_flags);
	obmf_core_kunit_unbind_point(core);
	disable_work_sync(&core->bind_work);
	/*
	 * A channel reset of a device still there ends first, so the function
	 * devices go while the transport works; one of a gone device ends at
	 * the stop, its requests failing
	 */
	if (attached)
		obmf_core_disable_ch_resets(core);
	if (attached && obmf_core_move(core, OBMF_LIVE, OBMF_UNBINDING, 0)) {
		obmf_bus_del(core);
		obmf_core_answer_queued(core);
		obmf_core_stop(core);
		obmf_core_disable_works(core);
	} else {
		obmf_core_stop(core);
		obmf_core_disable_works(core);
		obmf_core_disable_ch_resets(core);
		obmf_bus_del(core);
	}

	disable_work_sync(&core->fail_work);
	obmf_debugfs_del(core);
	obmf_core_free(core);
}

/*
 * A request holds its slot's lock until its reply or its timeout, so
 * taking each lock waits for the requests armed before the edge.
 */
static void obmf_core_drain_slots(struct obmf_core *core)
{
	struct obmf_channel *ch;
	int i;

	for (i = 0; i < OBMF_NR_CHANNELS; i++) {
		ch = obmf_core_ch(core, i);
		if (ch) {
			mutex_lock(&ch->slot.lock);
			mutex_unlock(&ch->slot.lock);
		}
	}
}

static void obmf_core_enable_works(struct obmf_core *core)
{
	struct obmf_channel *ch;
	bool due;
	int i;

	/*
	 * First, so that a switch a work queued below runs sees it: a
	 * deferral episode of the suspended device ends. A switch that read
	 * the count before this defers once more and sees it at its next
	 * call.
	 */
	WRITE_ONCE(core->resume_gen, core->resume_gen + 1);
	for (i = 0; i < OBMF_NR_CHANNELS; i++) {
		ch = obmf_core_ch(core, i);
		if (!ch)
			continue;
		enable_and_queue_work(core->wq, &ch->work);
		enable_work(&ch->reset_work);
		scoped_guard(spinlock_irqsave, &ch->dreq_lock)
			due = ch->reset_due;
		if (due)
			queue_work(core->wq, &ch->reset_work);
	}
}

/*
 * Every request the device sent and was not answered, on @ch, queued,
 * owed or kept by its driver; the device drops them with the channel
 * reset. Returns how many waited for an answer.
 */
static unsigned long obmf_ch_discard(struct obmf_channel *ch)
{
	struct obmf_dreq_rec *rec, *tmp;
	unsigned long n;

	scoped_guard(spinlock_irqsave, &ch->dreq_lock) {
		n = ch->owed + ch->owed_invalid;
		ch->owed = 0;
		ch->owed_invalid = 0;
		list_for_each_entry_safe(rec, tmp, &ch->queue, node) {
			list_del(&rec->node);
			n += rec->dreq.answer_due;
			if (!rec->prealloc)
				ch->queued--;
			obmf_rec_free(ch, rec);
		}
		list_for_each_entry(rec, &ch->kept, node) {
			n += rec->dreq.answer_due;
			WRITE_ONCE(rec->discarded, true);
		}
	}
	atomic_long_add(n, &ch->cnt[OBMF_CH_DISCARDED]);
	return n;
}

/*
 * Device requests that arrive while quiesced stay queued and are
 * delivered at resume, but on a channel with a reset due or its requests
 * dropped: the channel reset, run at resume, drops those. A request from
 * a function driver fails -EAGAIN. A discovery in progress ends at its
 * next request and runs again at resume.
 */
int obmf_core_quiesce(struct obmf_core *core)
{
	obmf_core_move(core, OBMF_INIT, OBMF_QUIESCED, -EAGAIN);
	flush_work(&core->bind_work);
	obmf_core_disable_works(core);
	if (obmf_core_move(core, OBMF_LIVE, OBMF_QUIESCED, 0))
		obmf_core_drain_slots(core);
	obmf_core_disable_ch_resets(core);
	core->tp->ops->quiesce(core->tp);
	return 0;
}

int obmf_core_resume(struct obmf_core *core)
{
	int ret;

	ret = core->tp->ops->resume(core->tp);
	if (ret) {
		obmf_core_fatal(core, ret);
	} else if (obmf_core_move(core, OBMF_QUIESCED,
				  core->added ? OBMF_LIVE : OBMF_INIT, 0)) {
		obmf_core_enable_works(core);
		if (!core->added)
			queue_work(core->wq, &core->bind_work);
		return 0;
	}
	/*
	 * A failed core keeps its works disabled; unbind frees what is queued.
	 * One whose discovery the suspend ended gives the device up here.
	 */
	obmf_core_release(core);
	return ret;
}
