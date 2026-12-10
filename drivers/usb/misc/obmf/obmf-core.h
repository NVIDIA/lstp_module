/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * OBMF-ICP over USB: private interface between the transport, the
 * message layer, channel 0 and the function device registry
 */

#ifndef __OBMF_CORE_H
#define __OBMF_CORE_H

#include <linux/atomic.h>
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/completion.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/ratelimit_types.h>
#include <linux/spinlock.h>
#include <linux/types.h>
/* The register layout before Errata 1, in place of the one in obmf.h */
#if IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0)
#include <linux/usb/obmf-v100.h>
#endif
#include <linux/usb/obmf.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#define OBMF_NR_CHANNELS 256

/*
 * The host's limit on a channel's messages, whatever the device and the
 * transport take: a 4 KiB payload and its header. Every enabled channel
 * keeps a send buffer, a reply buffer and device request records of up
 * to this size.
 */
#define OBMF_MAX_PAYLOAD ((size_t)SZ_4K)
#define OBMF_MAX_MSG (OBMF_MAX_PAYLOAD + OBMF_HDR_LEN)

/* OBMF-ICP 1.0.0, 5.15: the least channel 0 payload a device must take */
#define OBMF_CH0_MIN_PAYLOAD 64

/*
 * The channel header registers (Table 65) by id, not by offset:
 * obmf_ch_reg_addr() gives a register's address
 */
enum obmf_ch_reg {
	OBMF_CH_REG_STATUS,
	OBMF_CH_REG_CONTROL,
	OBMF_CH_REG_SPECIFIC_STATUS,
	OBMF_CH_REG_SPECIFIC_CONTROL,
	OBMF_CH_REG_NR,
};

struct obmf_channel;
struct obmf_core;
struct obmf_transport;
struct dentry;
struct fwnode_handle;

/**
 * struct obmf_usb_profile - how a protocol uses its USB interface
 * @func_desc: the OBMF-ICP functional descriptor gives the transfer
 *	limits; otherwise one message per packet, the limits from the bulk
 *	endpoints
 * @zlp: a zero-length packet ends an OUT message that fills its last
 *	packet
 * @max_packet: without @func_desc, the largest limit per direction
 * @resp_timeout_floor_ms: lower bound of every response wait, rounded to
 *	ticks: a wait that starts within a tick may end up to a tick early
 */
struct obmf_usb_profile {
	bool func_desc;
	bool zlp;
	u16 max_packet;
	unsigned int resp_timeout_floor_ms;
};

/**
 * struct obmf_usb_proto - what a USB match entry's driver_info points to
 * @profile: the protocol's use of the interface
 */
struct obmf_usb_proto {
	const struct obmf_usb_profile *profile;
#ifdef CONFIG_OBMF_DIALECTS
	/** @dialect: its edge translation, NULL for OBMF-ICP */
	const struct obmf_dialect *dialect;
#endif
};

/**
 * struct obmf_transport_ops - what the core needs from a transport
 * @start: arm reception
 * @stop: stop for good: cancel and refuse all transfers
 * @quiesce: cancel reception until @resume
 * @resume: arm reception again after @quiesce
 * @send: send one message, sleeping, at most @timeout_ms whatever other
 *	sends do; a send that starts after @stop has begun sends nothing and
 *	returns -ENODEV, one whose transfer the bus ends as the device goes
 *	returns -ESHUTDOWN
 * @release: give the device up after a failed discovery: return at once
 *	and unbind the core later, from a context the unbind does not wait
 *	for; called once, from the bind work or a failed resume
 * @stop_rx: optional: stop reading messages from the device, for good;
 *	sends go on until @stop
 */
struct obmf_transport_ops {
	int (*start)(struct obmf_transport *tp);
	void (*stop)(struct obmf_transport *tp);
	void (*quiesce)(struct obmf_transport *tp);
	int (*resume)(struct obmf_transport *tp);
	int (*send)(struct obmf_transport *tp, const void *buf, size_t len,
		    unsigned int timeout_ms);
	void (*release)(struct obmf_transport *tp);
	void (*stop_rx)(struct obmf_transport *tp);
};

/**
 * struct obmf_transport - one transport instance
 * @ops: the transport's operations
 * @dev: the device the transport binds, parent of the function devices
 * @max_tx_msg: largest message to send, header included
 * @max_rx_msg: largest message to ask for, header included, at least 64;
 *	the transport accepts messages one header longer
 * @resp_timeout_floor_ms: lower bound of every response wait, rounded to
 *	ticks as in struct obmf_usb_profile
 * @acpi_adr: the _ADR of the ACPI object that holds the channel objects,
 *	a child of @dev's companion
 * @core: the core on this transport
 */
struct obmf_transport {
	const struct obmf_transport_ops *ops;
	struct device *dev;
	size_t max_tx_msg;
	size_t max_rx_msg;
	unsigned int resp_timeout_floor_ms;
	u32 acpi_adr;
#ifdef CONFIG_OBMF_DIALECTS
	/**
	 * @dialect: the edge translation of the device's protocol, NULL for
	 *	OBMF-ICP; set before obmf_core_create()
	 */
	const struct obmf_dialect *dialect;
#endif
#if IS_ENABLED(CONFIG_KUNIT)
	/**
	 * @test_names: the unit tests' fake transports only: the function
	 *	devices are named "test-<name>", which no function driver
	 *	matches
	 */
	bool test_names;
#endif
	struct obmf_core *core;
};

static inline bool obmf_test_names(const struct obmf_transport *tp)
{
#if IS_ENABLED(CONFIG_KUNIT)
	return tp->test_names;
#else
	return false;
#endif
}

enum obmf_state {
	OBMF_INIT,
	OBMF_LIVE,
	OBMF_QUIESCED,
	OBMF_UNBINDING,
	OBMF_STOPPING,
	OBMF_FAILED,
	OBMF_STOPPED,
};

/* What the interface's obmf/state shows; which: obmf_core_intf_state() */
enum obmf_intf_state {
	OBMF_INTF_LIVE,
	OBMF_INTF_NEEDS_RESET,
	OBMF_INTF_NR,
};

/* How a device lays out its MMIO read responses */
enum obmf_mmio_form {
	OBMF_MMIO_FORM_UNKNOWN,
	OBMF_MMIO_FORM_HEAD,
	OBMF_MMIO_FORM_DATA,
};

enum obmf_if_counter {
	OBMF_IF_RX_MESSAGES,
	OBMF_IF_TX_MESSAGES,
	OBMF_IF_RX_MALFORMED,
	OBMF_IF_RX_NO_CHANNEL,
	OBMF_IF_RX_EARLY,
	OBMF_IF_RX_URB_ERRORS,
	OBMF_IF_TX_URB_ERRORS,
	OBMF_IF_STALLS,
	OBMF_IF_FATAL_ERRORS,
	OBMF_IF_NR,
};

enum obmf_ch_counter {
	OBMF_CH_TX_REQUESTS,
	OBMF_CH_RX_RESPONSES,
	OBMF_CH_RX_LATE,
	OBMF_CH_TIMEOUTS,
	OBMF_CH_STATUS_ERRORS,
	OBMF_CH_PROTOCOL_ERRORS,
	OBMF_CH_TX_ERRORS,
	OBMF_CH_RX_DEVICE_REQUESTS,
	OBMF_CH_TX_ANSWERS,
	OBMF_CH_DEFAULT_ANSWERS, /* due, counted before the send */
	OBMF_CH_RX_DROPPED,
	OBMF_CH_RX_REPLACED,
	OBMF_CH_DREQ_MAX_DEPTH, /* most records in use at once */
	OBMF_CH_DISCARDED, /* due answers a channel reset dropped */
	OBMF_CH_HELD_REFUSED, /* requests refused while held */
	OBMF_CH_RESETS, /* channel resets done */
	OBMF_CH_RESET_DROPPED, /* device requests dropped around one */
	OBMF_CH_SWITCH_DEFERRED, /* switches refused after a device check */
	OBMF_CH_DEVICE_SWITCHED, /* the device took the switching over */
	OBMF_CH_OWN_RESET_PENDING, /* switches put off for the host's reset */
	OBMF_CH_OWN_APPLY_PENDING, /* switches put off for the host's apply */
	OBMF_CH_NR,
};

/**
 * struct obmf_slot - the one request in flight on a channel
 * @lock: held by the waiter for the whole request
 * @rx_lock: guards the fields below against the receive upcall
 * @armed: a request waits for its response
 * @cmd: payload byte 0 of the request
 * @status: header status of the response in OBMF-ICP form
 * @err: nonzero when the slot was completed without a response
 * @buf: response payload
 * @cap: size of @buf
 * @len: length of the response payload in @buf
 * @held: a request timed out and its reply is still owed: nothing is
 *	sent until the late reply comes or a state edge drops it
 * @held_told: the held period's refusal is logged; set only while held,
 *	cleared when the hold ends
 * @owed: the request that timed out may still collect its late response
 *	(obmf_ch_owed()); cleared when it does, and when another is armed
 * @owed_got: the late response came and is in the slot
 * @done: completed by the upcall or by the core
 */
struct obmf_slot {
	struct mutex lock; /* one request at a time */
	spinlock_t rx_lock; /* the fields below */
	bool armed;
#ifdef CONFIG_OBMF_DIALECTS
	/** @wire: the request takes its reply as received, header included */
	bool wire;
	/** @raw_status: header status of the response as received */
	u8 raw_status;
	/**
	 * @held_wire: the hold is a wire request's, so its late reply is
	 *	taken as received; set with @held
	 */
	bool held_wire;
#endif
	u8 cmd;
	u8 status;
	int err;
	u8 *buf;
	size_t cap;
	size_t len;
	bool held;
	bool held_told;
	bool owed;
	bool owed_got;
	struct completion done;
};

void obmf_slot_ended(struct obmf_slot *slot);

/*
 * Ends a hold: at the late reply, which only the request that timed out
 * may take (obmf_ch_owed()), and at a state edge that ends holds
 */
static inline void obmf_slot_late(struct obmf_slot *slot)
{
	lockdep_assert_held(&slot->rx_lock);
	if (slot->held) {
		slot->held = false;
		slot->held_told = false;
		complete(&slot->done);
		obmf_slot_ended(slot);
	}
}

/**
 * struct obmf_dreq_rec - a queued device request
 * @node: entry in the channel's queue or kept list
 * @dreq: what the driver sees
 * @prealloc: one of the channel's reserved records
 * @bare: came while the channel had no buffers, or @too_large: the
 *	command byte only, never delivered to a driver
 * @too_large: above the channel's device request limit, refused
 * @kept: on the channel's kept list
 * @discarded: kept when the core reset the channel: never answered
 * @done: answered or dropped by the driver
 * @gen: a reserved record's &obmf_channel.bufs_gen
 * @cap: size of @buf
 * @buf: the payload
 */
struct obmf_dreq_rec {
	struct list_head node;
	struct obmf_dreq dreq;
	bool prealloc;
	bool bare;
	bool too_large;
	bool kept;
	bool discarded;
	bool done;
	u16 gen;
	size_t cap;
	u8 buf[] __counted_by(cap);
};

#define OBMF_DREQ_RESERVE 3
#define OBMF_DREQ_QUEUE_MAX 16

/**
 * struct obmf_channel - core record of one channel
 * @core: the core
 * @info: what function drivers see
 * @hdr_off: channel header offset in the channel 0 space, 0 for channel 0
 * @status: CHANNEL_STATUS read at discovery, every bit of its width
 * @control: CHANNEL_CONTROL read at discovery, every bit of its width
 * @no_device: firmware says the channel has no device
 * @bound: a function driver called devm_obmf_enable(), from that call to
 *	the last step of its unbind
 * @may_be_on: the device may have the channel on, as discovery read it,
 *	or after a switch on: cleared by a switch off the device answered
 *	(in the Errata 1 layout, one whose CHANNEL_ENABLED reads 0 after it),
 *	and in the 1.0.0 layout by a CHANNEL_RESET write without
 *	CHANNEL_ENABLE the device answered. In the Errata 1 layout a
 *	channel reset the device confirmed sets it to CHANNEL_ENABLED as
 *	the reset last read it, one the device did not confirm only sets
 *	it, when CHANNEL_ENABLED reads 1, and a switch's read that finds
 *	RUNTIME_CONFIG_SUPPORTED 0 sets it to CHANNEL_ENABLED. Changed
 *	under the core's ch0_lock or @ctl_lock but at discovery
 * @dev_switched: the device switches the channel on and off itself, as its
 *	RUNTIME_CONFIG_SUPPORTED read 0 at discovery, before a switch or
 *	after a channel reset: no switch is written; cleared only by a
 *	channel reset the device confirmed with RUNTIME_CONFIG_SUPPORTED 1;
 *	set at discovery or under @ctl_lock, read without it
 *	(obmf_ch_host_switched())
 * @ctl_lock: serializes the switches of the channel and its CHANNEL_RESET
 *	write, in the Errata 1 layout with its wait for CHANNEL_RESET_DONE;
 *	taken before the core's ch0_lock; guards the fields below
 * @deferring: a switch was refused (another party's configuration change,
 *	or the host's own channel reset or apply pending) and no device check
 *	has found nothing pending since: the episode; also ended by a resume,
 *	a channel reset written, or the device taking the switching over
 * @defer_ms: the interval between two device checks of the episode
 * @defer_next: jiffies before which a retrying switch is refused without
 *	a device check
 * @defer_since: jiffies of the episode's first refusal
 * @defer_told: jiffies of the episode's last line
 * @defer_checks: device checks of the episode
 * @defer_gen: the core's @resume_gen the episode belongs to
 * @defer_own: the episode waits only for @own_reset or @own_apply and
 *	logs nothing
 * @own_reset: a CHANNEL_RESET the host wrote was not seen done: the
 *	register's CHANNEL_RESET read 1 is taken for that reset, not for
 *	another party's change, until a read shows it 0 or
 *	CHANNEL_RESET_DONE, or the next CHANNEL_RESET is written
 * @own_apply: the CHANNEL_CONTROL bits of an apply the host wrote and the
 *	device may have taken (answered, its answer lost, or its transfer
 *	failed), not seen complete (APPLY_CONFIGURATION, and CHANNEL_ENABLE
 *	for a switch on, which stays latched until the apply completes),
 *	else 0: while APPLY_CONFIGURATION reads 1, these bits read 1 are
 *	taken for that apply, not for another party's change, until a read
 *	shows APPLY_CONFIGURATION 0; a channel reset written does not clear
 *	it. An apply of another party that begins after the host's completed
 *	unseen, before the host reads the register again, and latches no bit
 *	the host's write did not is taken for the host's
 * @dev_told: the line that the device switches the channel was logged
 * @config: configuration data
 * @slot: the request slot
 * @tx_buf: encode buffer, under @slot.lock; NULL while the channel has no
 *	buffers (obmf_ch_bufs_alloc())
 * @tx_cap: size of @tx_buf
 * @rx_cap: size of the reply buffer: the largest response payload
 *	accepted
 * @dreq_cap: the largest device request payload accepted, and the size
 *	of each reserved record
 * @dreq_lock: guards the device request fields below
 * @has_bufs: the channel has its buffers: device requests keep their
 *	payload
 * @bufs_gen: counts the channel's buffers, one more at each allocation
 * @queue: queued device requests
 * @kept: device requests a driver kept to answer later
 * @reserve: the reserved records not in use
 * @queued: allocated records on @queue
 * @used: records not in @reserve, queued, delivered or kept
 * @owed: answers owed but not queued, for want of a record
 * @owed_cmd: payload byte 0 of the last owed request
 * @owed_invalid: invalid answers owed to requests that could not be decoded
 * @work: delivers the device requests
 * @reset_work: resets the channel alone, after an answer that could not
 *	be sent (obmf_ch_resets_alone())
 * @reset_due: a channel reset is due: @reset_work is queued or runs, or a
 *	suspend stopped it and the resume runs it again, or the core failed;
 *	@work leaves the requests for it to drop, but at the unbind; under
 *	@dreq_lock
 * @reset_drop: device requests are dropped, from the lost answer and from
 *	the start of each run of @reset_work to the answer of the
 *	CHANNEL_RESET write, or until the core fails, which keeps it set;
 *	set under @dreq_lock;
 *	cleared by the receive path at the write's answer under channel 0's
 *	slot rx_lock without it, and under @dreq_lock by a failed channel
 *	reset;
 *	read under @dreq_lock by obmf_rx_dreq(), in order with its clear,
 *	and by @work, which leaves the requests while it is set, but at the
 *	unbind
 * @dispatch_lock: guards @ops and @publisher; held while a device request
 *	is delivered, while the failed operation is called, and while the
 *	core writes a channel reset itself, across channel 0's lock, so a
 *	publish waits for that write
 * @fdev: the function device, NULL if none
 * @ops: device request operations, set while published
 * @publisher: the function device while published
 * @fwnode: firmware node matched to the channel
 * @cnt: counters
 * @dbg: debugfs directory
 */
struct obmf_channel {
	struct obmf_core *core;
	struct obmf_channel_info info;
	u32 hdr_off;
	u16 status;
	u16 control;
	bool no_device;
	bool bound;
	bool may_be_on;
	bool dev_switched;
	struct mutex ctl_lock; /* the switch, its reset write, the episode */
	bool deferring;
	unsigned int defer_ms;
	unsigned long defer_next;
	unsigned long defer_since;
	unsigned long defer_told;
	unsigned long defer_checks;
	unsigned int defer_gen;
	bool defer_own;
	bool own_reset;
	u8 own_apply;
	bool dev_told;
	u8 *config;
	struct obmf_slot slot;
	u8 *tx_buf;
	size_t tx_cap;
	size_t rx_cap;
	size_t dreq_cap;
#ifdef CONFIG_OBMF_DIALECTS
	/** @rx_dec: a dialect's decoded response, under @slot.rx_lock */
	u8 *rx_dec;
	/** @dreq_dec: a dialect's decoded device request, under @dreq_lock */
	u8 *dreq_dec;
	/** @dec_cap: size of @rx_dec and of @dreq_dec */
	size_t dec_cap;
	/** @dialect_data: the dialect's state for the channel, freed with it */
	void *dialect_data;
#endif
	spinlock_t dreq_lock; /* has_bufs to owed_invalid */
	bool has_bufs;
	u16 bufs_gen;
	struct list_head queue;
	struct list_head kept;
	struct obmf_dreq_rec *reserve[OBMF_DREQ_RESERVE];
	unsigned int queued;
	unsigned int used;
	unsigned int owed;
	u8 owed_cmd;
	unsigned int owed_invalid;
	struct work_struct work;
	struct work_struct reset_work;
	bool reset_due;
	bool reset_drop;
	struct mutex dispatch_lock; /* ops and publisher */
	struct obmf_fdev *fdev;
	const struct obmf_fdev_ops *ops;
	struct obmf_fdev *publisher;
	struct fwnode_handle *fwnode;
	atomic_long_t cnt[OBMF_CH_NR];
	struct dentry *dbg;
};

/**
 * struct obmf_core - one OBMF-ICP device
 * @tp: the transport
 * @dev: the transport's device
 * @state: enum obmf_state; every edge but the one to STOPPED is a
 *	compare-and-exchange, then every slot's rx_lock is taken
 * @inflight_lock: guards @inflight
 * @inflight: calls from function drivers in progress
 * @inflight_wq: woken when @inflight drops to zero
 * @state_wq: woken at every state edge
 * @ch0_lock: serializes channel 0 read-modify-write sequences; a status
 *	read that is one channel 0 read takes none
 * @wq: device request delivery
 * @fail_work: calls each published driver's failed operation after a
 *	transport error stopped the device
 * @bind_work: discovery and the function devices, after probe
 * @reset_flags: OBMF_RESET_*
 * @reset_clear: the channel whose @reset_drop the answer to the channel 0
 *	write now in flight ends; under channel 0's slot rx_lock
 * @bind_err: the result of @bind_work's last run
 * @bind_warns: configuration warnings of @bind_work's last run, logged
 *	or not
 * @added: @bind_work made the core live and added the function devices
 * @released: the transport was asked to give the device up
 * @ch0: channel 0
 * @chans: discovered channels by number, published by @table
 * @table: set once @chans is complete
 * @early_lock: guards @early and @early_cmd
 * @early: OBMF_EARLY_* of the device request kept for each channel number
 *	while @table was not set, to be answered once it is
 * @early_cmd: payload byte 0 of each kept request
 * @version_major: OBMF-ICP major version, BCD; for another wire protocol,
 *	its version as its discovery gives it
 * @version_minor: OBMF-ICP minor version, BCD
 * @vendor_id: VENDOR_ID, a PCI-SIG vendor ID; 0 where the wire protocol
 *	gives none, as a USB vendor ID is not one
 * @device_id: DEVICE_ID
 * @lock_supported: CONFIG_STATUS MANUF_CONFIG_LOCK_SUPPORTED at discovery;
 *	false in a build for the 1.0.0 layout, which does not use it
 * @manuf_locked: CONFIG_STATUS MANUF_CONFIG_LOCKED at discovery; false
 *	in a build for the 1.0.0 layout, which does not use it
 * @device_name: DEVICE_NAME as a string, empty if none; written by
 *	discovery before @table is set
 * @resume_gen: counts the resumes; written only by obmf_core_resume(),
 *	read without a lock by a switch, which ends a deferral episode of
 *	an earlier count
 * @ch0_chunk: largest channel 0 read
 * @mmio_form: enum obmf_mmio_form, the last read response's
 * @reset_failed: channels whose last channel reset failed and that have
 *	sent no answer since; changed by obmf_ch_mark_reset() only
 * @nr_reset_failed: the channels in @reset_failed
 * @state_work: sends the change of obmf/state
 * @state_sent: enum obmf_intf_state, the last value sent, @state_work's own
 * @mmio_warned: a response without the head was reported
 * @cnt: interface counters
 * @events: reported events, logged or not
 * @dbg: debugfs directory
 */
struct obmf_core {
	struct obmf_transport *tp;
	struct device *dev;
	int state;
	spinlock_t inflight_lock; /* inflight */
	unsigned int inflight;
	wait_queue_head_t inflight_wq;
	wait_queue_head_t state_wq;
	struct mutex ch0_lock; /* channel 0 read-modify-write */
	struct workqueue_struct *wq;
	struct work_struct fail_work;
	struct work_struct bind_work;
	unsigned long reset_flags;
	struct obmf_channel *reset_clear;
	int bind_err;
	unsigned int bind_warns;
	bool added;
	bool released;
	struct obmf_channel *ch0;
	struct obmf_channel *chans[OBMF_NR_CHANNELS];
	bool table;
	spinlock_t early_lock; /* early, early_cmd */
	u8 early[OBMF_NR_CHANNELS];
	u8 early_cmd[OBMF_NR_CHANNELS];
	u8 version_major;
	u8 version_minor;
	u16 vendor_id;
	u16 device_id;
	bool lock_supported;
	bool manuf_locked;
	char device_name[33];
	unsigned int resume_gen;
	size_t ch0_chunk;
	int mmio_form;
	DECLARE_BITMAP(reset_failed, OBMF_NR_CHANNELS);
	atomic_t nr_reset_failed;
	struct work_struct state_work;
	int state_sent;
	int mmio_warned;
	atomic_long_t cnt[OBMF_IF_NR];
	atomic_long_t events[OBMF_EV_NR];
	struct dentry *dbg;
};

/* obmf_core.early */
#define OBMF_EARLY_KEPT BIT(0) /* a device request is kept */
#define OBMF_EARLY_EMPTY BIT(1) /* with no payload */

/* obmf_core.reset_flags */
#define OBMF_RESET_GONE 0 /* the device is gone: no channel reset starts */

#if IS_ENABLED(CONFIG_OBMF_KUNIT_TEST)
/* Test-only: at the start of a channel reset, before it checks the state */
extern void (*obmf_core_kunit_ch_reset_start_hook)(struct obmf_core *core);
/*
 * Test-only: in the unbind, after the INIT edge and, for a device that
 * went, its gone mark
 */
extern void (*obmf_core_kunit_unbind_hook)(struct obmf_core *core);
/* Test-only: once a channel reset let the channel's request work run */
extern void (*obmf_core_kunit_ch_reset_hook)(struct obmf_channel *ch);
/* Test-only: before a channel reset calls its driver's channel_reset */
extern void (*obmf_core_kunit_ch_reset_op_hook)(struct obmf_channel *ch);
/* Test-only: before a channel reset writes CHANNEL_RESET itself */
extern void (*obmf_core_kunit_ch_reset_core_hook)(struct obmf_channel *ch);
/* Test-only: with the environment of each obmf/state change sent */
extern void (*obmf_core_kunit_state_hook)(struct obmf_core *core,
					  const char *env);
/* Test-only: in the bind work, after the LIVE edge, before added is set */
extern void (*obmf_core_kunit_live_hook)(struct obmf_core *core);
/*
 * Test-only: in the bind work, before the channel table is published
 * (@published false), and after it, before the device requests kept
 * before it are answered (@published true)
 */
extern void (*obmf_core_kunit_publish_hook)(struct obmf_core *core,
					    bool published);
/*
 * Test-only: in the receive path, for a device request that found no
 * channel table, before it is kept
 */
extern void (*obmf_core_kunit_early_hook)(struct obmf_core *core);
#endif

static inline void obmf_count(struct obmf_core *core, enum obmf_if_counter c)
{
	atomic_long_inc(&core->cnt[c]);
}

void obmf_report_log(struct device *dev, enum obmf_event ev, int ch, long a,
		     long b, struct ratelimit_state *rs, const char *func);

/*
 * Counts @ev, then logs it on @dev: at most DEFAULT_RATELIMIT_BURST lines
 * per DEFAULT_RATELIMIT_INTERVAL from this call site, for all devices.
 * @ch is the channel or -1, @a and @b the event's values. Any context.
 */
#define obmf_report(core, dev, ev, ch, a, b)                                   \
	do {                                                                   \
		static DEFINE_RATELIMIT_STATE(_rs, DEFAULT_RATELIMIT_INTERVAL, \
					      DEFAULT_RATELIMIT_BURST);        \
		enum obmf_event _ev = (ev);                                    \
									       \
		atomic_long_inc(&(core)->events[_ev]);                         \
		obmf_report_log(dev, _ev, ch, a, b, &_rs, __func__);           \
	} while (0)

/* An event the core's state machine bounds: counted, always logged */
static inline void obmf_report_bounded(struct obmf_core *core,
				       struct device *dev, enum obmf_event ev,
				       int ch, long a, long b)
{
	atomic_long_inc(&core->events[ev]);
	obmf_report_log(dev, ev, ch, a, b, NULL, NULL);
}

static inline void obmf_ch_count(struct obmf_channel *ch,
				 enum obmf_ch_counter c)
{
	atomic_long_inc(&ch->cnt[c]);
}

/*
 * Marks the last channel reset of @ch failed, or not; returns whether that
 * changed. Under the channel's lock, so that the count changes in the
 * order the bit does: obmf_core_intf_state() reads the count alone, and a
 * clear counted before its set could hide another channel's mark.
 */
static inline bool obmf_ch_mark_reset(struct obmf_channel *ch, bool failed)
{
	struct obmf_core *core = ch->core;

	lockdep_assert_held(&ch->dreq_lock);
	if (failed) {
		if (test_and_set_bit(ch->info.number, core->reset_failed))
			return false;
		atomic_inc(&core->nr_reset_failed);
	} else {
		if (!test_and_clear_bit(ch->info.number, core->reset_failed))
			return false;
		atomic_dec(&core->nr_reset_failed);
	}
	return true;
}

/* The line a bound device logs, NUL included */
#define OBMF_INFO_LEN 256

/* Configuration warnings a bind logs; the rest are only counted */
#define OBMF_BIND_WARN_MAX 10

/*
 * The register layout the driver is built for, as the bind line and the
 * module information name it
 */
#if IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0)
#define OBMF_LAYOUT_WORD "1.0.0"
#else
#define OBMF_LAYOUT_WORD "errata1"
#endif

/* obmf-core.c */
struct obmf_core *obmf_core_create(struct obmf_transport *tp);
int obmf_core_bind(struct obmf_core *core);
__printf(2, 3) void obmf_bind_warn(struct obmf_core *core, const char *fmt,
				   ...);
const char *obmf_core_layout(const struct obmf_core *core);
void obmf_core_info(struct obmf_core *core, char *buf);
void obmf_core_unbind(struct obmf_core *core, bool attached);
void obmf_core_rx(struct obmf_core *core, const u8 *buf, size_t len);
void obmf_core_rx_notify(struct obmf_core *core, const u8 *buf, size_t len);
void obmf_core_fatal(struct obmf_core *core, int err);
int obmf_core_quiesce(struct obmf_core *core);
int obmf_core_resume(struct obmf_core *core);
int obmf_core_state(struct obmf_core *core);
int obmf_core_intf_state(struct obmf_core *core);
const char *obmf_intf_state_name(int state);
void obmf_core_signal(struct obmf_core *core);

/*
 * Discovery runs before the core is live and takes timeouts, malformed
 * replies and strays as leftovers of an earlier binding; its own failure
 * is logged. Response and message events stay quiet until then. Unbind,
 * suspend and a transport error end it by moving the core out of INIT.
 */
static inline bool obmf_core_discovering(struct obmf_core *core)
{
	return READ_ONCE(core->state) == OBMF_INIT;
}

struct obmf_channel *obmf_ch_alloc(struct obmf_core *core, u8 number,
				   size_t max_req, size_t max_resp,
				   size_t rx_cap, size_t dreq_cap);
void obmf_ch_free(struct obmf_channel *ch);
DEFINE_FREE(obmf_ch, struct obmf_channel *, obmf_ch_free(_T))
int obmf_ch_bufs_alloc(struct obmf_channel *ch);
void obmf_ch_bufs_free(struct obmf_channel *ch);
int obmf_ch_request(struct obmf_channel *ch, u8 cmd, const void *req,
		    size_t req_len, void *resp, size_t resp_cap,
		    size_t *resp_len, unsigned int timeout_ms);
int obmf_ch_owed(struct obmf_channel *ch, u8 cmd, void *resp, size_t resp_cap,
		 size_t *resp_len, unsigned int timeout_ms);
bool obmf_begins(struct obmf_core *core);
int obmf_ended(struct obmf_core *core, bool began, int ret);
void obmf_ch_answer_leftovers(struct obmf_channel *ch);
struct obmf_core *obmf_inflight_enter(struct obmf_core *core);
void obmf_inflight_exit(struct obmf_core *core);
int obmf_slot_wait_late(struct obmf_core *core, struct obmf_slot *slot,
			unsigned int wait_ms);
int obmf_slot_wait_hold(struct obmf_channel *ch, unsigned int timeout_ms);
int obmf_slot_xfer(struct obmf_channel *ch, u8 cmd, size_t len,
		   unsigned int timeout_ms);
bool obmf_dreq_len_ok(const struct obmf_channel *ch, const u8 *data,
		      size_t len);
bool obmf_dreq_add(struct obmf_channel *ch, const u8 *data, size_t len,
		   bool *due);
void obmf_dreq_full(struct obmf_channel *ch, bool due);
void obmf_dreq_owe_invalid(struct obmf_channel *ch);

/* A call from a function driver, waited for by obmf_core_stop() */
DEFINE_CLASS(obmf_inflight, struct obmf_core *, obmf_inflight_exit(_T),
	     obmf_inflight_enter(core), struct obmf_core *core)

/*
 * How long a channel reset waits for CHANNEL_RESET_DONE, and a switch for
 * its APPLY_CONFIGURATION to clear, and the longest sleep between two
 * reads: read_poll_timeout() sleeps a quarter of it at least, so one
 * channel 0 exchange every 10 to 40 ms
 */
#define OBMF_CH_RESET_MS OBMF_DEFAULT_TIMEOUT_MS
#define OBMF_CH_RESET_POLL_MS 40

/* obmf-ctrl.c */
void obmf_copy_name(char *dst, const u8 *src, size_t n);
int obmf_ctrl_read(struct obmf_core *core, u32 addr, void *buf, size_t len);
int obmf_ctrl_write(struct obmf_core *core, u32 addr, const void *buf,
		    size_t len);
int obmf_ctrl_discover(struct obmf_core *core, bool first);
u32 obmf_ch_reg_addr(const struct obmf_channel *ch, enum obmf_ch_reg reg);
bool obmf_ch_switched(const struct obmf_core *core, u8 type, u8 role);
bool obmf_ch_host_switched(const struct obmf_channel *ch);
void obmf_ch_set_dev_switched(struct obmf_channel *ch, bool dev);

/* What a switch of a channel came to */
enum obmf_apply {
	OBMF_APPLY_WRITTEN, /* written and, in Errata 1, taken */
	OBMF_APPLY_DEMOTED, /* nothing written: the device switches it now */
	OBMF_APPLY_DEFERRED, /* nothing written: another party's change */
	OBMF_APPLY_OWN, /* nothing written: the host's reset or apply not done */
	OBMF_APPLY_SUSPENDED, /* the device is suspended */
	OBMF_APPLY_NOT_TAKEN, /* answered, CHANNEL_ENABLED not as written */
	OBMF_APPLY_FAILED, /* a channel 0 exchange failed: its errno */
};

enum obmf_apply obmf_ch_apply(struct obmf_channel *ch, bool on, bool once,
			      int *err);
int obmf_ch_enable(struct obmf_channel *ch, bool on);

/* obmf-bus.c */
void obmf_bus_publish(struct obmf_core *core);
bool obmf_fdev_serves(u8 type, u8 role);
void obmf_bus_add(struct obmf_core *core);
void obmf_bus_del(struct obmf_core *core);
void obmf_debugfs_add(struct obmf_core *core);
void obmf_debugfs_del(struct obmf_core *core);
void obmf_debugfs_init(struct dentry *parent);
void obmf_debugfs_exit(void);
extern const struct attribute_group *obmf_intf_groups[];

#endif /* __OBMF_CORE_H */
