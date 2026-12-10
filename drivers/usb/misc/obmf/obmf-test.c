// SPDX-License-Identifier: GPL-2.0-only
/*
 * OBMF-ICP over USB: KUnit tests of the message layer, of channel
 * discovery and of the I2C controller, serial and GPIO drivers, on a fake
 * transport
 */

#include <kunit/device.h>
#include <kunit/fwnode.h>
#include <kunit/of.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/atomic.h>
#include <linux/auxiliary_bus.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio/driver.h>
#include <linux/gpio/machine.h>
#include <linux/hrtimer.h>
#include <linux/i2c.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/irq.h>
#include <linux/jhash.h>
#include <linux/jiffies.h>
#include <linux/kernfs.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/serial.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/string.h>
#include <linux/tracepoint.h>
#include <linux/tty.h>
#include <linux/tty_flip.h>
#include <linux/unaligned.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <trace/events/printk.h>

#include "obmf-core.h"
#include "obmf-kunit.h"

#define FAKE_LOG_LEN 256
#define FAKE_KEEP 72
#define FAKE_STEPS 24
#define FAKE_DEFER 8
#define FAKE_MSG 528
#define FAKE_MEM SZ_8K
#define FAKE_MAX_MSG (OBMF_HDR_LEN + 512)
#define FAKE_WAIT_MS 5000

/* OBMF-ICP 1.0.0, 5.3, Table 5 */
#define FAKE_SHORT_READ 0
#define FAKE_SHORT_WRITE 1

/* OBMF-ICP 1.0.0, 5.15, Tables 64 and 65: the same in either layout */
#define FAKE_CH0_DEVICE_ID 0x04
#define FAKE_CH0_NUM 0x26
#define FAKE_CH_ROLE 0x12

/*
 * The fake's registers from CONFIG_STATUS and CHANNEL_STATUS on, where
 * the build's layout has them, so that every case runs on it; the rows
 * of obmf_test_layout_*() check that layout against the text
 */
#define FAKE_CH0_OFFSETS OBMF_CH0_TABLE
#define FAKE_CH_STATUS OBMF_CH_STATUS
#define FAKE_CH_CONTROL OBMF_CH_CONTROL
#define FAKE_CH_SPEC_STATUS OBMF_CH_SPECIFIC_STATUS
#define FAKE_CH_SPEC_CONTROL OBMF_CH_SPECIFIC_CONTROL
#define FAKE_CH_MAX_REQ OBMF_CH_MAX_REQUEST
#define FAKE_CH_MAX_RESP OBMF_CH_MAX_RESPONSE
#define FAKE_CH_CONFIG_SIZE OBMF_CH_CONFIG_SIZE
#define FAKE_CH_HDR_LEN OBMF_CH_HDR_LEN

/*
 * What a payload limit counts beyond the payload in the build's layout,
 * written here for the cases that check a limit, never taken from the
 * driver: 4 in the 1.0.0 layout, whose limits are read as counting the
 * 4-byte message header (Table 3), which the 1.0.0 text does not say
 * (OBMF-ICP 1.0.0, 5.15, Table 65: "the maximum size of a Request"); 0 in
 * Errata 1 (3 Dec 2026), Issue 7: "The 4-byte OBMF-ICP Message header (Table 3)
 * is not included"
 */
#if IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0)
#define FAKE_LIMIT_HDR 4
#else
#define FAKE_LIMIT_HDR 0
#endif

/* The layout word of the bind line, and the line's start before the list */
#if IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0)
#define FAKE_LAYOUT " (layout 1.0.0)"
#else
#define FAKE_LAYOUT " (layout errata1)"
#endif
#define INFO_DEV(name) "OBMF-ICP 1.0 device '" name "'" FAKE_LAYOUT

/*
 * The low byte of the CHANNEL_CONTROL write that switches a channel on,
 * and off; and what the register reads once the device took a switch on
 * or a reset written with CHANNEL_ENABLE, and on a channel the fake's
 * layout gives on (fake_layout()): in the 1.0.0 layout
 * CHANNEL_ENABLE is a level; in Errata 1 (3 Dec 2026) it is a latch an apply
 * takes (Issue 7, Table 65), so the switch is an apply, and the register reads
 * 0 once it is done
 */
#if IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0)
#define FAKE_SW_ON OBMF_CH_CONTROL_ENABLE
#define FAKE_SW_OFF 0
#define FAKE_CTL_TAKEN OBMF_CH_CONTROL_ENABLE
#else
#define FAKE_SW_ON (OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_APPLY)
#define FAKE_SW_OFF OBMF_CH_CONTROL_APPLY
#define FAKE_CTL_TAKEN 0
#endif

/*
 * The low byte of the channel reset's write when the host keeps the
 * channel on, and the switch-ons that follow it: in the 1.0.0 layout the
 * reset carries CHANNEL_ENABLE and nothing follows; in Errata 1 (3 Dec 2026)
 * the reset is written alone (it clears the latch, Issue 7, Table 65) and the
 * channel is switched on again after it
 */
#if IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0)
#define FAKE_RESET_ON (OBMF_CH_CONTROL_RESET | OBMF_CH_CONTROL_ENABLE)
#define FAKE_RESWITCH 0
#else
#define FAKE_RESET_ON OBMF_CH_CONTROL_RESET
#define FAKE_RESWITCH 1
#endif
#define FAKE_FIRST_CH 0x100

/* OBMF-ICP 1.0.0, 5.4.1, Table 18 */
#define FAKE_GPIO_INTERRUPT_NOTIFY 4
#define FAKE_GPIO_DATAGRAM 5

/* OBMF-ICP 1.0.0, 5.5.2, Table 23 */
#define FAKE_SERIAL_NACK 0x01

enum fake_ev {
	FAKE_START,
	FAKE_STOP,
	FAKE_QUIESCE,
	FAKE_RESUME,
	FAKE_SEND,
	FAKE_RX,
	FAKE_STOP_RX,
};

/* One logged event; for messages the first FAKE_KEEP bytes */
struct fake_rec {
	enum fake_ev ev;
	ktime_t t;
	size_t len;
	unsigned int timeout_ms;
	u8 msg[FAKE_KEEP];
};

enum fake_how {
	FAKE_INLINE,
	FAKE_TIMER,
	FAKE_WORK,
	FAKE_NEVER,
};

/**
 * struct fake_step - what the fake does with one request on channels 1-255
 * @send_ret: what send returns
 * @raced: reply inside send even though @send_ret is an error
 * @how: inside send, from an hrtimer, from a work item, or never
 * @delay_ms: delay of a reply from an hrtimer or a work item
 * @count: replies sent, 0 for one; the second differs in its last byte
 * @status: header status of the reply
 * @channel: channel of the reply, -1 for the request's
 * @echo: the reply payload starts with the request's command byte
 * @fill: payload byte k is k ^ 0x5a instead of @payload[k]
 * @spi_read: an SPI answer: the request's read size, then byte k of the
 *	data is k ^ 0x5a; @plen and @fill are set from it
 * @plen: payload length after the echo byte
 * @payload: payload after the echo byte
 */
struct fake_step {
	int send_ret;
	bool raced;
	enum fake_how how;
	unsigned int delay_ms;
	unsigned int count;
	u8 status;
	int channel;
	bool echo;
	bool fill;
	bool spi_read;
	size_t plen;
	u8 payload[16];
};

struct obmf_fake;

/* A reply sent later, from an hrtimer (atomic) or a work item (process) */
struct fake_defer {
	struct obmf_fake *f;
	struct hrtimer timer;
	struct delayed_work work;
	bool busy;
	size_t len;
	u8 msg[FAKE_MSG];
};

/* A function driver's device request operation, published by hand */
struct obmf_test_fn {
	struct obmf_fdev fdev;
	atomic_t calls;
	bool hold;
	bool keep;
	/* answers, then returns -EINPROGRESS as if it had kept the request */
	bool answer_keep;
	bool ignore;
	struct obmf_dreq *kept;
	struct completion entered;
	struct completion release;
	u8 cmd;
	int answer_ret;
	atomic_t failed;
	bool failed_in_work;
	int failed_errno;
};

struct obmf_fake {
	struct kunit *test;
	struct obmf_transport tp;
	struct obmf_core *core;
	bool attached;
	struct workqueue_struct *callwq;
	spinlock_t lock; /* log, counts, steps, deferred replies, channel 0 */
	wait_queue_head_t wq;
	struct fake_rec log[FAKE_LOG_LEN];
	unsigned int nlog;
	bool nolog;
	unsigned int sends;
	/* sends per channel number, the message's first byte */
	unsigned int ch_sends[U8_MAX + 1];
	unsigned int quiesced_sends;
	/*
	 * sendlog: hashes of every action of the host on the transport, in
	 * the log or not, and of each channel's sends
	 */
	u32 sl_hash;
	unsigned int sl_n;
	unsigned int sl_unlogged;
	u32 sl_ch_hash[U8_MAX + 1];
	unsigned int sl_ch_n[U8_MAX + 1];
	bool stopped;
	bool quiesced;
	int resume_ret;
	/*
	 * A send sleeps send_sleep_ms, at most its own timeout, and then
	 * fails with send_sleep_ret if set: with -ETIMEDOUT, a device that
	 * takes no data. Only on the channels in send_sleep_chans, a bit
	 * each, if any are set.
	 */
	unsigned int send_sleep_ms;
	int send_sleep_ret;
	unsigned long send_sleep_chans;
	bool send_until_unbind;
	int answer_ret;
	/* answer_ret fails one answer only */
	bool answer_once;
	/* a channel whose requests get no reply, after their step's send */
	int silent_ch;
	struct fake_step steps[FAKE_STEPS];
	unsigned int nsteps;
	unsigned int step;
	struct fake_step dflt;
	struct fake_defer defer[FAKE_DEFER];

	/*
	 * channel 0: the configuration space and its faults; addresses from
	 * hi_base up (if set) are the last bytes of mem
	 */
	u8 *mem;
	size_t mem_len;
	u32 hi_base;
	/* channel 0 answered with the head of Table 5 (the default) */
	bool head;
	/*
	 * a device held to the least it must take: a read whose response
	 * payload, the head included, is over 64 bytes or whose response is
	 * over the read transfer size is refused as a size it does not
	 * support, and counted
	 */
	bool ch0_least;
	unsigned int ch0_refused;
	unsigned int reads;
	unsigned int hdr_reads;
	int read_ret;
	/* the read numbered read_fail_at fails read_fail_ret, counted */
	unsigned int read_fail_at;
	int read_fail_ret;
	unsigned int read_failed;
	unsigned int drop_read;
	/* the read answered with the timeout status */
	unsigned int status_read;
	bool drop_hdr;
	unsigned int bump_from;
	unsigned int bump_to;
	bool stale_first;
	bool stale_hdr;
	/*
	 * a channel 0 answer an earlier binding left on the device, sent
	 * this long after the start (0: none), and a second one at stray2_ms
	 */
	unsigned int stray_ms;
	unsigned int stray2_ms;
	/* a serial write on channel 2 sent this long after the start (0: none) */
	unsigned int stray_dreq_ms;
	/* the read answered this long after it was sent, past its wait */
	unsigned int late_read;
	unsigned int late_ms;
	unsigned int ch0_delay_ms;
	/* what a channel 0 write's send returns, the write logged and lost */
	int ch0_write_ret;
	/* what a channel 0 write's send returns, the write taken: no answer */
	int ch0_taken_ret;
	/* a channel 0 write taken and sent, its answer lost on the way */
	bool ch0_lost;
	/* channel 0 writes while watch_ch is published, and while not */
	struct obmf_channel *watch_ch;
	unsigned int watch_pub;
	unsigned int watch_unpub;
	unsigned int fatal_hdr;
	bool fatal_armed;
	/*
	 * CHANNEL_RESET of channel chreset_nr, as a device takes it: counted,
	 * RESET_DONE set (unless chreset_never) and cleared when read;
	 * chreset_stale, a request of that channel the device sent before
	 * the reset, reaches the host before the write's answer
	 */
	int chreset_nr;
	bool chreset_never;
	/*
	 * Errata 1 (3 Dec 2026): what the reset reapplies, "from its persistent
	 * values (or default values ...)": CHANNEL_ENABLED rs_on (our
	 * gadget: off); RUNTIME_CONFIG_SUPPORTED kept (rs_runtime 0), set
	 * (1) or cleared (-1); rs_hold, a reset that never completes, its
	 * CHANNEL_RESET read 1 until the case clears it; rs_ignore_off, a
	 * device that ignores a reset of a disabled channel, no RESET_DONE
	 */
	bool rs_on;
	int rs_runtime;
	bool rs_hold;
	bool rs_ignore_off;
	/*
	 * Errata 1 (fake_apply()): applies taken; an apply refused, as a
	 * device refuses a configuration (CHANNEL_ENABLED unchanged); an
	 * apply done only after apply_late reads of its CHANNEL_CONTROL
	 * (UINT_MAX: never), the channel late_nr, late_left reads to go;
	 * a write of that register meanwhile keeps it in progress and
	 * starts no second one
	 */
	unsigned int applies;
	bool apply_refuse;
	unsigned int apply_late;
	int late_nr;
	unsigned int late_left;
	/*
	 * An image at a layout's literal offsets (lay_image()): the table,
	 * CHANNEL_STATUS and CHANNEL_CONTROL the fake reads are there, and it
	 * takes a CHANNEL_RESET only with CHANNEL_ENABLE in the same write
	 */
	bool lay;
	u8 lay_table, lay_status, lay_control;
	/* the CHANNEL_RESET write refused with this status, not taken */
	u8 chreset_status;
	/* every channel 0 write refused with this status, not taken */
	u8 ch0_write_status;
	unsigned int chresets;
	/*
	 * Called for each channel 0 write the fake took, with its first
	 * byte, and each read, before the answer; in the sender's thread
	 */
	void (*ch0_hook)(struct obmf_fake *f, bool write, u32 addr, u8 val);
	/*
	 * Called for each request on a channel other than 0, in the
	 * sender's thread, in place of the steps; its return is the send's.
	 * ch_priv is the hook's own.
	 */
	int (*ch_hook)(struct obmf_fake *f, const u8 *msg, size_t len);
	void *ch_priv;
	u8 chreset_stale[8];
	size_t chreset_stale_len;

	/* a message the quiesce operation delivers before it returns */
	u8 q_msg[16];
	size_t q_len;

	/* checks run inside the stop operation */
	bool probe_stop;
	struct obmf_channel *probe_ch;
	int stop_state;
	int stop_state_after;
	long stop_fatals;
	int stop_req_ret;
	unsigned int stop_sends_before;
	unsigned int stop_sends_after;
	bool stop_respond;
	int stop_respond_ret;
	int stop_out;
	/* a device request whose work runs after the stop */
	struct obmf_channel *stop_dreq_ch;
	long stop_dreq_answers;
	long stop_dreq_errors;
	/*
	 * sends refused after the stop, from any context; fake_unbind()
	 * expects none unless the case sets late_send_ok and says why
	 */
	atomic_t sends_after_stop;
	bool late_send_ok;
	/*
	 * chan() gives no channel the buffers a driver's enable would;
	 * test_fn_publish() still does
	 */
	bool lazy;
	long stop_events[OBMF_EV_NR];

	/*
	 * the release operation's calls; with release_unbinds it unbinds
	 * from a work under dev_lock, as the USB transport does
	 */
	atomic_t releases;
	bool release_unbinds;
	struct work_struct release_work;
	struct completion release_done;
	unsigned int released;
	/* the USB device's lock, which every unbind holds */
	struct mutex dev_lock;
	/* the release operation waits for release_go */
	bool release_hold;
	struct completion release_entered;
	struct completion release_go;
	/* what the transport's start returns */
	int start_ret;

	struct hrtimer fatal_timer;
	int fatal_err;

	struct obmf_test_fn fn;
};

static long ch_cnt(struct obmf_channel *ch, enum obmf_ch_counter c)
{
	return atomic_long_read(&ch->cnt[c]);
}

static long if_cnt(struct obmf_core *core, enum obmf_if_counter c)
{
	return atomic_long_read(&core->cnt[c]);
}

static long ev_cnt(struct obmf_core *core, enum obmf_event ev)
{
	return atomic_long_read(&core->events[ev]);
}

#define TEST_LOG_LINES 32
#define TEST_LOG_LINE 256

/*
 * The kernel log lines of one device in the running case, as the console
 * tracepoint passes them: works and timers log too, and a static stub
 * sees only the case's own thread. Each case has its own probe and keeps
 * only the lines of its device, as an earlier device of the case can
 * still log.
 */
struct test_log {
	raw_spinlock_t lock;
	int reg;
	char dev[48];
	char dev2[48];
	unsigned int n;
	unsigned int lost;
	char line[TEST_LOG_LINES][TEST_LOG_LINE];
};

/* Called with interrupts off, from every printk */
static void test_log_probe(void *data, const char *buf, size_t len)
{
	struct test_log *log = data;
	unsigned long flags;

	/* No line of ours comes from NMI, which could find the lock held */
	if (in_nmi())
		return;
	raw_spin_lock_irqsave(&log->lock, flags);
	if ((log->dev[0] && strnstr(buf, log->dev, len)) ||
	    (log->dev2[0] && strnstr(buf, log->dev2, len))) {
		/* @buf is not NUL-terminated */
		if (log->n < TEST_LOG_LINES)
			strscpy(log->line[log->n++], buf,
				min(len + 1, sizeof(log->line[0])));
		else
			log->lost++;
	}
	raw_spin_unlock_irqrestore(&log->lock, flags);
}

/* Sets up @log, the start of what test->priv points to */
static void test_log_init(struct kunit *test, struct test_log *log)
{
	raw_spin_lock_init(&log->lock);
	log->reg = register_trace_console(test_log_probe, log);
	test->priv = log;
}

static void test_log_exit(struct kunit *test)
{
	struct test_log *log = test->priv;

	if (log && !log->reg) {
		unregister_trace_console(test_log_probe, log);
		tracepoint_synchronize_unregister();
	}
}

/*
 * From now on, keep the lines of @dev. Without printk or tracepoints
 * there are none, and a case that counts lines is skipped here, before
 * it acts: a skip later would hide its failures.
 */
static struct test_log *test_log_start(struct kunit *test, struct device *dev)
{
	struct test_log *log = test->priv;

	if (!IS_ENABLED(CONFIG_PRINTK) || log->reg)
		kunit_skip(test, "needs CONFIG_PRINTK and CONFIG_TRACEPOINTS");
	scoped_guard(raw_spinlock_irqsave, &log->lock) {
		snprintf(log->dev, sizeof(log->dev), " %s: ", dev_name(dev));
		log->dev2[0] = '\0';
		log->n = 0;
		log->lost = 0;
	}
	return log;
}

/* Keeps the lines of @dev too, as test_log_start() keeps its device's */
static void __maybe_unused test_log_also(struct test_log *log,
					 struct device *dev)
{
	guard(raw_spinlock_irqsave)
		(&log->lock);
	snprintf(log->dev2, sizeof(log->dev2), " %s: ", dev_name(dev));
}

static void test_log_exit_action(void *data)
{
	test_log_exit(data);
}

/* A log for a case of a suite without one, from now on */
static struct test_log *test_log_case(struct kunit *test, struct device *dev)
{
	struct test_log *log = kunit_kzalloc(test, sizeof(*log), GFP_KERNEL);
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, log);
	KUNIT_ASSERT_NULL(test, test->priv);
	test_log_init(test, log);
	ret = kunit_add_action_or_reset(test, test_log_exit_action, test);
	KUNIT_ASSERT_EQ(test, ret, 0);
	return test_log_start(test, dev);
}

/* Lines in @log, since test_log_start(), that contain @text */
static int test_log_lines(struct kunit *test, struct test_log *log,
			  const char *text)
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

/* Waits up to @ms for @n lines that test_log_lines() counts */
static int test_log_wait(struct kunit *test, struct test_log *log,
			 const char *text, int n, unsigned int ms)
{
	unsigned int t;

	for (t = 0; t < ms / 100; t++) {
		if (test_log_lines(test, log, text) >= n)
			break;
		msleep(100);
	}
	return test_log_lines(test, log, text);
}

/*
 * Records of @ch held by queued, delivered or kept device requests; a
 * channel without its buffers has no reserve to take from
 */
static int dreq_out(struct obmf_channel *ch)
{
	int i, n;

	guard(spinlock_irqsave)
		(&ch->dreq_lock);
	n = ch->queued;
	for (i = 0; ch->has_bufs && i < OBMF_DREQ_RESERVE; i++)
		n += !ch->reserve[i];
	return n;
}

/*
 * sendlog=1: each fake hashes what the host does on its transport, in
 * order: every send's length and bytes, and every start, stop, quiesce,
 * resume and receive stop; and, per channel, that channel's sends. The
 * fake's own replies are left out, and so are the times and the send
 * timeouts. At the end of its case, after its unbind, the fake logs the
 * hashes with their counts, so runs of two builds can be compared case
 * by case: a send added, dropped, changed or moved changes them, past the
 * end of the log and where a case stops the log too. sendlog=2 logs each
 * record of the log as well. The other suites' fakes hash the same way
 * (obmf-kunit.h).
 */
unsigned int obmf_test_sendlog;
module_param_named(sendlog, obmf_test_sendlog, uint, 0400);
MODULE_PARM_DESC(sendlog,
		 "log the host's actions per fake: 1 hashes, 2 records too");

static u32 fake_sendlog_hash(enum fake_ev ev, const u8 *msg, size_t len, u32 h)
{
	h = jhash_2words(ev, len, h);
	return msg && len ? jhash(msg, len, h) : h;
}

/* Under the fake's lock */
static void fake_sendlog_add(struct obmf_fake *f, enum fake_ev ev,
			     const u8 *msg, size_t len)
{
	f->sl_hash = fake_sendlog_hash(ev, msg, len, f->sl_hash);
	f->sl_n++;
	if (f->nolog || f->nlog == FAKE_LOG_LEN)
		f->sl_unlogged++;
	if (ev != FAKE_SEND)
		return;
	f->sl_ch_hash[*msg] =
		fake_sendlog_hash(ev, msg, len, f->sl_ch_hash[*msg]);
	f->sl_ch_n[*msg]++;
}

static void fake_log(struct obmf_fake *f, enum fake_ev ev, const u8 *msg,
		     size_t len, unsigned int timeout_ms)
{
	struct fake_rec *r;

	scoped_guard(spinlock_irqsave, &f->lock) {
		if (ev == FAKE_SEND) {
			f->sends++;
			f->ch_sends[*msg]++;
			if (f->quiesced)
				f->quiesced_sends++;
		}
		if (obmf_test_sendlog && ev != FAKE_RX)
			fake_sendlog_add(f, ev, msg, len);
		if (!f->nolog && f->nlog < FAKE_LOG_LEN) {
			r = &f->log[f->nlog++];
			r->ev = ev;
			r->t = ktime_get();
			r->len = len;
			r->timeout_ms = timeout_ms;
			if (msg)
				memcpy(r->msg, msg,
				       min_t(size_t, len, FAKE_KEEP));
		}
	}
	wake_up(&f->wq);
}

/* Index of the next record at or after @from, -1 if none */
static int fake_find(struct obmf_fake *f, int from, enum fake_ev ev, int ch,
		     int answer)
{
	struct fake_rec *r;
	int i;

	guard(spinlock_irqsave)
		(&f->lock);
	for (i = max(from, 0); i < f->nlog; i++) {
		r = &f->log[i];
		if (r->ev != ev)
			continue;
		if (ev == FAKE_SEND || ev == FAKE_RX) {
			if (ch >= 0 && r->msg[0] != ch)
				continue;
			if (ev == FAKE_SEND && answer >= 0 &&
			    !!(r->msg[1] & OBMF_HDR_RQRESP) != answer)
				continue;
		}
		return i;
	}
	return -1;
}

static int fake_count(struct obmf_fake *f, enum fake_ev ev, int ch, int answer)
{
	int i = -1, n = 0;

	while ((i = fake_find(f, i + 1, ev, ch, answer)) >= 0)
		n++;
	return n;
}

/* The channel 0 writes sent */
static int ch0_writes(struct obmf_fake *f)
{
	int i = -1, n = 0;

	while ((i = fake_find(f, i + 1, FAKE_SEND, 0, 0)) >= 0)
		n += f->log[i].msg[4] == FAKE_SHORT_WRITE;
	return n;
}

/* The first byte of channel 0 write @k (from 0), U8_MAX if none */
static u8 ch0_write_byte(struct obmf_fake *f, int k)
{
	int i = -1;

	while ((i = fake_find(f, i + 1, FAKE_SEND, 0, 0)) >= 0) {
		if (f->log[i].msg[4] != FAKE_SHORT_WRITE || k--)
			continue;
		return f->log[i].msg[10];
	}
	return U8_MAX;
}

static unsigned int fake_nlog(struct obmf_fake *f)
{
	guard(spinlock_irqsave)
		(&f->lock);
	return f->nlog;
}

/* Waits until @n messages were sent */
static bool fake_wait_sends(struct obmf_fake *f, unsigned int n)
{
	return wait_event_timeout(f->wq, READ_ONCE(f->sends) >= n,
				  msecs_to_jiffies(FAKE_WAIT_MS));
}

/* Any context; never after the stop operation */
static void fake_rx(struct obmf_fake *f, const u8 *msg, size_t len)
{
	fake_log(f, FAKE_RX, msg, len, 0);
	obmf_core_rx(f->core, msg, len);
}

static enum hrtimer_restart fake_defer_timer(struct hrtimer *t)
{
	struct fake_defer *d = container_of(t, struct fake_defer, timer);

	fake_rx(d->f, d->msg, d->len);
	WRITE_ONCE(d->busy, false);
	wake_up(&d->f->wq);
	return HRTIMER_NORESTART;
}

static void fake_defer_work(struct work_struct *w)
{
	struct fake_defer *d =
		container_of(to_delayed_work(w), struct fake_defer, work);

	fake_rx(d->f, d->msg, d->len);
	WRITE_ONCE(d->busy, false);
	wake_up(&d->f->wq);
}

static bool fake_idle(struct obmf_fake *f)
{
	int i;

	for (i = 0; i < FAKE_DEFER; i++)
		if (READ_ONCE(f->defer[i].busy))
			return false;
	return true;
}

/* Waits until every deferred reply has been delivered */
static bool fake_wait_idle(struct obmf_fake *f)
{
	return wait_event_timeout(f->wq, fake_idle(f),
				  msecs_to_jiffies(FAKE_WAIT_MS));
}

static void fake_deliver(struct obmf_fake *f, enum fake_how how,
			 unsigned int delay_ms, const u8 *msg, size_t len)
{
	struct fake_defer *d = NULL;
	int i;

	if (how == FAKE_NEVER)
		return;
	if (how == FAKE_INLINE) {
		fake_rx(f, msg, len);
		return;
	}
	scoped_guard(spinlock_irqsave, &f->lock) {
		for (i = 0; i < FAKE_DEFER; i++) {
			if (!f->defer[i].busy) {
				d = &f->defer[i];
				d->busy = true;
				break;
			}
		}
	}
	if (!d) {
		KUNIT_FAIL(f->test, "no room for a deferred reply");
		return;
	}
	memcpy(d->msg, msg, len);
	d->len = len;
	if (how == FAKE_TIMER)
		hrtimer_start(&d->timer, ms_to_ktime(delay_ms),
			      HRTIMER_MODE_REL);
	else
		queue_delayed_work(system_dfl_wq, &d->work,
				   msecs_to_jiffies(delay_ms));
}

/* No upcall after this returns */
static void fake_cancel(struct obmf_fake *f)
{
	int i;

	for (i = 0; i < FAKE_DEFER; i++) {
		hrtimer_cancel(&f->defer[i].timer);
		cancel_delayed_work_sync(&f->defer[i].work);
		WRITE_ONCE(f->defer[i].busy, false);
	}
	hrtimer_cancel(&f->fatal_timer);
}

static size_t fake_msg(u8 *out, u8 ch, u8 status, const u8 *payload,
		       size_t plen)
{
	out[0] = ch;
	out[1] = status;
	put_unaligned_le16(plen, out + 2);
	if (plen)
		memcpy(out + OBMF_HDR_LEN, payload, plen);
	return OBMF_HDR_LEN + plen;
}

/* A message from the device, delivered now from the test's context */
static void fake_inject(struct obmf_fake *f, u8 ch, u8 status, const u8 *data,
			size_t len)
{
	u8 msg[FAKE_KEEP];

	fake_rx(f, msg, fake_msg(msg, ch, status, data, len));
}

static u32 fake_ch_off(struct obmf_fake *f, int nr);

/* Channel @nr's CHANNEL_STATUS and CHANNEL_CONTROL; under the fake's lock */
static u8 *fake_st(struct obmf_fake *f, int nr)
{
	return f->mem + fake_ch_off(f, nr) +
	       (f->lay ? f->lay_status : FAKE_CH_STATUS);
}

static u8 *fake_ctl(struct obmf_fake *f, int nr)
{
	return f->mem + fake_ch_off(f, nr) +
	       (f->lay ? f->lay_control : FAKE_CH_CONTROL);
}

/* Errata 1: CHANNEL_STATUS bits set and cleared; under the fake's lock */
static void fake_st_bits(struct obmf_fake *f, int nr, u16 set, u16 clear)
{
	u8 *p = fake_st(f, nr);

	put_unaligned_le16((get_unaligned_le16(p) & ~clear) | set, p);
}

/* Errata 1 (3 Dec 2026), Issue 7: CHANNEL_ENABLED; under the fake's lock */
static void fake_set_enabled(struct obmf_fake *f, int nr, bool on)
{
	fake_st_bits(f, nr, on ? OBMF_CH_STATUS_ENABLED : 0,
		     on ? 0 : OBMF_CH_STATUS_ENABLED);
}

/* Errata 1, Issue 7: whether channel @nr is on; under the fake's lock */
static bool fake_enabled(struct obmf_fake *f, int nr)
{
	return get_unaligned_le16(fake_st(f, nr)) & OBMF_CH_STATUS_ENABLED;
}

/*
 * The channel whose CHANNEL_CONTROL a channel 0 access of @n bytes at
 * @addr covers, 0 for none; under the fake's lock
 */
static int fake_ctl_nr(struct obmf_fake *f, u32 addr, size_t n)
{
	u32 table = f->lay ? f->lay_table : FAKE_CH0_OFFSETS, ctl;
	int nr;

	for (nr = 1; nr <= f->mem[FAKE_CH0_NUM]; nr++) {
		if (table + 4 * nr > f->mem_len || !fake_ch_off(f, nr))
			continue;
		ctl = fake_ch_off(f, nr) +
		      (f->lay ? f->lay_control : FAKE_CH_CONTROL);
		if (addr <= ctl && ctl < addr + n)
			return nr;
	}
	return 0;
}

/*
 * Errata 1 (3 Dec 2026), Issue 7, Table 65: an apply of channel @nr. "The apply
 * uses the values of CHANNEL_ENABLE and RUNTIME_CONFIG_DISABLE that are
 * set when this bit is written"; CHANNEL_ENABLED is "Updated when a
 * configuration is applied"; the latches are "self-clearing after
 * apply"; with RUNTIME_CONFIG_SUPPORTED 0 "apply requests for that
 * channel are ignored" (5.15, runtime step 2a). Issue 6: an apply takes
 * MANUF_PERSIST_ON_APPLY on a device that can lock its configuration.
 * Under the fake's lock.
 */
static void fake_apply(struct obmf_fake *f, int nr)
{
	u8 *c = fake_ctl(f, nr), *ccp = f->mem + OBMF_CH0_CONFIG_CONTROL;
	u16 st = get_unaligned_le16(fake_st(f, nr));
	u16 cs = get_unaligned_le16(f->mem + OBMF_CH0_CONFIG_STATUS);
	u16 cc = get_unaligned_le16(ccp);

	if (st & OBMF_CH_STATUS_RUNTIME_SUPPORTED && !f->apply_refuse) {
		fake_set_enabled(f, nr, *c & OBMF_CH_CONTROL_ENABLE);
		f->applies++;
		if (cs & OBMF_CH0_STATUS_LOCK_SUPPORTED)
			cc &= ~OBMF_CH0_CONTROL_PERSIST_ON_APPLY;
		put_unaligned_le16(cc, ccp);
	}
	*c &= ~(OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_APPLY |
		OBMF_CH_CONTROL_RUNTIME_DISABLE);
}

/* An Errata 1 write of @len bytes at @addr, after the fake stored it */
static void fake_apply_write(struct obmf_fake *f, u32 addr, size_t len)
{
	int nr;

	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		return;
	guard(spinlock_irqsave)(&f->lock);
	nr = fake_ctl_nr(f, addr, len);
	/* A write does not end an apply in progress: it reads 1 until done */
	if (nr && nr == f->late_nr) {
		*fake_ctl(f, nr) |= OBMF_CH_CONTROL_APPLY;
		return;
	}
	if (!nr || !(*fake_ctl(f, nr) & OBMF_CH_CONTROL_APPLY))
		return;
	if (f->apply_late) {
		f->late_nr = nr;
		f->late_left = f->apply_late;
		return;
	}
	fake_apply(f, nr);
}

/*
 * A read of @n bytes at @addr: a late apply is done once its
 * CHANNEL_CONTROL was read apply_late times; under the fake's lock
 */
static void fake_apply_read(struct obmf_fake *f, u32 addr, size_t n)
{
	if (!f->late_nr || fake_ctl_nr(f, addr, n) != f->late_nr)
		return;
	if (f->late_left == UINT_MAX)
		return;
	if (f->late_left) {
		f->late_left--;
		return;
	}
	fake_apply(f, f->late_nr);
	f->late_nr = 0;
}

/* A channel 0 write of @len bytes at @addr, after the fake stored it */
static void fake_chreset_write(struct obmf_fake *f, u32 addr, size_t len)
{
	bool v100 = IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0);
	u16 rt = OBMF_CH_STATUS_RUNTIME_SUPPORTED;
	int nr = READ_ONCE(f->chreset_nr);
	u32 ctl;
	u8 *p;

	if (!nr || !len)
		return;
	ctl = fake_ch_off(f, nr) + (f->lay ? f->lay_control : FAKE_CH_CONTROL);
	p = f->mem + ctl;
	if (addr != ctl || !(*p & OBMF_CH_CONTROL_RESET) ||
	    (f->lay && v100 && !(*p & OBMF_CH_CONTROL_ENABLE)))
		return;
	scoped_guard(spinlock_irqsave, &f->lock) {
		if (!v100 && f->rs_ignore_off && !fake_enabled(f, nr)) {
			*p &= ~OBMF_CH_CONTROL_RESET;
			return;
		}
		f->chresets++;
		if (!v100 && f->rs_hold)
			return;
		*p &= ~OBMF_CH_CONTROL_RESET;
		/*
		 * Errata 1 (3 Dec 2026): the reset clears the latches and
		 * reapplies the persistent or default configuration, whatever
		 * the write's CHANNEL_ENABLE
		 */
		if (!v100) {
			fake_set_enabled(f, nr, f->rs_on);
			fake_st_bits(f, nr, f->rs_runtime > 0 ? rt : 0,
				     f->rs_runtime < 0 ? rt : 0);
			*p &= ~(OBMF_CH_CONTROL_ENABLE |
				OBMF_CH_CONTROL_LOCK_REQ |
				OBMF_CH_CONTROL_RUNTIME_DISABLE);
		}
		if (!f->chreset_never)
			f->mem[fake_ch_off(f, nr) +
			       (f->lay ? f->lay_status : FAKE_CH_STATUS)] |=
				OBMF_CH_STATUS_RESET_DONE;
	}
	if (f->chreset_stale_len)
		fake_inject(f, nr, 0, f->chreset_stale, f->chreset_stale_len);
}

/* RESET_DONE is cleared when read */
static void fake_chreset_read(struct obmf_fake *f, u32 addr, size_t n)
{
	int nr = READ_ONCE(f->chreset_nr);
	u32 st;

	if (!nr)
		return;
	st = fake_ch_off(f, nr) + (f->lay ? f->lay_status : FAKE_CH_STATUS);
	if (addr <= st && st < addr + n)
		f->mem[st] &= ~OBMF_CH_STATUS_RESET_DONE;
}

static int fake_ch0(struct obmf_fake *f, const u8 *msg, size_t len)
{
	static const u8 stale[10] = { 0xee, 0xee, 0xee, 0xee, 0xee,
				      0xee, 0xee, 0xee, 0xee, 0xee };
	static const u8 whead[2] = { FAKE_SHORT_WRITE, 0 };
	const u8 *p = msg + OBMF_HDR_LEN;
	size_t plen = len - OBMF_HDR_LEN, n, dlen;
	unsigned int idx, hidx = 0;
	bool over;
	u8 out[OBMF_HDR_LEN + 2 + 64];
	u8 *body = out + OBMF_HDR_LEN;
	u32 addr;
	bool hdr;
	u8 st;

	/*
	 * Called from the core's thread, which a failed assertion must not
	 * end: a short message fails the case and is not read
	 */
	if (plen < 6) {
		KUNIT_FAIL(f->test, "channel 0 message of %zu bytes", len);
		return -EINVAL;
	}
	/* the reserved bytes are 0 */
	KUNIT_EXPECT_EQ(f->test, p[0] & ~7, 0);
	KUNIT_EXPECT_EQ(f->test, p[1], 0);
	addr = get_unaligned_le32(p + 2);
	if (f->hi_base && addr >= f->hi_base)
		addr = f->mem_len - (u32)-addr;

	if (p[0] == FAKE_SHORT_WRITE) {
		if (READ_ONCE(f->ch0_write_ret))
			return READ_ONCE(f->ch0_write_ret);
		st = READ_ONCE(f->ch0_write_status);
		if (st) {
			fake_deliver(f, FAKE_INLINE, 0, out,
				     fake_msg(out, 0, OBMF_HDR_RQRESP | st,
					      NULL, 0));
			return 0;
		}
		dlen = plen - 6;
		if (f->chreset_status && f->chreset_nr && dlen &&
		    addr == fake_ch_off(f, f->chreset_nr) + FAKE_CH_CONTROL &&
		    p[6] & OBMF_CH_CONTROL_RESET) {
			fake_deliver(f, FAKE_INLINE, 0, out,
				     fake_msg(out, 0,
					      OBMF_HDR_RQRESP |
						      f->chreset_status,
					      NULL, 0));
			return 0;
		}
		scoped_guard(spinlock_irqsave, &f->lock) {
			if (addr + dlen <= f->mem_len)
				memcpy(f->mem + addr, p + 6, dlen);
		}
		if (f->ch0_hook && dlen)
			f->ch0_hook(f, true, addr, p[6]);
		fake_chreset_write(f, addr, dlen);
		fake_apply_write(f, addr, dlen);
		if (READ_ONCE(f->ch0_taken_ret))
			return READ_ONCE(f->ch0_taken_ret);
		if (READ_ONCE(f->ch0_lost))
			return 0;
		if (f->watch_ch && READ_ONCE(f->watch_ch->publisher))
			f->watch_pub++;
		else if (f->watch_ch)
			f->watch_unpub++;
		fake_deliver(f, f->ch0_delay_ms ? FAKE_WORK : FAKE_INLINE,
			     f->ch0_delay_ms, out,
			     fake_msg(out, 0, OBMF_HDR_RQRESP, whead,
				      f->head ? sizeof(whead) : 0));
		return 0;
	}

	if (plen != 8) {
		KUNIT_FAIL(f->test, "channel 0 read of %zu bytes", len);
		return -EINVAL;
	}
	n = get_unaligned_le16(p + 6);
	hdr = !addr;
	if (f->ch0_hook)
		f->ch0_hook(f, false, addr, 0);
	scoped_guard(spinlock_irqsave, &f->lock) {
		idx = ++f->reads;
		if (hdr)
			hidx = ++f->hdr_reads;
		if (hdr && f->bump_from && hidx >= f->bump_from &&
		    hidx <= f->bump_to)
			put_unaligned_le16(get_unaligned_le16(f->mem + 4) + 1,
					   f->mem + FAKE_CH0_DEVICE_ID);
	}
	if (idx == 1 && f->read_ret)
		return f->read_ret;
	if (idx == READ_ONCE(f->read_fail_at)) {
		WRITE_ONCE(f->read_failed, f->read_failed + 1);
		return f->read_fail_ret;
	}
	if (idx == f->drop_read || (hdr && f->drop_hdr))
		return 0;
	if (idx == f->status_read) {
		fake_deliver(f, FAKE_INLINE, 0, out,
			     fake_msg(out, 0,
				      OBMF_HDR_RQRESP | OBMF_STATUS_TIMEOUT,
				      NULL, 0));
		return 0;
	}
	if ((f->stale_first && idx == 1) || (f->stale_hdr && hdr))
		fake_rx(f, out,
			fake_msg(out, 0, OBMF_HDR_RQRESP, stale,
				 sizeof(stale)));
	dlen = f->head ? 2 : 0;
	over = f->ch0_least && (dlen + n > OBMF_CH0_MIN_PAYLOAD ||
				OBMF_HDR_LEN + dlen + n > f->tp.max_rx_msg);
	if (over) {
		f->ch0_refused++;
		fake_rx(f, out,
			fake_msg(out, 0,
				 OBMF_HDR_RQRESP | OBMF_STATUS_SIZE_UNSUPPORTED,
				 NULL, 0));
		return 0;
	}
	if (n > 64 || addr + n > f->mem_len) {
		fake_rx(f, out,
			fake_msg(out, 0, OBMF_HDR_RQRESP | OBMF_STATUS_INVALID,
				 NULL, 0));
		return 0;
	}

	dlen = 0;
	if (f->head) {
		body[0] = FAKE_SHORT_READ;
		body[1] = 0;
		dlen = 2;
	}
	scoped_guard(spinlock_irqsave, &f->lock) {
		fake_apply_read(f, addr, n);
		memcpy(body + dlen, f->mem + addr, n);
		fake_chreset_read(f, addr, n);
	}
	out[0] = 0;
	out[1] = OBMF_HDR_RQRESP;
	put_unaligned_le16(dlen + n, out + 2);
	if (hdr && hidx == f->fatal_hdr && f->fatal_armed)
		obmf_core_fatal(f->core, -EIO);
	if (idx == f->late_read)
		fake_deliver(f, FAKE_WORK, f->late_ms, out,
			     OBMF_HDR_LEN + dlen + n);
	else
		fake_deliver(f, f->ch0_delay_ms ? FAKE_WORK : FAKE_INLINE,
			     f->ch0_delay_ms, out, OBMF_HDR_LEN + dlen + n);
	if (hdr && hidx == f->fatal_hdr && !f->fatal_armed)
		obmf_core_fatal(f->core, -EIO);
	return 0;
}

static int fake_reply_step(struct obmf_fake *f, const u8 *msg)
{
	struct fake_step s;
	u8 out[FAKE_MSG];
	size_t k, plen;
	unsigned int i;

	scoped_guard(spinlock_irqsave, &f->lock) {
		if (f->step < f->nsteps)
			s = f->steps[f->step++];
		else
			s = f->dflt;
	}
	if (s.send_ret && !s.raced)
		return s.send_ret;
	if (msg[0] == READ_ONCE(f->silent_ch))
		return s.send_ret;

	/* Table 51: the read size of the request (Table 50), then the data */
	if (s.spi_read) {
		k = get_unaligned_le16(msg + OBMF_HDR_LEN + 3);
		s.plen = 2 + k;
		s.fill = false;
		s.payload[0] = k;
		s.payload[1] = k >> 8;
	}
	plen = s.plen + s.echo;
	if (WARN_ON(OBMF_HDR_LEN + plen > sizeof(out)))
		return -EINVAL;
	out[0] = s.channel >= 0 ? s.channel : msg[0];
	out[1] = OBMF_HDR_RQRESP | s.status;
	put_unaligned_le16(plen, out + 2);
	if (s.echo)
		out[OBMF_HDR_LEN] = msg[OBMF_HDR_LEN];
	for (k = 0; k < s.plen; k++)
		out[OBMF_HDR_LEN + s.echo + k] =
			s.fill		     ? (u8)(k ^ 0x5a) :
			s.spi_read && k >= 2 ? (u8)((k - 2) ^ 0x5a) :
					       s.payload[min_t(size_t, k, 15)];
	for (i = 0; i < max(s.count, 1U); i++) {
		if (i && plen)
			out[OBMF_HDR_LEN + plen - 1] ^= 0xff;
		fake_deliver(f, s.how, s.delay_ms, out, OBMF_HDR_LEN + plen);
	}
	return s.send_ret;
}

static void fake_push(struct obmf_fake *f, const struct fake_step *s)
{
	guard(spinlock_irqsave)
		(&f->lock);
	if (f->nsteps < FAKE_STEPS)
		f->steps[f->nsteps++] = *s;
}

static struct obmf_fake *to_fake(struct obmf_transport *tp)
{
	return container_of(tp, struct obmf_fake, tp);
}

static int fake_start(struct obmf_transport *tp)
{
	static const u8 stray[10] = { 0xee, 0xee, 0xee, 0xee, 0xee,
				      0xee, 0xee, 0xee, 0xee, 0xee };
	static const u8 write[] = { 0x00, 0x02, 0x00, 'o', 'k' };
	struct obmf_fake *f = to_fake(tp);
	u8 out[OBMF_HDR_LEN + sizeof(stray)];

	fake_log(f, FAKE_START, NULL, 0, 0);
	if (f->start_ret)
		return f->start_ret;
	if (f->stray_ms)
		fake_deliver(f, FAKE_WORK, f->stray_ms, out,
			     fake_msg(out, 0, OBMF_HDR_RQRESP, stray,
				      sizeof(stray)));
	if (f->stray2_ms)
		fake_deliver(f, FAKE_WORK, f->stray2_ms, out,
			     fake_msg(out, 0, OBMF_HDR_RQRESP, stray,
				      sizeof(stray)));
	if (f->stray_dreq_ms)
		fake_deliver(f, FAKE_WORK, f->stray_dreq_ms, out,
			     fake_msg(out, 2, 0, write, sizeof(write)));
	return 0;
}

static void fake_stop(struct obmf_transport *tp)
{
	struct obmf_fake *f = to_fake(tp);
	struct obmf_core *core = tp->core;
	size_t rlen;
	u8 resp[4];
	int i;

	fake_log(f, FAKE_STOP, NULL, 0, 0);
	for (i = 0; i < OBMF_EV_NR; i++)
		f->stop_events[i] = ev_cnt(core, i);
	if (f->probe_stop) {
		f->stop_state = obmf_core_state(core);
		obmf_core_fatal(core, -EIO);
		f->stop_state_after = obmf_core_state(core);
		f->stop_fatals = if_cnt(core, OBMF_IF_FATAL_ERRORS);
		f->stop_sends_before = READ_ONCE(f->sends);
		f->stop_req_ret = obmf_ch_request(f->probe_ch, 0x01, NULL, 0,
						  resp, sizeof(resp), &rlen,
						  20);
		f->stop_sends_after = READ_ONCE(f->sends);
	}
	if (f->stop_respond) {
		f->stop_respond_ret = obmf_respond(&f->fn.fdev, f->fn.kept,
						   OBMF_STATUS_SUCCESS,
						   NULL, 0);
		f->stop_out = dreq_out(f->fn.fdev.ch);
	}
	fake_cancel(f);
	WRITE_ONCE(f->stopped, true);
	if (f->stop_dreq_ch) {
		struct obmf_channel *ch = f->stop_dreq_ch;

		fake_inject(f, ch->info.number, 0, (u8[]){ 0x01 }, 1);
		flush_work(&ch->work);
		f->stop_dreq_answers = ch_cnt(ch, OBMF_CH_TX_ANSWERS);
		f->stop_dreq_errors = ch_cnt(ch, OBMF_CH_TX_ERRORS);
	}
}

static void fake_quiesce(struct obmf_transport *tp)
{
	struct obmf_fake *f = to_fake(tp);

	fake_log(f, FAKE_QUIESCE, NULL, 0, 0);
	if (f->q_len) {
		fake_rx(f, f->q_msg, f->q_len);
		f->q_len = 0;
	}
	fake_cancel(f);
	WRITE_ONCE(f->quiesced, true);
}

static int fake_resume(struct obmf_transport *tp)
{
	struct obmf_fake *f = to_fake(tp);

	fake_log(f, FAKE_RESUME, NULL, 0, 0);
	if (f->resume_ret)
		return f->resume_ret;
	WRITE_ONCE(f->quiesced, false);
	return 0;
}

static bool fake_send_sleeps(struct obmf_fake *f, u8 ch)
{
	unsigned long chans = READ_ONCE(f->send_sleep_chans);

	if (!READ_ONCE(f->send_sleep_ms))
		return false;
	return !chans || (ch < BITS_PER_LONG && (chans & BIT(ch)));
}

static int fake_send(struct obmf_transport *tp, const void *buf, size_t len,
		     unsigned int timeout_ms)
{
	struct obmf_fake *f = to_fake(tp);
	/* Read before fake_log() wakes the test, which may then set it */
	bool until = READ_ONCE(f->send_until_unbind);
	const u8 *msg = buf;
	int state, err;

	/* As the USB transport: refused, nothing sent */
	if (READ_ONCE(f->stopped)) {
		atomic_inc(&f->sends_after_stop);
		return -ENODEV;
	}
	/*
	 * A request carries its command byte; an answer may be empty. A
	 * message shorter than its header fails the case and is not read.
	 */
	if (len < OBMF_HDR_LEN) {
		KUNIT_FAIL(f->test, "a message of %zu bytes", len);
		return -EINVAL;
	}
	KUNIT_EXPECT_GE(f->test, len,
			OBMF_HDR_LEN + !(msg[1] & OBMF_HDR_RQRESP));
	KUNIT_EXPECT_LE(f->test, len, tp->max_tx_msg);
	KUNIT_EXPECT_EQ(f->test, get_unaligned_le16(msg + 2),
			len - OBMF_HDR_LEN);
	fake_log(f, FAKE_SEND, msg, len, timeout_ms);
	if (fake_send_sleeps(f, msg[0])) {
		msleep(min(READ_ONCE(f->send_sleep_ms), timeout_ms));
		err = READ_ONCE(f->send_sleep_ret);
		if (err)
			return err;
	}
	if (until &&
	    read_poll_timeout(obmf_core_state, state, state != OBMF_LIVE, 1000,
			      FAKE_WAIT_MS * 1000, false, tp->core))
		KUNIT_FAIL(f->test, "send: still live");
	if (READ_ONCE(f->quiesced))
		return -EAGAIN;
	if (msg[1] & OBMF_HDR_RQRESP) {
		int ret = READ_ONCE(f->answer_ret);

		if (ret && READ_ONCE(f->answer_once))
			WRITE_ONCE(f->answer_ret, 0);
		return ret;
	}
	if (!msg[0])
		return fake_ch0(f, msg, len);
	if (f->ch_hook)
		return f->ch_hook(f, msg, len);
	return fake_reply_step(f, msg);
}

static void fake_unbind(struct obmf_fake *f);

/* As the USB transport: only the binding that asked, under the lock */
static void fake_release_work(struct work_struct *work)
{
	struct obmf_fake *f =
		container_of(work, struct obmf_fake, release_work);

	scoped_guard(mutex, &f->dev_lock) {
		if (f->core && obmf_core_state(f->core) == OBMF_FAILED) {
			f->released++;
			fake_unbind(f);
		}
	}
	complete(&f->release_done);
}

static void fake_release(struct obmf_transport *tp)
{
	struct obmf_fake *f = to_fake(tp);

	atomic_inc(&f->releases);
	if (f->release_unbinds)
		queue_work(f->callwq, &f->release_work);
	if (f->release_hold) {
		complete(&f->release_entered);
		wait_for_completion(&f->release_go);
	}
}

static void fake_stop_rx(struct obmf_transport *tp)
{
	fake_log(to_fake(tp), FAKE_STOP_RX, NULL, 0, 0);
}

static const struct obmf_transport_ops fake_ops = {
	.start = fake_start,
	.stop = fake_stop,
	.quiesce = fake_quiesce,
	.resume = fake_resume,
	.send = fake_send,
	.release = fake_release,
	.stop_rx = fake_stop_rx,
};

static enum hrtimer_restart fake_fatal_timer(struct hrtimer *t)
{
	struct obmf_fake *f = container_of(t, struct obmf_fake, fatal_timer);

	obmf_core_fatal(f->core, f->fatal_err);
	return HRTIMER_NORESTART;
}

static void fake_fatal_in(struct obmf_fake *f, int err, unsigned int ms)
{
	f->fatal_err = err;
	hrtimer_start(&f->fatal_timer, ms_to_ktime(ms), HRTIMER_MODE_REL);
}

static void fake_cancel_action(void *data)
{
	fake_cancel(data);
}

KUNIT_DEFINE_ACTION_WRAPPER(obmf_test_destroy_wq, destroy_workqueue,
			    struct workqueue_struct *);

static void obmf_test_mutex_destroy(void *lock)
{
	mutex_destroy(lock);
}

static void fake_sendlog(void *data)
{
	struct obmf_fake *f = data;
	unsigned int n = fake_nlog(f), i;
	const struct fake_rec *r;
	int c;

	for (i = 0; obmf_test_sendlog > 1 && i < n; i++) {
		r = &f->log[i];
		if (r->ev != FAKE_RX)
			kunit_info(f->test,
				   "obmf sendlog %u: ev %d len %zu %*phN\n", i,
				   r->ev, r->len,
				   (int)min_t(size_t, r->len, 64), r->msg);
	}
	/* the case and its fake's actions ended */
	kunit_info(f->test,
		   "obmf sendlog: %u acts, %u unlogged, %u sends, hash %08x\n",
		   f->sl_n, f->sl_unlogged, f->sends, f->sl_hash);
	for (c = 0; c <= U8_MAX; c++)
		if (f->sl_ch_n[c])
			kunit_info(f->test,
				   "obmf sendlog ch %d: %u sends, hash %08x\n",
				   c, f->sl_ch_n[c], f->sl_ch_hash[c]);
}

static atomic_t obmf_test_ids = ATOMIC_INIT(0);

/*
 * A fake transport's function devices are named "test-<name>", so no
 * function driver binds them and the cases' own drivers bind nothing
 * else. The function driver suites name them as a device does: their
 * driver then binds the fake's devices, which reach no hardware.
 */
static bool obmf_test_fn_names;

static int __maybe_unused obmf_test_fn_suite_init(struct kunit_suite *suite)
{
	obmf_test_fn_names = true;
	return 0;
}

static void __maybe_unused obmf_test_fn_suite_exit(struct kunit_suite *suite)
{
	obmf_test_fn_names = false;
}

static struct obmf_fake *fake_create(struct kunit *test, size_t max_msg,
				     unsigned int floor_ms)
{
	struct obmf_fake *f;
	char name[24];
	int i, ret;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f);
	f->test = test;
	/* first, so it runs after every other action of the fake */
	if (obmf_test_sendlog) {
		ret = kunit_add_action_or_reset(test, fake_sendlog, f);
		KUNIT_ASSERT_EQ(test, ret, 0);
	}
	f->mem = kunit_kzalloc(test, FAKE_MEM, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f->mem);
	f->mem_len = FAKE_MEM;
	f->head = true;
	f->attached = true;
	spin_lock_init(&f->lock);
	init_waitqueue_head(&f->wq);
	for (i = 0; i < FAKE_DEFER; i++) {
		f->defer[i].f = f;
		hrtimer_setup(&f->defer[i].timer, fake_defer_timer,
			      CLOCK_MONOTONIC, HRTIMER_MODE_REL);
		INIT_DELAYED_WORK(&f->defer[i].work, fake_defer_work);
	}
	hrtimer_setup(&f->fatal_timer, fake_fatal_timer, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL);
	init_completion(&f->fn.entered);
	init_completion(&f->fn.release);
	f->dflt = (struct fake_step){
		.how = FAKE_INLINE,
		.channel = -1,
		.echo = true,
		.plen = 4,
		.payload = { 0xa1, 0xa2, 0xa3, 0xa4 },
	};

	snprintf(name, sizeof(name), "obmf-test.%d",
		 atomic_inc_return(&obmf_test_ids));
	f->tp.dev = kunit_device_register(test, name);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, f->tp.dev);
	f->tp.ops = &fake_ops;
	f->tp.test_names = !obmf_test_fn_names;
	f->tp.max_tx_msg = max_msg;
	f->tp.max_rx_msg = max_msg;
	f->tp.resp_timeout_floor_ms = floor_ms;

	INIT_WORK(&f->release_work, fake_release_work);
	init_completion(&f->release_done);
	init_completion(&f->release_entered);
	init_completion(&f->release_go);
	mutex_init(&f->dev_lock);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, obmf_test_mutex_destroy,
						  &f->dev_lock),
			0);
	f->callwq = alloc_workqueue("obmf-test", WQ_UNBOUND, 0);
	KUNIT_ASSERT_NOT_NULL(test, f->callwq);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, obmf_test_destroy_wq,
						  f->callwq),
			0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, fake_cancel_action, f),
			0);
	return f;
}

/*
 * test_chan.off: the header bits the layout leaves clear; in
 * Errata 1 (3 Dec 2026) FAKE_OFF_RUNTIME clears RUNTIME_CONFIG_SUPPORTED, which
 * is set otherwise
 */
#define FAKE_OFF_ENABLE BIT(0)
#define FAKE_OFF_VALID BIT(1)
#define FAKE_OFF_RUNTIME BIT(2)

/* @resp_limit: MAX_RESPONSE_PAYLOAD_SIZE when not 0, else @limit too */
struct test_chan {
	u8 type;
	u8 role;
	const char *name;
	u16 limit;
	u8 off;
	u32 config_len;
	u16 resp_limit;
};

static u32 fake_ch_off(struct obmf_fake *f, int nr)
{
	u32 table = f->lay ? f->lay_table : FAKE_CH0_OFFSETS;

	return get_unaligned_le32(f->mem + table + 4 * (nr - 1));
}

/* An SPI channel's configuration (OBMF-ICP 1.0.0, 5.15.2, Table 84) */
static void fake_spi_cfg(u8 *p, u32 flags, u8 devices, u32 hz)
{
	struct obmf_spi_cfg *c = (struct obmf_spi_cfg *)p;

	memset(c, 0, sizeof(*c));
	c->flags = cpu_to_le32(flags);
	c->num_devices = devices;
	c->rd_max_speed_hz = cpu_to_le32(hz);
	c->wr_max_speed_hz = cpu_to_le32(hz);
}

/* Channel 0's configuration space for @n channels, numbered from 1 */
static void fake_layout(struct obmf_fake *f, const struct test_chan *c, int n)
{
	u32 off = FAKE_FIRST_CH, k;
	u8 *m = f->mem, *h;
	int i;

	memset(m, 0, f->mem_len);
	m[0] = 0x00;
	m[1] = 0x01;
	put_unaligned_le16(0x1234, m + 2);
	put_unaligned_le16(0x5678, m + FAKE_CH0_DEVICE_ID);
	memcpy(m + 6, "obmf-test", 9);
	m[FAKE_CH0_NUM] = n;
	for (i = 0; i < n; i++) {
		if (WARN_ON(off + FAKE_CH_HDR_LEN + c[i].config_len >
			    f->mem_len))
			return;
		put_unaligned_le32(off, m + FAKE_CH0_OFFSETS + 4 * i);
		h = m + off;
		h[0] = c[i].type;
		h[1] = i + 1;
		if (c[i].name)
			memcpy(h + 2, c[i].name, strlen(c[i].name));
		h[FAKE_CH_ROLE] = c[i].role;
		/* HEALTH_STATUS 1 (OK) */
		h[FAKE_CH_STATUS] = 0x01;
		if (!(c[i].off & FAKE_OFF_VALID))
			h[FAKE_CH_STATUS] |= OBMF_CH_STATUS_CONFIG_VALID;
		if (!(c[i].off & FAKE_OFF_ENABLE))
			h[FAKE_CH_CONTROL] = OBMF_CH_CONTROL_ENABLE;
		/*
		 * Errata 1 (3 Dec 2026), Issue 7: a channel on reads
		 * CHANNEL_ENABLED, and nothing pending in its CHANNEL_CONTROL,
		 * as an apply leaves it
		 */
		if (!IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0)) {
			if (!(c[i].off & FAKE_OFF_RUNTIME))
				h[FAKE_CH_STATUS + 1] |=
					OBMF_CH_STATUS_RUNTIME_SUPPORTED >> 8;
			if (!(c[i].off & FAKE_OFF_ENABLE))
				h[FAKE_CH_STATUS + 1] |=
					OBMF_CH_STATUS_ENABLED >> 8;
			h[FAKE_CH_CONTROL] = 0;
		}
		put_unaligned_le16(c[i].limit, h + FAKE_CH_MAX_REQ);
		put_unaligned_le16(c[i].resp_limit ?: c[i].limit,
				   h + FAKE_CH_MAX_RESP);
		put_unaligned_le32(c[i].config_len, h + FAKE_CH_CONFIG_SIZE);
		for (k = 0; k < c[i].config_len; k++)
			h[FAKE_CH_HDR_LEN + k] = (u8)(i * 7 + k);
		/* OBMF-ICP 1.0.0, 5.15.2, Table 79: 100 kHz, bus recovery */
		if (c[i].type == OBMF_TYPE_I2C_CONTROLLER &&
		    c[i].config_len >= 2) {
			h[FAKE_CH_HDR_LEN] = 0x00;
			h[FAKE_CH_HDR_LEN + 1] = 0x01;
		}
		/* Table 84: mode 0, 8 bits, one device, 1 MHz both ways */
		if (c[i].type == OBMF_TYPE_SPI &&
		    c[i].config_len >= sizeof(struct obmf_spi_cfg))
			fake_spi_cfg(h + FAKE_CH_HDR_LEN, 0, 1, 1000000);
		off += ALIGN(FAKE_CH_HDR_LEN + c[i].config_len, 16);
	}
}

/* A configuration space of @len bytes instead of the default */
static void fake_mem(struct obmf_fake *f, size_t len)
{
	f->mem = kunit_kzalloc(f->test, len, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(f->test, f->mem);
	f->mem_len = len;
}

static void fake_unbind(struct obmf_fake *f)
{
	struct obmf_core *core = f->core;

	if (!core)
		return;
	obmf_core_unbind(core, f->attached);
	f->core = NULL;
	/*
	 * The core's works are disabled by now, so no send of the core can
	 * still be counted; only one of the case's own threads could
	 */
	if (!f->late_send_ok)
		KUNIT_EXPECT_EQ(f->test, atomic_read(&f->sends_after_stop), 0);
}

static void fake_unbind_action(void *data)
{
	fake_unbind(data);
}

/* Probe: returns once the transport is up; the bind work is not waited for */
static int fake_probe(struct obmf_fake *f)
{
	struct kunit *test = f->test;

	/*
	 * a bind after an unbind is a new probe, on a transport neither
	 * stopped nor quiesced (an unplug during a reset leaves it so)
	 */
	WRITE_ONCE(f->stopped, false);
	WRITE_ONCE(f->quiesced, false);
	f->core = obmf_core_create(&f->tp);
	KUNIT_ASSERT_NOT_NULL(test, f->core);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, fake_unbind_action, f),
			0);
	return obmf_core_bind(f->core);
}

/* Probe, then the bind work's result: discovery's errno or 0 */
static int fake_bind(struct obmf_fake *f)
{
	int ret = fake_probe(f);

	if (ret)
		return ret;
	flush_work(&f->core->bind_work);
	return f->core->bind_err;
}

/* The channels the message layer cases use */
static const struct test_chan core_chans[] = {
	{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, "i2c", 516, 0, 2 },
	{ OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER, "gpio", 516 },
	{ OBMF_TYPE_IPMI, OBMF_ROLE_PRODUCER, "ipmi", 516 },
	{ OBMF_TYPE_SPI, OBMF_ROLE_PRODUCER, "spi", 516, 0, 20 },
	{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "uart", 516 },
	{ OBMF_TYPE_TPM, OBMF_ROLE_PRODUCER, "tpm", 516 },
	{ OBMF_TYPE_MMIO, OBMF_ROLE_PRODUCER, "mmio", 516 },
	{ OBMF_TYPE_I3C, OBMF_ROLE_PRODUCER, "i3c", 516 },
	{ OBMF_TYPE_IO, OBMF_ROLE_PRODUCER, "io", 516 },
	{ OBMF_TYPE_MEMDEV, OBMF_ROLE_PRODUCER, "memdev", 516 },
};

#define CH_I2C 1
#define CH_GPIO 2
#define CH_IPMI 3
#define CH_SPI 4
#define CH_SERIAL 5
#define CH_TPM 6
#define CH_MMIO 7
#define CH_I3C 8
#define CH_IO 9
#define CH_MEMDEV 10

static struct obmf_fake *core_setup(struct kunit *test, unsigned int floor_ms)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, floor_ms);

	fake_layout(f, core_chans, ARRAY_SIZE(core_chans));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_ASSERT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);
	return f;
}

static struct obmf_channel *chan(struct obmf_fake *f, int nr)
{
	struct obmf_channel *ch = f->core->chans[nr];

	KUNIT_ASSERT_NOT_NULL(f->test, ch);
	/*
	 * Once, the buffers the enable of the channel's driver gives, unless
	 * the fake is lazy; a bound driver's enable gave them already
	 */
	if (!f->lazy && !READ_ONCE(ch->bound) && !READ_ONCE(ch->has_bufs))
		KUNIT_ASSERT_EQ(f->test, obmf_ch_bufs_alloc(ch), 0);
	return ch;
}

/* Requests in a loop on one channel, from a thread, until it is stopped */
struct test_busy {
	struct obmf_channel *ch;
	int nr;
	/* the channel's sends before the thread started */
	unsigned int sends;
	unsigned int timeout_ms;
	struct task_struct *task;
	unsigned int n;
	int ret;
};

static int test_busy_fn(void *data)
{
	struct test_busy *b = data;
	size_t rlen;
	u8 resp[8];
	int ret;

	while (!kthread_should_stop()) {
		ret = obmf_ch_request(b->ch, 0x01, NULL, 0, resp, sizeof(resp),
				      &rlen, b->timeout_ms);
		WRITE_ONCE(b->ret, ret);
		WRITE_ONCE(b->n, b->n + 1);
		/* A refused request returns at once */
		if (ret != -ETIMEDOUT)
			usleep_range(1000, 2000);
	}
	return 0;
}

static void test_busy_stop(void *data)
{
	struct test_busy *b = data;

	kthread_stop(b->task);
}

/* Whether each of the @n threads @b has sent on its channel */
static bool test_busy_sent(struct obmf_fake *f, struct test_busy *b, int n)
{
	int i;

	guard(spinlock_irqsave)
		(&f->lock);
	for (i = 0; i < n; i++)
		if (f->ch_sends[b[i].nr] == b[i].sends)
			return false;
	return true;
}

/*
 * A thread on each of the @n channels @chs sending requests that wait
 * @timeout_ms, until test_busy_end(); returns once each has sent one
 */
static struct test_busy *test_busy_start(struct obmf_fake *f, const int *chs,
					 int n, unsigned int timeout_ms)
{
	struct kunit *test = f->test;
	struct test_busy *b;
	bool sent;
	int i;

	b = kunit_kcalloc(test, n, sizeof(*b), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, b);
	for (i = 0; i < n; i++) {
		b[i].ch = chan(f, chs[i]);
		b[i].nr = chs[i];
		scoped_guard(spinlock_irqsave, &f->lock)
			b[i].sends = f->ch_sends[b[i].nr];
		b[i].timeout_ms = timeout_ms;
		b[i].task = kthread_run(test_busy_fn, &b[i], "obmf-busy-%d",
					chs[i]);
		KUNIT_ASSERT_FALSE(test, IS_ERR(b[i].task));
		KUNIT_ASSERT_EQ(test,
				kunit_add_action_or_reset(test, test_busy_stop,
							  &b[i]),
				0);
	}
	KUNIT_ASSERT_EQ(test,
			read_poll_timeout(test_busy_sent, sent, sent, 1000,
					  1000000, false, f, b, n),
			0);
	return b;
}

/* Stops the threads; each has sent a request and the last timed out */
static void test_busy_end(struct obmf_fake *f, struct test_busy *b, int n)
{
	int i;

	for (i = 0; i < n; i++) {
		kunit_release_action(f->test, test_busy_stop, &b[i]);
		KUNIT_EXPECT_GE(f->test, b[i].n, 1);
		KUNIT_EXPECT_EQ(f->test, b[i].ret, -ETIMEDOUT);
	}
}

/* A request run from a work item, so the test can act while it waits */
struct test_call {
	struct work_struct work;
	struct obmf_fake *f;
	int (*fn)(struct test_call *c);
	struct obmf_channel *ch;
	u8 cmd;
	unsigned int timeout_ms;
	u8 resp[64];
	size_t resp_len;
	int ret;
	ktime_t start;
	ktime_t end;
	struct completion done;
};

static int call_request(struct test_call *c)
{
	return obmf_ch_request(c->ch, c->cmd, NULL, 0, c->resp, sizeof(c->resp),
			       &c->resp_len, c->timeout_ms);
}

static int call_owed(struct test_call *c)
{
	return obmf_ch_owed(c->ch, c->cmd, c->resp, sizeof(c->resp),
			    &c->resp_len, c->timeout_ms);
}

static int call_quiesce(struct test_call *c)
{
	return obmf_core_quiesce(c->f->core);
}

static void call_work(struct work_struct *w)
{
	struct test_call *c = container_of(w, struct test_call, work);

	c->start = ktime_get();
	c->ret = c->fn(c);
	c->end = ktime_get();
	complete(&c->done);
}

static void call_flush(void *data)
{
	struct test_call *c = data;

	flush_work(&c->work);
}

static struct test_call *call_start(struct obmf_fake *f,
				    int (*fn)(struct test_call *c),
				    struct obmf_channel *ch, u8 cmd,
				    unsigned int timeout_ms)
{
	struct kunit *test = f->test;
	struct test_call *c;

	c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, c);
	c->f = f;
	c->fn = fn;
	c->ch = ch;
	c->cmd = cmd;
	c->timeout_ms = timeout_ms;
	init_completion(&c->done);
	INIT_WORK(&c->work, call_work);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, call_flush, c),
			0);
	queue_work(f->callwq, &c->work);
	return c;
}

static bool test_wait(struct completion *done)
{
	return wait_for_completion_timeout(done,
					   msecs_to_jiffies(FAKE_WAIT_MS));
}

static bool call_wait(struct test_call *c)
{
	return test_wait(&c->done);
}

static int test_fn_request(struct obmf_fdev *fdev, struct obmf_dreq *dreq)
{
	struct obmf_test_fn *fn = container_of(fdev, struct obmf_test_fn, fdev);

	atomic_inc(&fn->calls);
	fn->cmd = dreq->cmd;
	if (fn->hold) {
		complete(&fn->entered);
		wait_for_completion_timeout(&fn->release,
					    msecs_to_jiffies(FAKE_WAIT_MS));
	}
	if (fn->keep) {
		fn->kept = dreq;
		return -EINPROGRESS;
	}
	if (fn->answer_keep) {
		fn->answer_ret =
			obmf_respond(fdev, dreq, OBMF_STATUS_SUCCESS, NULL, 0);
		return -EINPROGRESS;
	}
	if (fn->ignore)
		return 0;
	if (dreq->answer_due)
		fn->answer_ret =
			obmf_respond(fdev, dreq, OBMF_STATUS_SUCCESS, NULL, 0);
	return 0;
}

static void test_fn_failed(struct obmf_fdev *fdev)
{
	struct obmf_test_fn *fn = container_of(fdev, struct obmf_test_fn, fdev);

	fn->failed_in_work = current_work();
	fn->failed_errno = obmf_fdev_errno(fdev);
	atomic_inc(&fn->failed);
}

static const struct obmf_fdev_ops test_fn_ops = {
	.device_request = test_fn_request,
	.failed = test_fn_failed,
};

/* What the test driver's channel_reset operation saw and does */
static struct {
	int calls;
	bool in_work;
	bool dispatch_held;
	bool on;
	int err;
} chop;

static int test_fn_channel_reset(struct obmf_fdev *fdev)
{
	struct obmf_channel *ch = fdev->ch;
	bool sent;

	chop.calls++;
	chop.in_work = current_work() == &ch->reset_work;
	chop.dispatch_held = mutex_is_locked(&ch->dispatch_lock);
	if (chop.err)
		return chop.err;
	return obmf_fdev_reset(fdev, chop.on, &sent);
}

/* A driver that writes its channel's reset itself */
static const struct obmf_fdev_ops test_fn_reset_ops = {
	.device_request = test_fn_request,
	.failed = test_fn_failed,
	.channel_reset = test_fn_channel_reset,
};

/*
 * What devm_obmf_enable() and devm_obmf_publish() set, without an
 * auxiliary driver
 */
static struct obmf_test_fn *test_fn_publish(struct obmf_fake *f,
					    struct obmf_channel *ch)
{
	struct obmf_test_fn *fn = &f->fn;

	KUNIT_ASSERT_EQ(f->test, obmf_ch_bufs_alloc(ch), 0);
	fn->fdev.ch = ch;
	fn->fdev.info = &ch->info;
	ch->bound = true;
	guard(mutex)
		(&ch->dispatch_lock);
	ch->ops = &test_fn_ops;
	ch->publisher = &fn->fdev;
	return fn;
}

/* A GPIO Interrupt Notify from the device: due an answer */
static size_t gpio_notify(u8 *msg, u8 ch)
{
	static const u8 body[2] = { FAKE_GPIO_INTERRUPT_NOTIFY, 0x01 };

	return fake_msg(msg, ch, 0, body, sizeof(body));
}

/* The last request sent on @ch; the case stops if there is none */
static int send_index(struct obmf_fake *f, int ch)
{
	int i = -1, last = -1;

	while ((i = fake_find(f, i + 1, FAKE_SEND, ch, 0)) >= 0)
		last = i;
	KUNIT_ASSERT_GE_MSG(f->test, last, 0, "no request on channel %d", ch);
	return last;
}

/* a request's header and payload as sent, and the response taken */
static void obmf_test_request_encode(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	static const u8 req[3] = { 0x11, 0x22, 0x33 };
	struct fake_rec *r;
	size_t rlen, k;
	u8 *resp;
	int i;

	resp = kunit_kzalloc(test, 300, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, resp);
	f->dflt.fill = true;
	f->dflt.plen = 299;
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 0x05, req, sizeof(req), resp, 300,
					&rlen, 0),
			0);
	KUNIT_EXPECT_EQ(test, rlen, 299);
	for (k = 0; k < rlen; k++)
		if (resp[k] != (u8)(k ^ 0x5a)) {
			KUNIT_FAIL(test, "response byte %zu is %#x", k,
				   resp[k]);
			break;
		}

	i = send_index(f, CH_GPIO);
	KUNIT_ASSERT_GE(test, i, 0);
	r = &f->log[i];
	KUNIT_EXPECT_EQ(test, r->len, OBMF_HDR_LEN + 4);
	KUNIT_EXPECT_EQ(test, r->msg[0], CH_GPIO);
	KUNIT_EXPECT_EQ(test, r->msg[1], 0);
	KUNIT_EXPECT_EQ(test, r->msg[2], 4);
	KUNIT_EXPECT_EQ(test, r->msg[3], 0);
	KUNIT_EXPECT_EQ(test, r->msg[4], 0x05);
	KUNIT_EXPECT_MEMEQ(test, &r->msg[5], req, sizeof(req));

	i = fake_find(f, i, FAKE_RX, CH_GPIO, -1);
	KUNIT_ASSERT_GE(test, i, 0);
	r = &f->log[i];
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP);
	KUNIT_EXPECT_EQ(test, r->msg[2], 300 & 0xff);
	KUNIT_EXPECT_EQ(test, r->msg[3], 300 >> 8);

	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TX_REQUESTS), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_RESPONSES), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_PROTOCOL_ERRORS), 0);
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_RX_MALFORMED), 0);
}

/* request and response lengths against the channel's and the caller's */
static void obmf_test_request_lengths(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	u8 *req, resp[8];
	unsigned int sends;
	size_t rlen;

	req = kunit_kzalloc(test, 512, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, req);
	KUNIT_EXPECT_EQ(test, ch->info.max_req, 512);

	sends = f->sends;
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, req, 512, resp, 4, &rlen, 0),
			-EMSGSIZE);
	KUNIT_EXPECT_EQ(test, f->sends, sends);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TX_REQUESTS), 0);
	KUNIT_EXPECT_FALSE(test, ch->slot.armed);

	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, req, 511, resp, 4, &rlen, 0), 0);
	KUNIT_EXPECT_EQ(test, f->log[send_index(f, CH_GPIO)].len,
			OBMF_HDR_LEN + 512);

	/* longer than the caller's buffer: cut to it */
	f->dflt.plen = 8;
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, 4, &rlen, 0), 0);
	KUNIT_EXPECT_EQ(test, rlen, 4);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_PROTOCOL_ERRORS), 0);

	/* a fixed-length response, shorter */
	f->dflt.plen = 2;
	KUNIT_EXPECT_EQ(test, obmf_ch_request(ch, 1, NULL, 0, resp, 4, NULL, 0),
			-EPROTO);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_PROTOCOL_ERRORS), 1);

	f->dflt.plen = 4;
	KUNIT_EXPECT_EQ(test, obmf_ch_request(ch, 1, NULL, 0, resp, 4, NULL, 0),
			0);

	/* longer than the channel accepts: dropped by the receive path */
	f->dflt.plen = 516;
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, 4, &rlen, 0),
			-EPROTO);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_PROTOCOL_ERRORS), 2);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TX_REQUESTS), 5);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_RESPONSES), 5);
}

/*
 * A response longer than the caller's buffer, fixed (GPIO) or variable
 * (I2C), by 1 or 100 bytes: the buffer gets its first bytes, with no
 * protocol error and no report. A fixed one a byte short is -EPROTO.
 */
static void obmf_test_reply_longer(struct kunit *test)
{
	static const u8 want[] = { 0x5a, 0x5b, 0x58, 0x59 };
	static const size_t more[] = { 1, 100 };
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *gpio = chan(f, CH_GPIO);
	struct obmf_channel *i2c = chan(f, CH_I2C);
	u8 resp[4];
	size_t rlen;
	int i;

	f->dflt.fill = true;
	for (i = 0; i < ARRAY_SIZE(more); i++) {
		f->dflt.plen = sizeof(resp) + more[i];
		memset(resp, 0, sizeof(resp));
		KUNIT_EXPECT_EQ(test,
				obmf_ch_request(gpio, 1, NULL, 0, resp,
						sizeof(resp), NULL, 0),
				0);
		KUNIT_EXPECT_MEMEQ(test, resp, want, sizeof(want));
		memset(resp, 0, sizeof(resp));
		rlen = 0;
		KUNIT_EXPECT_EQ(test,
				obmf_ch_request(i2c, 1, NULL, 0, resp,
						sizeof(resp), &rlen, 0),
				0);
		KUNIT_EXPECT_EQ(test, rlen, sizeof(resp));
		KUNIT_EXPECT_MEMEQ(test, resp, want, sizeof(want));
	}
	KUNIT_EXPECT_EQ(test, ch_cnt(gpio, OBMF_CH_PROTOCOL_ERRORS), 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(i2c, OBMF_CH_PROTOCOL_ERRORS), 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_BAD_RESPONSE), 0);

	f->dflt.plen = sizeof(resp) - 1;
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(gpio, 1, NULL, 0, resp, sizeof(resp),
					NULL, 0),
			-EPROTO);
	KUNIT_EXPECT_EQ(test, ch_cnt(gpio, OBMF_CH_PROTOCOL_ERRORS), 1);
}

struct echo_vec {
	int ch;
	u8 flip;
	int ret;
};

/* echo masks, GPIO, IPMI [7:0], I2C [6:0], SPI [3:0], others none */
static void obmf_test_echo_masks(struct kunit *test)
{
	static const struct echo_vec vecs[] = {
		{ CH_I2C, 0, 0 },
		{ CH_I2C, BIT(0), -EPROTO },
		{ CH_I2C, BIT(6), -EPROTO },
		{ CH_I2C, BIT(7), 0 },
		{ CH_GPIO, BIT(3), -EPROTO },
		{ CH_GPIO, BIT(4), -EPROTO },
		{ CH_IPMI, BIT(0), -EPROTO },
		{ CH_IPMI, BIT(7), -EPROTO },
		{ CH_SPI, BIT(2), -EPROTO },
		{ CH_SPI, BIT(5), 0 },
		{ CH_SERIAL, BIT(0), 0 },
		{ CH_SERIAL, 0xff, 0 },
		{ CH_TPM, BIT(1), 0 },
	};
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch;
	const u8 cmd = 0x35;
	struct fake_step s;
	long perr;
	size_t rlen;
	u8 resp[8];
	bool echo;
	int i;

	for (i = 0; i < ARRAY_SIZE(vecs); i++) {
		ch = chan(f, vecs[i].ch);
		echo = vecs[i].ch != CH_SERIAL && vecs[i].ch != CH_TPM;
		s = (struct fake_step){
			.how = FAKE_INLINE,
			.channel = -1,
			.plen = 4,
			.payload = { cmd ^ vecs[i].flip, 0xb1, 0xb2, 0xb3 },
		};
		fake_push(f, &s);
		perr = ch_cnt(ch, OBMF_CH_PROTOCOL_ERRORS);
		memset(resp, 0, sizeof(resp));
		KUNIT_EXPECT_EQ_MSG(test,
				    obmf_ch_request(ch, cmd, NULL, 0, resp,
						    sizeof(resp), &rlen, 0),
				    vecs[i].ret, "vector %d", i);
		KUNIT_EXPECT_EQ_MSG(test,
				    ch_cnt(ch, OBMF_CH_PROTOCOL_ERRORS) - perr,
				    vecs[i].ret ? 1 : 0, "vector %d", i);
		if (vecs[i].ret)
			continue;
		if (echo) {
			KUNIT_EXPECT_EQ(test, rlen, 3);
			KUNIT_EXPECT_EQ(test, resp[0], 0xb1);
		} else {
			KUNIT_EXPECT_EQ(test, rlen, 4);
			KUNIT_EXPECT_EQ(test, resp[0], cmd ^ vecs[i].flip);
		}
	}

	/* an echoing type with an empty response */
	ch = chan(f, CH_GPIO);
	s = (struct fake_step){ .how = FAKE_INLINE, .channel = -1 };
	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, cmd, NULL, 0, resp, sizeof(resp),
					&rlen, 0),
			-EPROTO);
}

/*
 * A GPIO Get Values and an IPMI Send IPMI Message answered with a command
 * byte that matches in bits [3:0] only (OBMF-ICP 1.0.0, Tables 19 and 47:
 * the whole byte is the command)
 */
static void obmf_test_echo_whole_byte(struct kunit *test)
{
	static const struct echo_vec vecs[] = {
		{ CH_GPIO, BIT(4), -EPROTO },
		{ CH_GPIO, GENMASK(7, 4), -EPROTO },
		{ CH_GPIO, 0, 0 },
		{ CH_IPMI, BIT(4), -EPROTO },
		{ CH_IPMI, BIT(7), -EPROTO },
		{ CH_IPMI, 0, 0 },
	};
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch;
	struct fake_step s;
	long perr, pev;
	size_t rlen;
	u8 resp[4];
	int i;

	for (i = 0; i < ARRAY_SIZE(vecs); i++) {
		ch = chan(f, vecs[i].ch);
		s = (struct fake_step){
			.how = FAKE_INLINE,
			.channel = -1,
			.plen = 3,
			.payload = { vecs[i].flip, 0xc1, 0xc2 },
		};
		fake_push(f, &s);
		perr = ch_cnt(ch, OBMF_CH_PROTOCOL_ERRORS);
		pev = ev_cnt(f->core, OBMF_EV_BAD_RESPONSE);
		rlen = 0;
		/* Get Values (Table 18) and Send IPMI Message (Table 46) are 0 */
		KUNIT_EXPECT_EQ_MSG(test,
				    obmf_ch_request(ch, 0, NULL, 0, resp,
						    sizeof(resp), &rlen, 0),
				    vecs[i].ret, "vector %d", i);
		KUNIT_EXPECT_EQ_MSG(test,
				    ch_cnt(ch, OBMF_CH_PROTOCOL_ERRORS) - perr,
				    vecs[i].ret ? 1 : 0, "vector %d", i);
		KUNIT_EXPECT_EQ_MSG(test,
				    ev_cnt(f->core, OBMF_EV_BAD_RESPONSE) - pev,
				    vecs[i].ret ? 1 : 0, "vector %d", i);
		if (!vecs[i].ret)
			KUNIT_EXPECT_EQ_MSG(test, rlen, 2, "vector %d", i);
	}
}

struct mmio_vec {
	bool write;
	size_t plen;
	u8 b0;
	int ret;
};

/*
 * MMIO responses with and without the head; of those taken, the first
 * without it is reported, and no refused one is
 */
static void obmf_test_mmio_forms(struct kunit *test)
{
	static const struct mmio_vec vecs[] = {
		{ false, 6, FAKE_SHORT_READ, 0 },
		{ false, 6, FAKE_SHORT_READ | 0xf8, 0 },
		{ false, 4, 0xd1, 0 },
		{ false, 6, FAKE_SHORT_WRITE, -EPROTO },
		{ false, 5, FAKE_SHORT_READ, -EPROTO },
		{ false, 7, FAKE_SHORT_READ, -EPROTO },
		{ false, 3, FAKE_SHORT_READ, -EPROTO },
		{ true, 0, 0, 0 },
		{ true, 2, FAKE_SHORT_WRITE, 0 },
		{ true, 2, FAKE_SHORT_READ, -EPROTO },
		{ true, 1, FAKE_SHORT_WRITE, -EPROTO },
	};
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_MMIO);
	static const u8 wreq[6] = { 0, 0x10, 0, 0, 0, 0x55 };
	static const u8 rreq[7] = { 0, 0x10, 0, 0, 0, 4, 0 };
	struct fake_step s;
	u8 resp[4];
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(vecs); i++) {
		s = (struct fake_step){
			.how = FAKE_INLINE,
			.channel = -1,
			.plen = vecs[i].plen,
			.payload = { vecs[i].b0, 0, 0xd1, 0xd2, 0xd3, 0xd4 },
		};
		if (vecs[i].plen == 4)
			memcpy(s.payload, "\xd1\xd2\xd3\xd4", 4);
		fake_push(f, &s);
		memset(resp, 0, sizeof(resp));
		if (vecs[i].write)
			ret = obmf_ch_request(ch, FAKE_SHORT_WRITE, wreq,
					      sizeof(wreq), NULL, 0, NULL, 0);
		else
			ret = obmf_ch_request(ch, FAKE_SHORT_READ, rreq,
					      sizeof(rreq), resp, sizeof(resp),
					      NULL, 0);
		KUNIT_EXPECT_EQ_MSG(test, ret, vecs[i].ret, "vector %d", i);
		if (!ret && !vecs[i].write)
			KUNIT_EXPECT_MEMEQ(test, resp, "\xd1\xd2\xd3\xd4", 4);
	}
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_MMIO_NO_HEAD), 1);
}

/* ICP Table 4 and the per-type tables, each status with its errno */
static int test_status_errno(u8 type, u8 st)
{
	static const int generic[] = { 0,    -EIO,    -ETIME,	-EBUSY,
				       -EIO, -ECHRNG, -EMSGSIZE };

	if (st < ARRAY_SIZE(generic))
		return generic[st];
	if (st < 0x40)
		return -EIO;
	switch (type) {
	case OBMF_TYPE_I2C_CONTROLLER:
		switch (st) {
		case 0x40:
			return -ETIME;
		case 0x41:
			return -EAGAIN;
		case 0x42:
			return -EBUSY;
		case 0x43:
			return -ENXIO;
		}
		break;
	case OBMF_TYPE_SERIAL:
		if (st == 0x40)
			return -ETIME;
		break;
	case OBMF_TYPE_CONFIG:
	case OBMF_TYPE_MMIO:
		if (st == 0x40)
			return -EINVAL;
		if (st == 0x41)
			return -EACCES;
		break;
	case OBMF_TYPE_GPIO:
		if (st == 0x40)
			return -EINVAL;
		if (st == 0x41)
			return -EOPNOTSUPP;
		if (st == 0x42)
			return -EPERM;
		break;
	case OBMF_TYPE_I3C:
		switch (st) {
		case 0x40:
			return -ETIME;
		case 0x41:
			return -EAGAIN;
		case 0x42:
			return -EBUSY;
		case 0x46:
			return -EPROTO;
		}
		break;
	case OBMF_TYPE_IO:
		if (st == 0x40)
			return -EINVAL;
		if (st == 0x41)
			return -EACCES;
		break;
	case OBMF_TYPE_MEMDEV:
		switch (st) {
		case 0x40:
			return -EACCES;
		case 0x41:
		case 0x42:
			return -EINVAL;
		case 0x43:
			return -EROFS;
		}
		break;
	}
	return -EIO;
}

static void status_sweep(struct kunit *test, struct obmf_fake *f, int nr)
{
	struct obmf_channel *ch = chan(f, nr);
	bool mmio = ch->info.type == OBMF_TYPE_MMIO;
	long errs = ch_cnt(ch, OBMF_CH_STATUS_ERRORS);
	size_t rlen, cap = mmio ? 4 : 8;
	u8 resp[8];
	int st, ret;

	f->nolog = true;
	for (st = 1; st <= OBMF_HDR_STATUS; st++) {
		f->dflt.status = st;
		ret = obmf_ch_request(ch, 0x01, NULL, 0, resp, cap,
				      mmio ? NULL : &rlen, 0);
		KUNIT_EXPECT_LT_MSG(test, ret, 0, "type %#x status %#x",
				    ch->info.type, st);
		KUNIT_EXPECT_EQ_MSG(test, ret,
				    test_status_errno(ch->info.type, st),
				    "type %#x status %#x", ch->info.type, st);
	}
	f->dflt.status = 0;
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_STATUS_ERRORS) - errs,
			(long)OBMF_HDR_STATUS);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_PROTOCOL_ERRORS), 0);
	f->nolog = false;
}

/* every status is an errno, never 0 */
static void obmf_test_status_errno(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);

	status_sweep(test, f, CH_I2C);
	status_sweep(test, f, CH_IPMI);
	status_sweep(test, f, CH_SPI);
	status_sweep(test, f, CH_SERIAL);
	status_sweep(test, f, CH_TPM);
	status_sweep(test, f, CH_MMIO);
}

/*
 * The channel-specific codes of GPIO, I3C, I/O and memory device channels
 */
static void obmf_test_status_types(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);

	status_sweep(test, f, CH_GPIO);
	status_sweep(test, f, CH_I3C);
	status_sweep(test, f, CH_IO);
	status_sweep(test, f, CH_MEMDEV);
}

/*
 * A GPIO Get and Set reach the device as the function driver wrote them,
 * the Get's entries come back with their values, and the Set's response
 * is the echo alone (OBMF-ICP 1.0.0, 5.4, Tables 18 and 19)
 */
static void obmf_test_gpio_values(struct kunit *test)
{
	static const u8 get[] = { 0x01, 0x00, 0x03, 0x00 };
	static const u8 set[] = { 0x01, 0x10, 0x03, 0x00 };
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct fake_step s = {
		.how = FAKE_INLINE,
		.channel = -1,
		.echo = true,
		.plen = 4,
		.payload = { 0x01, 0x10, 0x03, 0x00 },
	};
	struct fake_rec *r;
	size_t rlen;
	u8 resp[8];

	KUNIT_ASSERT_NOT_NULL(test, ch->fdev);
	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test,
			obmf_request(ch->fdev, 0, get, sizeof(get), resp,
				     sizeof(resp), &rlen, 0),
			0);
	KUNIT_EXPECT_EQ(test, rlen, 4);
	KUNIT_EXPECT_MEMEQ(test, resp, s.payload, 4);
	r = &f->log[send_index(f, CH_GPIO)];
	KUNIT_EXPECT_EQ(test, r->len, OBMF_HDR_LEN + 1 + sizeof(get));
	KUNIT_EXPECT_EQ(test, r->msg[OBMF_HDR_LEN], 0);
	KUNIT_EXPECT_MEMEQ(test, &r->msg[OBMF_HDR_LEN + 1], get, sizeof(get));

	s.plen = 0;
	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test,
			obmf_request(ch->fdev, 1, set, sizeof(set), NULL, 0,
				     &rlen, 0),
			0);
	KUNIT_EXPECT_EQ(test, rlen, 0);
	r = &f->log[send_index(f, CH_GPIO)];
	KUNIT_EXPECT_EQ(test, r->len, OBMF_HDR_LEN + 1 + sizeof(set));
	KUNIT_EXPECT_EQ(test, r->msg[OBMF_HDR_LEN], 1);
	KUNIT_EXPECT_MEMEQ(test, &r->msg[OBMF_HDR_LEN + 1], set, sizeof(set));
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_PROTOCOL_ERRORS), 0);
}

/* the wait the core passes to send */
static void obmf_test_wait_clamp(struct kunit *test)
{
	static const unsigned int vecs[][3] = {
		/* floor, timeout_ms, wait */
		{ 0, 0, OBMF_DEFAULT_TIMEOUT_MS },
		{ 0, 20, 20 },
		{ 0, OBMF_MAX_TIMEOUT_MS, OBMF_MAX_TIMEOUT_MS },
		{ 0, OBMF_MAX_TIMEOUT_MS + 1, OBMF_MAX_TIMEOUT_MS },
		{ 1000, 20, 1000 },
		{ 1000, 0, 1000 },
		{ 1000, 5000, 5000 },
		{ 1000, OBMF_MAX_TIMEOUT_MS + 1, OBMF_MAX_TIMEOUT_MS },
	};
	struct obmf_fake *f[2], *fk;
	struct obmf_channel *ch;
	struct fake_rec *r;
	size_t rlen;
	u8 resp[8];
	int i;

	f[0] = core_setup(test, 0);
	f[1] = core_setup(test, 1000);
	for (i = 0; i < ARRAY_SIZE(vecs); i++) {
		fk = f[vecs[i][0] ? 1 : 0];
		ch = chan(fk, CH_GPIO);
		KUNIT_EXPECT_EQ(test,
				obmf_ch_request(ch, 1, NULL, 0, resp,
						sizeof(resp), &rlen,
						vecs[i][1]),
				0);
		r = &fk->log[send_index(fk, CH_GPIO)];
		KUNIT_EXPECT_EQ_MSG(test, r->timeout_ms, vecs[i][2],
				    "vector %d", i);
	}
}

/* a host-side timeout, one send, and send time counts */
static void obmf_test_wait_timeout(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct fake_step s = { .how = FAKE_NEVER, .channel = -1 };
	size_t rlen;
	u8 resp[8];
	s64 ms;
	ktime_t t;

	fake_push(f, &s);
	t = ktime_get();
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 50),
			-ETIMEDOUT);
	ms = ktime_ms_delta(ktime_get(), t);
	KUNIT_EXPECT_GE(test, ms, 50);
	KUNIT_EXPECT_LT(test, ms, 1000);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 0), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TIMEOUTS), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_RESPONSES), 0);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);

	/* one deadline from the send: 200 ms in send, 250 ms wait */
	fake_inject(f, CH_GPIO, OBMF_HDR_RQRESP, (u8[]){ 1 }, 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_LATE), 1);
	fake_push(f, &s);
	f->send_sleep_ms = 200;
	t = ktime_get();
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 250),
			-ETIMEDOUT);
	ms = ktime_ms_delta(ktime_get(), t);
	f->send_sleep_ms = 0;
	KUNIT_EXPECT_GE(test, ms, 250);
	KUNIT_EXPECT_LT(test, ms, 440);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 0), 2);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TIMEOUTS), 2);
}

/*
 * A send that takes its whole wait and succeeds: the reply wait is what
 * is left of the deadline, at least a jiffy, so a reply already in is
 * taken and a missing one times out at once
 */
static void obmf_test_wait_send_late(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct fake_step s = { .how = FAKE_NEVER, .channel = -1 };
	size_t rlen;
	u8 resp[8];
	s64 ms;
	ktime_t t;

	WRITE_ONCE(f->send_sleep_ms, 250);
	t = ktime_get();
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 250),
			0);
	ms = ktime_ms_delta(ktime_get(), t);
	KUNIT_EXPECT_GE(test, ms, 250);
	KUNIT_EXPECT_LT(test, ms, 250 + 300);

	fake_push(f, &s);
	t = ktime_get();
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 250),
			-ETIMEDOUT);
	ms = ktime_ms_delta(ktime_get(), t);
	WRITE_ONCE(f->send_sleep_ms, 0);
	KUNIT_EXPECT_GE(test, ms, 250);
	KUNIT_EXPECT_LT(test, ms, 250 + 300);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TIMEOUTS), 1);
}

/* a 1000 ms floor under a 20 ms request */
static void obmf_test_wait_floor(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 1000);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct fake_step s = { .how = FAKE_NEVER, .channel = -1 };
	size_t rlen;
	u8 resp[8];
	ktime_t t;

	fake_push(f, &s);
	t = ktime_get();
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 20),
			-ETIMEDOUT);
	/* the deadline is in ticks, from within one */
	KUNIT_EXPECT_GE(test, ktime_ms_delta(ktime_get(), t),
			1000 - jiffies_to_msecs(1));
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TIMEOUTS), 1);
}

/* replies from atomic and process context */
static void obmf_test_reply_contexts(struct kunit *test)
{
	static const enum fake_how hows[] = { FAKE_TIMER, FAKE_WORK };
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_IPMI);
	struct fake_step s;
	size_t rlen;
	u8 resp[8];
	int i;

	for (i = 0; i < ARRAY_SIZE(hows); i++) {
		s = (struct fake_step){
			.how = hows[i],
			.delay_ms = 10,
			.channel = -1,
			.echo = true,
			.plen = 2,
			.payload = { 0xc1 + i, 0xc2 },
		};
		fake_push(f, &s);
		KUNIT_EXPECT_EQ(test,
				obmf_ch_request(ch, 0x21, NULL, 0, resp,
						sizeof(resp), &rlen, 500),
				0);
		KUNIT_EXPECT_EQ(test, rlen, 2);
		KUNIT_EXPECT_EQ(test, resp[0], 0xc1 + i);
	}
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_RESPONSES), 2);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TIMEOUTS), 0);
}

/* the first reply wins, a duplicate is counted late */
static void obmf_test_first_reply_wins(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct fake_step s = {
		.how = FAKE_INLINE,
		.count = 2,
		.channel = -1,
		.echo = true,
		.plen = 2,
		.payload = { 0x01, 0x02 },
	};
	size_t rlen;
	u8 resp[8];

	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 0),
			0);
	KUNIT_EXPECT_EQ(test, rlen, 2);
	KUNIT_EXPECT_EQ(test, resp[1], 0x02);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_RESPONSES), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_LATE), 1);

	/* twice from an hrtimer, at the same expiry */
	s.how = FAKE_TIMER;
	s.delay_ms = 10;
	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 500),
			0);
	KUNIT_ASSERT_TRUE(test, fake_wait_idle(f));
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_RESPONSES), 2);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_LATE), 2);
}

/* a reply after the timeout is late, not taken */
static void obmf_test_late_reply(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct fake_step s = {
		.how = FAKE_TIMER,
		.delay_ms = 150,
		.channel = -1,
		.echo = true,
		.plen = 1,
		.payload = { 0x77 },
	};
	size_t rlen;
	u8 resp[8];

	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 50),
			-ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TIMEOUTS), 1);
	KUNIT_ASSERT_TRUE(test, fake_wait_idle(f));
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_LATE), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_RESPONSES), 0);

	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 0),
			0);
	KUNIT_EXPECT_EQ(test, rlen, 4);
	KUNIT_EXPECT_EQ(test, resp[0], 0xa1);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 0), 2);
}

/*
 * After a reply timeout the channel is held, with no timer: the next
 * request waits up to its own wait for the late reply, which it does not
 * take; if it comes, the request is sent with its full wait; if not, the
 * request fails with -EBUSY, nothing sent, counted, one line for the
 * held period, however many requests and timeouts follow. A reply later
 * than any wait still answers no later request. A suspend ends a wait
 * and keeps the hold; a fatal stop ends both.
 */
static void obmf_test_late_hold(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct test_log *log = test_log_case(test, f->tp.dev);
	static const char held[] = "channel 2: reply owed, request refused";
	struct fake_step s = {
		.how = FAKE_TIMER,
		.delay_ms = 300,
		.channel = -1,
		.echo = true,
		.plen = 1,
		.payload = { 0x77 },
	};
	struct fake_step never = { .how = FAKE_NEVER, .channel = -1 };
	int first, late, next, i;
	struct test_call *c;
	unsigned int sends;
	size_t rlen;
	u8 resp[8];
	ktime_t t;

	/* the late reply at 300 ms ends the wait; the request has its own */
	fake_push(f, &s);
	t = ktime_get();
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 50),
			-ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, ch->slot.held);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 0),
			0);
	KUNIT_EXPECT_LT(test, ktime_ms_delta(ktime_get(), t), 800);
	KUNIT_EXPECT_EQ(test, resp[0], 0xa1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_LATE), 1);
	first = fake_find(f, 0, FAKE_SEND, CH_GPIO, 0);
	KUNIT_ASSERT_GE(test, first, 0);
	late = fake_find(f, first + 1, FAKE_RX, CH_GPIO, -1);
	next = fake_find(f, first + 1, FAKE_SEND, CH_GPIO, 0);
	KUNIT_ASSERT_GE(test, late, 0);
	KUNIT_EXPECT_GT(test, next, late);

	/*
	 * a 2000 ms request answered at 3500 ms: the next one, of 1000 ms,
	 * fails -EBUSY at 3000 ms with nothing sent; one after it waits for
	 * the reply at 3500 ms, does not take it, and gets its own
	 */
	s.delay_ms = 3500;
	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 2000),
			-ETIMEDOUT);
	sends = fake_count(f, FAKE_SEND, CH_GPIO, 0);
	t = ktime_get();
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 1000),
			-EBUSY);
	KUNIT_EXPECT_GE(test, ktime_ms_delta(ktime_get(), t),
			1000 - jiffies_to_msecs(2));
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 0), sends);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_HELD_REFUSED), 1);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 2000),
			0);
	KUNIT_EXPECT_EQ(test, resp[0], 0xa1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_LATE), 2);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 0), sends + 1);

	/* a reply never comes: the hold stands, a line for the period */
	fake_push(f, &never);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 50),
			-ETIMEDOUT);
	sends = fake_count(f, FAKE_SEND, CH_GPIO, 0);
	for (i = 0; i < 4; i++)
		KUNIT_EXPECT_EQ(test,
				obmf_ch_request(ch, 1, NULL, 0, resp,
						sizeof(resp), &rlen, 50),
				-EBUSY);
	KUNIT_EXPECT_TRUE(test, ch->slot.held);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 0), sends);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_HELD_REFUSED), 5);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_HELD), 2);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, held), 2);

	/* a suspend ends a wait at once and keeps the hold */
	c = call_start(f, call_request, ch, 0x02, 2000);
	msleep(100);
	t = ktime_get();
	KUNIT_EXPECT_EQ(test, obmf_core_quiesce(f->core), 0);
	KUNIT_EXPECT_LT(test, ktime_ms_delta(ktime_get(), t), 500);
	KUNIT_ASSERT_TRUE(test, call_wait(c));
	KUNIT_EXPECT_EQ(test, c->ret, -EAGAIN);
	KUNIT_EXPECT_TRUE(test, ch->slot.held);
	KUNIT_ASSERT_EQ(test, obmf_core_resume(f->core), 0);
	KUNIT_EXPECT_TRUE(test, ch->slot.held);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 0), sends);

	/* a fatal stop ends the wait and the hold */
	c = call_start(f, call_request, ch, 0x02, 2000);
	msleep(100);
	t = ktime_get();
	obmf_core_fatal(f->core, -EPROTO);
	KUNIT_ASSERT_TRUE(test, call_wait(c));
	KUNIT_EXPECT_EQ(test, c->ret, -EIO);
	KUNIT_EXPECT_LT(test, ktime_ms_delta(ktime_get(), t), 500);
	KUNIT_EXPECT_FALSE(test, ch->slot.held);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 0), sends);
}

/*
 * A request waiting on a held channel when the interface unbinds ends at
 * the stop with -ESHUTDOWN, at once, and the hold with it
 */
static void obmf_test_hold_unbind(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct fake_step never = { .how = FAKE_NEVER, .channel = -1 };
	struct test_call *c;
	size_t rlen;
	u8 resp[8];
	ktime_t t;

	fake_push(f, &never);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 50),
			-ETIMEDOUT);
	c = call_start(f, call_request, ch, 0x02, 3000);
	msleep(100);
	t = ktime_get();
	fake_unbind(f);
	KUNIT_ASSERT_TRUE(test, call_wait(c));
	KUNIT_EXPECT_EQ(test, c->ret, -ESHUTDOWN);
	KUNIT_EXPECT_LT(test, ktime_ms_delta(ktime_get(), t), 1000);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 0), 1);
}

/*
 * replies for another channel, and in either order; each timeout holds
 * the channel until the device's late reply to it
 */
static void obmf_test_reply_other_channel(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *gpio = chan(f, CH_GPIO);
	struct obmf_channel *ipmi = chan(f, CH_IPMI);
	struct fake_step s = {
		.how = FAKE_INLINE,
		.channel = CH_IPMI,
		.echo = true,
		.plen = 1,
	};
	struct test_call *a, *b;
	unsigned int sends;
	size_t rlen;
	u8 resp[8];

	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(gpio, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 30),
			-ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ch_cnt(gpio, OBMF_CH_TIMEOUTS), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ipmi, OBMF_CH_RX_LATE), 1);
	fake_inject(f, CH_GPIO, OBMF_HDR_RQRESP, (u8[]){ 0x01, 0x00 }, 2);
	KUNIT_EXPECT_FALSE(test, gpio->slot.held);

	s.channel = 200;
	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(gpio, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 30),
			-ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_RX_NO_CHANNEL), 1);
	fake_inject(f, CH_GPIO, OBMF_HDR_RQRESP, (u8[]){ 0x01, 0x00 }, 2);
	KUNIT_EXPECT_FALSE(test, gpio->slot.held);

	/* two channels in flight, answered in reverse order */
	s = (struct fake_step){ .how = FAKE_NEVER, .channel = -1 };
	fake_push(f, &s);
	fake_push(f, &s);
	sends = f->sends;
	a = call_start(f, call_request, gpio, 0x02, 2000);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	b = call_start(f, call_request, ipmi, 0x03, 2000);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 2));
	fake_inject(f, CH_IPMI, OBMF_HDR_RQRESP, (u8[]){ 0x03, 0x33 }, 2);
	fake_inject(f, CH_GPIO, OBMF_HDR_RQRESP, (u8[]){ 0x02, 0x22 }, 2);
	KUNIT_ASSERT_TRUE(test, call_wait(a));
	KUNIT_ASSERT_TRUE(test, call_wait(b));
	KUNIT_EXPECT_EQ(test, a->ret, 0);
	KUNIT_EXPECT_EQ(test, a->resp[0], 0x22);
	KUNIT_EXPECT_EQ(test, b->ret, 0);
	KUNIT_EXPECT_EQ(test, b->resp[0], 0x33);
}

/*
 * A reply at the moment of expiry is either the request's reply or late,
 * decided under the slot's rx_lock, and counted once.
 */
static void obmf_test_reply_at_expiry(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct fake_step s = {
		.how = FAKE_TIMER,
		.delay_ms = 20,
		.channel = -1,
		.echo = true,
		.plen = 1,
	};
	int i, ret, ok = 0, to = 0;
	size_t rlen;
	u8 resp[8];

	for (i = 0; i < FAKE_STEPS; i++)
		fake_push(f, &s);
	for (i = 0; i < FAKE_STEPS; i++) {
		ret = obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp), &rlen,
				      20);
		if (!ret)
			ok++;
		else if (ret == -ETIMEDOUT)
			to++;
		else
			KUNIT_FAIL(test, "request %d: %d", i, ret);
	}
	KUNIT_ASSERT_TRUE(test, fake_wait_idle(f));
	KUNIT_EXPECT_EQ(test, ok + to, FAKE_STEPS);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_RESPONSES), ok);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TIMEOUTS), to);
	KUNIT_EXPECT_EQ(test,
			ch_cnt(ch, OBMF_CH_RX_RESPONSES) +
				ch_cnt(ch, OBMF_CH_RX_LATE),
			FAKE_STEPS);
}

/* a completion left by an earlier race cannot end a request */
static void obmf_test_stale_completion(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct fake_step s = { .how = FAKE_NEVER, .channel = -1 };
	size_t rlen;
	u8 resp[8];
	ktime_t t;

	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 0),
			0);
	complete(&ch->slot.done);
	complete(&ch->slot.done);
	fake_push(f, &s);
	t = ktime_get();
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 30),
			-ETIMEDOUT);
	KUNIT_EXPECT_GE(test, ktime_ms_delta(ktime_get(), t), 30);
}

/*
 * A send error after arming returns the send's errno and disarms the slot; a
 * reply raced into it is taken and its data dropped, counted as the code
 * does.
 */
static void obmf_test_send_errors(struct kunit *test)
{
	static const int errs[] = { -EPIPE, -ENOMEM, -ENODEV, -EMSGSIZE,
				    -EAGAIN };
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct fake_step s;
	size_t rlen;
	u8 resp[8];
	int i;

	for (i = 0; i < ARRAY_SIZE(errs); i++) {
		s = (struct fake_step){ .send_ret = errs[i] };
		fake_push(f, &s);
		KUNIT_EXPECT_EQ(test,
				obmf_ch_request(ch, 1, NULL, 0, resp,
						sizeof(resp), &rlen, 0),
				errs[i]);
		KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TX_ERRORS), i + 1);
		KUNIT_EXPECT_FALSE(test, ch->slot.armed);
		KUNIT_EXPECT_EQ(test,
				obmf_ch_request(ch, 1, NULL, 0, resp,
						sizeof(resp), &rlen, 0),
				0);
	}
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);

	s = (struct fake_step){
		.send_ret = -EPIPE,
		.raced = true,
		.how = FAKE_INLINE,
		.channel = -1,
		.echo = true,
		.plen = 1,
		.payload = { 0x99 },
	};
	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 0),
			-EPIPE);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_RESPONSES),
			ARRAY_SIZE(errs) + 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_LATE), 0);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 0),
			0);
	KUNIT_EXPECT_EQ(test, resp[0], 0xa1);
}

/*
 * OBMF-ICP over USB 1.0, 6: a device request on the notification pipe of
 * a channel or command the protocol does not send there is reported, and
 * still handled; a GPIO one and the I3C events (Table 35, 5 to 7) are not
 * reported, nor is any of them from bulk IN. A size beyond the message is
 * left to the malformed count.
 */
static void obmf_test_rx_notify_types(struct kunit *test)
{
	static const struct {
		u8 nr;
		u8 cmd;
		bool unexpected;
	} vecs[] = {
		{ CH_GPIO, OBMF_GPIO_INTERRUPT_NOTIFY_DATAGRAM, false },
		{ CH_I3C, 4, true },
		{ CH_I3C, 5, false },
		{ CH_I3C, 7, false },
		{ CH_I3C, 8, true },
		{ CH_SERIAL, 0, true },
		{ CH_I2C, 0, true },
	};
	static const char *const pipe[] = { "notify", "bulk" };
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_core *core = f->core;
	struct obmf_channel *ch;
	long dreqs, ev = 0, bad, n;
	u8 msg[16];
	size_t len;
	int i, k;

	for (k = 0; k < 2; k++) {
		for (i = 0; i < ARRAY_SIZE(vecs); i++) {
			ch = chan(f, vecs[i].nr);
			dreqs = ch_cnt(ch, OBMF_CH_RX_DEVICE_REQUESTS);
			len = fake_msg(msg, vecs[i].nr, 0,
				       (u8[]){ vecs[i].cmd, 0 }, 2);
			if (k)
				obmf_core_rx(core, msg, len);
			else
				obmf_core_rx_notify(core, msg, len);
			flush_workqueue(core->wq);
			if (!k && vecs[i].unexpected)
				ev++;
			n = ev_cnt(core, OBMF_EV_NOTIFY_UNEXPECTED);
			KUNIT_EXPECT_EQ_MSG(test, n, ev, "%s vector %d",
					    pipe[k], i);
			n = ch_cnt(ch, OBMF_CH_RX_DEVICE_REQUESTS);
			KUNIT_EXPECT_EQ_MSG(test, n, dreqs + 1, "%s vector %d",
					    pipe[k], i);
		}
	}

	len = fake_msg(msg, CH_SERIAL, 0, (u8[]){ 0, 0 }, 2);
	put_unaligned_le16(10, msg + 2);
	bad = if_cnt(core, OBMF_IF_RX_MALFORMED);
	obmf_core_rx_notify(core, msg, len);
	KUNIT_EXPECT_EQ(test, ev_cnt(core, OBMF_EV_NOTIFY_UNEXPECTED), ev);
	KUNIT_EXPECT_EQ(test, if_cnt(core, OBMF_IF_RX_MALFORMED), bad + 1);
}

/* what the receive path drops or keeps */
static void obmf_test_rx_malformed(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct fake_step s = { .how = FAKE_NEVER, .channel = -1 };
	struct obmf_core *core = f->core;
	struct test_call *c;
	unsigned int sends;
	u8 msg[16];

	fake_push(f, &s);
	sends = f->sends;
	c = call_start(f, call_request, ch, 0x06, 2000);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));

	/* shorter than a header */
	fake_rx(f, (u8[]){ CH_GPIO, OBMF_HDR_RQRESP, 0 }, 3);
	KUNIT_EXPECT_EQ(test, if_cnt(core, OBMF_IF_RX_MALFORMED), 1);

	/* a size beyond the message */
	fake_msg(msg, CH_GPIO, OBMF_HDR_RQRESP, (u8[]){ 0x06, 1 }, 2);
	put_unaligned_le16(10, msg + 2);
	fake_rx(f, msg, OBMF_HDR_LEN + 2);
	KUNIT_EXPECT_EQ(test, if_cnt(core, OBMF_IF_RX_MALFORMED), 2);

	/* RqResp 0: a device request, not the reply */
	fake_rx(f, msg, fake_msg(msg, CH_GPIO, 0, (u8[]){ 0x07, 1 }, 2));
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_DEVICE_REQUESTS), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_RESPONSES), 0);
	KUNIT_EXPECT_FALSE(test, completion_done(&c->done));

	/* three bytes after the size: counted, taken with the size */
	fake_msg(msg, CH_GPIO, OBMF_HDR_RQRESP,
		 (u8[]){ 0x06, 0x61, 0x62, 0xe1, 0xe2, 0xe3 }, 6);
	put_unaligned_le16(3, msg + 2);
	fake_rx(f, msg, OBMF_HDR_LEN + 6);
	KUNIT_ASSERT_TRUE(test, call_wait(c));
	KUNIT_EXPECT_EQ(test, c->ret, 0);
	KUNIT_EXPECT_EQ(test, c->resp_len, 2);
	KUNIT_EXPECT_EQ(test, c->resp[1], 0x62);
	KUNIT_EXPECT_EQ(test, if_cnt(core, OBMF_IF_RX_MALFORMED), 3);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_RESPONSES), 1);
}

/* rx_no_channel before the channel table is published */
static void obmf_test_rx_before_publish(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct obmf_core *core;

	f->core = obmf_core_create(&f->tp);
	KUNIT_ASSERT_NOT_NULL(test, f->core);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, fake_unbind_action, f),
			0);
	core = f->core;
	fake_inject(f, 1, OBMF_HDR_RQRESP, (u8[]){ 1 }, 1);
	KUNIT_EXPECT_EQ(test, if_cnt(core, OBMF_IF_RX_NO_CHANNEL), 1);
	fake_inject(f, 0, OBMF_HDR_RQRESP, NULL, 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(core->ch0, OBMF_CH_RX_LATE), 1);
	KUNIT_EXPECT_EQ(test, if_cnt(core, OBMF_IF_RX_MESSAGES), 2);

	/* Counted, not reported, before discovery ends */
	fake_rx(f, (u8[]){ 1, OBMF_HDR_RQRESP, 0 }, 3);
	KUNIT_EXPECT_EQ(test, if_cnt(core, OBMF_IF_RX_MALFORMED), 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(core, OBMF_EV_RX_SHORT), 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(core, OBMF_EV_RX_NO_CHANNEL), 0);
	/* channel 0 takes device requests before publish: an empty one */
	fake_inject(f, 0, 0, NULL, 0);
	flush_workqueue(core->wq);
	KUNIT_EXPECT_EQ(test, ch_cnt(core->ch0, OBMF_CH_RX_DEVICE_REQUESTS), 1);
	KUNIT_EXPECT_EQ(test, if_cnt(core, OBMF_IF_RX_MALFORMED), 2);
	KUNIT_EXPECT_EQ(test, ev_cnt(core, OBMF_EV_BAD_DREQ), 0);
}

/*
 * A late reply that passes echo and length answers only the request
 * that timed out: the next request, the reply still owed, fails with
 * -EBUSY, nothing sent; the late reply ends the hold and is collected
 * for the request that timed out (obmf_ch_owed()), once; the next
 * request is sent and gets its own reply.
 */
static void obmf_test_late_reply_limit(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct fake_step s = { .how = FAKE_NEVER, .channel = -1 };
	unsigned int sends;
	size_t rlen;
	u8 resp[8];

	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 30),
			-ETIMEDOUT);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_owed(ch, 1, resp, sizeof(resp), &rlen, 30),
			-EINPROGRESS);
	sends = READ_ONCE(f->sends);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 30),
			-EBUSY);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_HELD_REFUSED), 1);
	fake_inject(f, CH_GPIO, OBMF_HDR_RQRESP, (u8[]){ 0x01, 0x41 }, 2);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_LATE), 1);
	KUNIT_EXPECT_FALSE(test, ch->slot.held);
	memset(resp, 0, sizeof(resp));
	KUNIT_EXPECT_EQ(test,
			obmf_ch_owed(ch, 1, resp, sizeof(resp), &rlen, 30), 0);
	KUNIT_EXPECT_EQ(test, rlen, 1);
	KUNIT_EXPECT_EQ(test, resp[0], 0x41);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_owed(ch, 1, resp, sizeof(resp), &rlen, 30),
			-ENOENT);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 30),
			0);
	KUNIT_EXPECT_EQ(test, resp[0], 0xa1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TIMEOUTS), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_LATE), 1);
}

/*
 * A suspend keeps the hold after a reply timeout, as the device keeps the
 * request: a request after the resume, the reply still owed, fails with
 * -EBUSY once its wait is over, nothing sent; the late reply ends the
 * hold, and the next request is sent and gets its own reply
 */
static void obmf_test_late_reply_resume(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct fake_step s = { .how = FAKE_NEVER, .channel = -1 };
	static const u8 old[] = { 0x01, 0x0d };
	size_t rlen;
	u8 resp[8];

	fake_push(f, &s);
	s = (struct fake_step){
		.how = FAKE_INLINE,
		.channel = -1,
		.echo = true,
		.plen = 1,
		.payload = { 0x41 },
	};
	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 30),
			-ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, ch->slot.held);
	KUNIT_EXPECT_EQ(test, obmf_core_quiesce(f->core), 0);
	KUNIT_EXPECT_TRUE(test, ch->slot.held);
	KUNIT_ASSERT_EQ(test, obmf_core_resume(f->core), 0);
	KUNIT_EXPECT_TRUE(test, ch->slot.held);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 30),
			-EBUSY);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 0), 1);
	fake_inject(f, CH_GPIO, OBMF_HDR_RQRESP, old, sizeof(old));
	KUNIT_EXPECT_FALSE(test, ch->slot.held);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 30),
			0);
	KUNIT_EXPECT_EQ(test, resp[0], 0x41);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TIMEOUTS), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_LATE), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_HELD_REFUSED), 1);
}

/*
 * A request times out and its channel is held; a suspend and a resume
 * keep the hold. The next request, sent while the late reply is still
 * owed, waits for it: the late reply is dropped, the request gets its own
 * reply, never the old one.
 */
static void obmf_test_hold_across_suspend(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct fake_step s = { .how = FAKE_NEVER, .channel = -1 };
	static const u8 old[] = { 0x01, 0x0d };
	struct test_call *c;
	size_t rlen;
	u8 resp[8];

	fake_push(f, &s);
	s = (struct fake_step){
		.how = FAKE_WORK,
		.delay_ms = 100,
		.channel = -1,
		.echo = true,
		.plen = 1,
		.payload = { 0x4e },
	};
	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 30),
			-ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, obmf_core_quiesce(f->core), 0);
	KUNIT_ASSERT_EQ(test, obmf_core_resume(f->core), 0);
	c = call_start(f, call_request, ch, 0x01, 1000);
	msleep(100);
	/* still held: nothing sent since the timed-out request */
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 0), 1);
	fake_inject(f, CH_GPIO, OBMF_HDR_RQRESP, old, sizeof(old));
	KUNIT_ASSERT_TRUE(test, call_wait(c));
	KUNIT_EXPECT_EQ(test, c->ret, 0);
	KUNIT_EXPECT_EQ(test, c->resp[0], 0x4e);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 0), 2);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_LATE), 1);
}

/* The hold wait of the case below, then the resume before the arm */
static int test_wait_then_resume(struct obmf_core *core, struct obmf_slot *slot,
				 unsigned int wait_ms)
{
	struct kunit *test = kunit_get_current_test();
	int ret;

	kunit_deactivate_static_stub(test, obmf_slot_wait_late);
	ret = obmf_slot_wait_late(core, slot, wait_ms);
	KUNIT_EXPECT_EQ(test, obmf_core_resume(core), 0);
	return ret;
}

/*
 * A request that finds its held channel's core suspended fails -EAGAIN
 * and does not arm, though the core resumes before it would: nothing is
 * sent on the held channel, and the late reply then ends the hold
 * without answering it. The next request gets its own reply.
 */
static void obmf_test_hold_resume_race(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct fake_step s = { .how = FAKE_NEVER, .channel = -1 };
	static const u8 old[] = { 0x01, 0x0d };
	size_t rlen;
	u8 resp[8];

	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 30),
			-ETIMEDOUT);
	KUNIT_ASSERT_TRUE(test, READ_ONCE(ch->slot.held));
	KUNIT_ASSERT_EQ(test, obmf_core_quiesce(f->core), 0);
	kunit_activate_static_stub(test, obmf_slot_wait_late,
				   test_wait_then_resume);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 30),
			-EAGAIN);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&ch->cnt[OBMF_CH_HELD_REFUSED]),
			0);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ch->slot.held));
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 0), 1);
	fake_inject(f, CH_GPIO, OBMF_HDR_RQRESP, old, sizeof(old));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ch->slot.held));
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 0),
			0);
	KUNIT_EXPECT_EQ(test, resp[0], 0xa1);
}

/* a fatal error from atomic context */
static void obmf_test_fatal(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct fake_step s = { .how = FAKE_NEVER, .channel = -1 };
	struct test_call *c;
	unsigned int sends;
	size_t rlen;
	u8 resp[8];

	fake_push(f, &s);
	sends = f->sends;
	c = call_start(f, call_request, ch, 1, 5000);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	fake_fatal_in(f, -EPROTO, 10);
	KUNIT_ASSERT_TRUE(test, call_wait(c));
	KUNIT_EXPECT_EQ(test, c->ret, -EIO);
	KUNIT_EXPECT_LT(test, ktime_ms_delta(c->end, c->start), 1000);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_FAILED);
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_FATAL_ERRORS), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TIMEOUTS), 0);

	fake_fatal_in(f, -EPROTO, 1);
	msleep(20);
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_FATAL_ERRORS), 1);

	sends = f->sends;
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 0),
			-EIO);
	KUNIT_EXPECT_EQ(test, f->sends, sends);
}

/*
 * On unplug a waiting request ends -ESHUTDOWN; once stopped every new
 * request fails -ENODEV with nothing sent, and a fatal error does not move
 * a stopped core.
 */
static void obmf_test_stopped(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct fake_step s = { .how = FAKE_NEVER, .channel = -1 };
	struct test_call *c;
	unsigned int sends;

	fake_push(f, &s);
	sends = f->sends;
	c = call_start(f, call_request, ch, 1, 5000);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	f->probe_stop = true;
	f->probe_ch = chan(f, CH_IPMI);
	f->attached = false;
	fake_unbind(f);
	KUNIT_ASSERT_TRUE(test, call_wait(c));
	KUNIT_EXPECT_EQ(test, c->ret, -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, f->stop_state, OBMF_STOPPED);
	KUNIT_EXPECT_EQ(test, f->stop_state_after, OBMF_STOPPED);
	KUNIT_EXPECT_EQ(test, f->stop_fatals, 0);
	KUNIT_EXPECT_EQ(test, f->stop_req_ret, -ENODEV);
	KUNIT_EXPECT_EQ(test, f->stop_sends_after, f->stop_sends_before);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_STOP, -1, -1), 1);
}

/*
 * On unplug every waiting request, one per channel up to the last
 * channel, ends -ESHUTDOWN at once, not at its timeout
 */
static void obmf_test_unplug_waiters(struct kunit *test)
{
	static const int nr[] = { CH_GPIO, CH_IPMI, CH_IO, CH_MEMDEV };
	struct obmf_fake *f = core_setup(test, 0);
	struct fake_step s = { .how = FAKE_NEVER, .channel = -1 };
	struct test_call *c[ARRAY_SIZE(nr)];
	unsigned int sends;
	int i;

	for (i = 0; i < ARRAY_SIZE(nr); i++) {
		fake_push(f, &s);
		sends = f->sends;
		c[i] = call_start(f, call_request, chan(f, nr[i]), 1, 5000);
		KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	}
	f->attached = false;
	fake_unbind(f);
	for (i = 0; i < ARRAY_SIZE(nr); i++) {
		KUNIT_ASSERT_TRUE(test, call_wait(c[i]));
		KUNIT_EXPECT_EQ_MSG(test, c[i]->ret, -ESHUTDOWN, "channel %d",
				    nr[i]);
		KUNIT_EXPECT_LT_MSG(test,
				    ktime_ms_delta(c[i]->end, c[i]->start),
				    1000, "channel %d", nr[i]);
	}
}

/*
 * On unplug a request waiting for its turn behind the one in flight on
 * its channel ends -ESHUTDOWN as well: it began before the stop. Nothing
 * more is sent.
 */
static void obmf_test_unplug_queued(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct fake_step s = { .how = FAKE_NEVER, .channel = -1 };
	struct test_call *first, *second;
	unsigned int sends;

	fake_push(f, &s);
	sends = f->sends;
	first = call_start(f, call_request, ch, 1, 5000);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	second = call_start(f, call_request, ch, 2, 5000);
	/*
	 * Long enough for it to wait on the slot behind the first; if it
	 * were not yet in the call, it would begin after the stop and the
	 * row would fail, never pass wrongly
	 */
	msleep(100);
	KUNIT_EXPECT_FALSE(test, completion_done(&second->done));
	KUNIT_EXPECT_EQ(test, f->sends, sends + 1);
	f->attached = false;
	fake_unbind(f);
	KUNIT_ASSERT_TRUE(test, call_wait(first));
	KUNIT_ASSERT_TRUE(test, call_wait(second));
	KUNIT_EXPECT_EQ(test, first->ret, -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, second->ret, -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, f->sends, sends + 1);
}

/*
 * On unplug a request whose transfer is in progress, which the transport's
 * stop cancels with -ENODEV, ends -ESHUTDOWN
 */
static void obmf_test_unplug_sending(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct test_call *c;
	unsigned int sends;

	WRITE_ONCE(f->send_sleep_chans, BIT(CH_GPIO));
	WRITE_ONCE(f->send_sleep_ret, -ENODEV);
	WRITE_ONCE(f->send_sleep_ms, 500);
	sends = f->sends;
	c = call_start(f, call_request, ch, 1, 5000);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	f->attached = false;
	fake_unbind(f);
	KUNIT_ASSERT_TRUE(test, call_wait(c));
	KUNIT_EXPECT_EQ(test, c->ret, -ESHUTDOWN);
}

/*
 * A wait for the response a held channel owes ends -ESHUTDOWN at the
 * unplug, the request lost, at once; after a transport failure it ends
 * -ECONNRESET
 */
static void obmf_test_owed_ended(struct kunit *test, bool unplug)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct fake_step never = { .how = FAKE_NEVER, .channel = -1 };
	struct test_call *c;
	size_t rlen;
	u8 resp[8];

	fake_push(f, &never);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 50),
			-ETIMEDOUT);
	KUNIT_ASSERT_TRUE(test, READ_ONCE(ch->slot.held));
	c = call_start(f, call_owed, ch, 1, 3000);
	msleep(100);
	KUNIT_EXPECT_FALSE(test, completion_done(&c->done));
	if (unplug) {
		f->attached = false;
		fake_unbind(f);
	} else {
		obmf_core_fatal(f->core, -EIO);
	}
	KUNIT_ASSERT_TRUE(test, call_wait(c));
	KUNIT_EXPECT_EQ(test, c->ret, unplug ? -ESHUTDOWN : -ECONNRESET);
	KUNIT_EXPECT_LT(test, ktime_ms_delta(c->end, c->start), 1000);
}

/*
 * An owed wait queued on the slot behind a request waiting on the hold:
 * at the unplug both end -ESHUTDOWN; the owed wait, which began before
 * the stop, finds the reply still owed and lost
 */
static void obmf_test_owed_queued(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct fake_step never = { .how = FAKE_NEVER, .channel = -1 };
	struct test_call *req, *owed;
	size_t rlen;
	u8 resp[8];

	fake_push(f, &never);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 50),
			-ETIMEDOUT);
	KUNIT_ASSERT_TRUE(test, READ_ONCE(ch->slot.held));
	req = call_start(f, call_request, ch, 2, 3000);
	msleep(100);
	/* The request waits on the hold with the slot taken */
	KUNIT_ASSERT_TRUE(test, mutex_is_locked(&ch->slot.lock));
	owed = call_start(f, call_owed, ch, 1, 3000);
	/* As in obmf_test_unplug_queued: a late start can only fail the row */
	msleep(100);
	KUNIT_EXPECT_FALSE(test, completion_done(&req->done));
	KUNIT_EXPECT_FALSE(test, completion_done(&owed->done));
	f->attached = false;
	fake_unbind(f);
	KUNIT_ASSERT_TRUE(test, call_wait(req));
	KUNIT_ASSERT_TRUE(test, call_wait(owed));
	KUNIT_EXPECT_EQ(test, req->ret, -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, owed->ret, -ESHUTDOWN);
}

static void obmf_test_owed_unplug(struct kunit *test)
{
	obmf_test_owed_ended(test, true);
}

static void obmf_test_owed_failed(struct kunit *test)
{
	obmf_test_owed_ended(test, false);
}

/*
 * A request armed at quiesce ends with its reply, which comes after quiesce
 * was called and before the transport quiesces.
 */
static void obmf_test_quiesce_armed_reply(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct fake_step s = {
		.how = FAKE_WORK,
		.delay_ms = 200,
		.channel = -1,
		.echo = true,
		.plen = 1,
		.payload = { 0x5e },
	};
	struct test_call *c;
	unsigned int sends;
	int q, rx, from;
	size_t rlen;
	u8 resp[8];

	fake_push(f, &s);
	sends = f->sends;
	c = call_start(f, call_request, ch, 1, 2000);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	from = fake_nlog(f);
	KUNIT_EXPECT_EQ(test, obmf_core_quiesce(f->core), 0);
	KUNIT_ASSERT_TRUE(test, call_wait(c));
	KUNIT_EXPECT_EQ(test, c->ret, 0);
	KUNIT_EXPECT_EQ(test, c->resp[0], 0x5e);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_QUIESCED);
	rx = fake_find(f, from, FAKE_RX, CH_GPIO, -1);
	q = fake_find(f, from, FAKE_QUIESCE, -1, -1);
	KUNIT_EXPECT_GE(test, rx, 0);
	KUNIT_EXPECT_GT(test, q, rx);

	KUNIT_EXPECT_EQ(test, obmf_core_resume(f->core), 0);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 0),
			0);
}

/* a request armed at quiesce ends with its timeout */
static void obmf_test_quiesce_armed_timeout(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct fake_step s = { .how = FAKE_NEVER, .channel = -1 };
	struct test_call *c;
	unsigned int sends;
	int i, q;

	fake_push(f, &s);
	sends = f->sends;
	c = call_start(f, call_request, ch, 1, 200);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	i = send_index(f, CH_GPIO);
	KUNIT_EXPECT_EQ(test, obmf_core_quiesce(f->core), 0);
	KUNIT_ASSERT_TRUE(test, call_wait(c));
	KUNIT_EXPECT_EQ(test, c->ret, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TIMEOUTS), 1);
	q = fake_find(f, i, FAKE_QUIESCE, -1, -1);
	KUNIT_ASSERT_GT(test, q, i);
	KUNIT_EXPECT_GE(test, ktime_ms_delta(f->log[q].t, f->log[i].t),
			200 - 2 * jiffies_to_msecs(1));
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_QUIESCED);
}

/* -EAGAIN while quiesced, nothing armed or sent */
static void obmf_test_quiesce_new_request(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	unsigned int sends;
	size_t rlen;
	u8 resp[8];

	KUNIT_EXPECT_EQ(test, obmf_core_quiesce(f->core), 0);
	sends = f->sends;
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 0),
			-EAGAIN);
	KUNIT_EXPECT_EQ(test, obmf_ctrl_read(f->core, 0, resp, 4), -EAGAIN);
	KUNIT_EXPECT_EQ(test, f->sends, sends);
	KUNIT_EXPECT_FALSE(test, ch->slot.armed);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TX_REQUESTS), 0);
	KUNIT_EXPECT_EQ(test, f->quiesced_sends, 0);

	KUNIT_EXPECT_EQ(test, obmf_core_resume(f->core), 0);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 0),
			0);
}

/*
 * A device request that arrives as the transport quiesces stays queued, and
 * is delivered once after resume with its answer sent.
 */
static void obmf_test_quiesce_dreq_held(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct obmf_test_fn *fn = test_fn_publish(f, ch);
	struct fake_rec *r;
	int res, a;

	f->q_len = gpio_notify(f->q_msg, CH_GPIO);
	KUNIT_EXPECT_EQ(test, obmf_core_quiesce(f->core), 0);
	msleep(50);
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_DEVICE_REQUESTS), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&fn->calls), 0);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 1), 0);

	KUNIT_EXPECT_EQ(test, obmf_core_resume(f->core), 0);
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, atomic_read(&fn->calls), 1);
	KUNIT_EXPECT_EQ(test, fn->cmd, FAKE_GPIO_INTERRUPT_NOTIFY);
	KUNIT_EXPECT_EQ(test, fn->answer_ret, 0);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 1), 1);
	res = fake_find(f, 0, FAKE_RESUME, -1, -1);
	a = fake_find(f, 0, FAKE_SEND, CH_GPIO, 1);
	KUNIT_ASSERT_GE(test, a, 0);
	KUNIT_EXPECT_GT(test, a, res);
	r = &f->log[a];
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_EQ(test, r->msg[4], FAKE_GPIO_INTERRUPT_NOTIFY);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TX_ANSWERS), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS), 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_DROPPED), 0);
	KUNIT_EXPECT_EQ(test, f->quiesced_sends, 0);
}

/*
 * A delivery in progress at quiesce finishes, and its answer goes out,
 * before the core quiesces.
 */
static void obmf_test_quiesce_delivery(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct obmf_test_fn *fn = test_fn_publish(f, ch);
	struct test_call *c;
	int q, a;
	u8 msg[16];

	fn->hold = true;
	fake_rx(f, msg, gpio_notify(msg, CH_GPIO));
	KUNIT_ASSERT_TRUE(test, test_wait(&fn->entered));
	c = call_start(f, call_quiesce, NULL, 0, 0);
	msleep(100);
	KUNIT_EXPECT_FALSE(test, completion_done(&c->done));
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_QUIESCE, -1, -1), 0);
	complete(&fn->release);
	KUNIT_ASSERT_TRUE(test, call_wait(c));
	KUNIT_EXPECT_EQ(test, c->ret, 0);
	KUNIT_EXPECT_EQ(test, fn->answer_ret, 0);
	a = fake_find(f, 0, FAKE_SEND, CH_GPIO, 1);
	q = fake_find(f, 0, FAKE_QUIESCE, -1, -1);
	KUNIT_ASSERT_GE(test, a, 0);
	KUNIT_EXPECT_GT(test, q, a);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TX_ANSWERS), 1);
	KUNIT_EXPECT_EQ(test, obmf_core_resume(f->core), 0);
}

/*
 * A failed resume leaves the core failed with its delivery works disabled:
 * nothing queued is delivered or answered. The records are counted
 * rx_dropped when the channel is freed, after its debugfs files are gone, so
 * that count is not read here.
 */
static void obmf_test_resume_fails(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct obmf_test_fn *fn = test_fn_publish(f, ch);
	unsigned int sends;
	bool queued;
	size_t rlen;
	u8 resp[8];

	f->q_len = gpio_notify(f->q_msg, CH_GPIO);
	KUNIT_EXPECT_EQ(test, obmf_core_quiesce(f->core), 0);
	f->resume_ret = -EPROTO;
	KUNIT_EXPECT_EQ(test, obmf_core_resume(f->core), -EPROTO);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_FAILED);
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_FATAL_ERRORS), 1);
	/* Its function devices stay: only a failed discovery gives it up */
	KUNIT_EXPECT_EQ(test, atomic_read(&f->releases), 0);

	sends = f->sends;
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 0),
			-EIO);
	msleep(50);
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, f->sends, sends);
	KUNIT_EXPECT_EQ(test, atomic_read(&fn->calls), 0);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 1), 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS), 0);
	scoped_guard(spinlock_irqsave, &ch->dreq_lock)
		queued = !list_empty(&ch->queue);
	KUNIT_EXPECT_TRUE(test, queued);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_DROPPED), 0);
}

static int test_slow_probe(struct auxiliary_device *adev,
			   const struct auxiliary_device_id *id)
{
	return 0;
}

static void test_slow_remove(struct auxiliary_device *adev)
{
	msleep(1000);
}

/* The cases' drivers bind only a fake transport's I2C device */
static const struct auxiliary_device_id test_slow_ids[] = {
	{ .name = "obmf.test-i2c" },
	{}
};

static struct auxiliary_driver test_slow_driver = {
	.name = "test-slow",
	.probe = test_slow_probe,
	.remove = test_slow_remove,
	.id_table = test_slow_ids,
};

KUNIT_DEFINE_ACTION_WRAPPER(test_slow_unregister, auxiliary_driver_unregister,
			    struct auxiliary_driver *);

/*
 * A request timing out while a function driver's remove holds the core in
 * UNBINDING stops the core; a request still waiting ends -ESHUTDOWN, and
 * the state ends STOPPED
 */
static void obmf_test_unbind_timeout(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct fake_step s = { .how = FAKE_NEVER, .channel = -1 };
	struct test_call *quick, *slow;
	unsigned int sends;

	KUNIT_ASSERT_NULL(test, chan(f, CH_I2C)->fdev->adev.dev.driver);
	KUNIT_ASSERT_EQ(test, auxiliary_driver_register(&test_slow_driver), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, test_slow_unregister,
						  &test_slow_driver),
			0);
	KUNIT_ASSERT_PTR_EQ(test, chan(f, CH_I2C)->fdev->adev.dev.driver,
			    &test_slow_driver.driver);

	fake_push(f, &s);
	fake_push(f, &s);
	sends = f->sends;
	quick = call_start(f, call_request, chan(f, CH_GPIO), 1, 100);
	slow = call_start(f, call_request, chan(f, CH_IO), 1, 5000);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 2));
	f->probe_stop = true;
	f->probe_ch = chan(f, CH_IPMI);
	fake_unbind(f);

	KUNIT_ASSERT_TRUE(test, call_wait(quick));
	KUNIT_ASSERT_TRUE(test, call_wait(slow));
	KUNIT_EXPECT_EQ(test, quick->ret, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, slow->ret, -ESHUTDOWN);
	/* Woken by the stop at the timeout, not at the end of remove */
	KUNIT_EXPECT_LT(test, ktime_ms_delta(slow->end, slow->start), 500);
	KUNIT_EXPECT_EQ(test, f->stop_state, OBMF_STOPPED);
	KUNIT_EXPECT_EQ(test, f->stop_state_after, OBMF_STOPPED);
	KUNIT_EXPECT_EQ(test, f->stop_fatals, 0);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_STOP, -1, -1), 1);
	/* The timeout while unbinding is no event */
	KUNIT_EXPECT_EQ(test, f->stop_events[OBMF_EV_NO_RESPONSE], 0);
}

/*
 * A request whose send times out while a function driver's remove holds
 * the core in UNBINDING stops the core as a reply timeout does: a request
 * still waiting ends -ESHUTDOWN then, not at the end of remove
 */
static void obmf_test_unbind_send_timeout(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct fake_step never = { .how = FAKE_NEVER, .channel = -1 };
	struct fake_step out = { .send_ret = -ETIMEDOUT };
	struct test_call *quick, *slow;
	unsigned int sends;

	KUNIT_ASSERT_NULL(test, chan(f, CH_I2C)->fdev->adev.dev.driver);
	KUNIT_ASSERT_EQ(test, auxiliary_driver_register(&test_slow_driver), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, test_slow_unregister,
						  &test_slow_driver),
			0);
	KUNIT_ASSERT_PTR_EQ(test, chan(f, CH_I2C)->fdev->adev.dev.driver,
			    &test_slow_driver.driver);

	fake_push(f, &never);
	fake_push(f, &out);
	sends = f->sends;
	slow = call_start(f, call_request, chan(f, CH_IO), 1, 5000);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	/* the second send returns its -ETIMEDOUT once the unbind runs */
	WRITE_ONCE(f->send_until_unbind, true);
	quick = call_start(f, call_request, chan(f, CH_GPIO), 1, 5000);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 2));
	fake_unbind(f);

	KUNIT_ASSERT_TRUE(test, call_wait(quick));
	KUNIT_ASSERT_TRUE(test, call_wait(slow));
	KUNIT_EXPECT_EQ(test, quick->ret, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, slow->ret, -ESHUTDOWN);
	KUNIT_EXPECT_LT(test, ktime_ms_delta(slow->end, slow->start), 500);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_STOP, -1, -1), 1);
}

/*
 * A live core that fails, then is quiesced and resumed, stays failed and
 * keeps its function devices: the transport is quiesced and resumed, and
 * nothing gives the device up. The same for one that fails while
 * quiesced and whose transport resumes.
 */
static void obmf_test_pm_failed(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);

	obmf_core_fatal(f->core, -EIO);
	KUNIT_ASSERT_EQ(test, obmf_core_state(f->core), OBMF_FAILED);
	KUNIT_EXPECT_EQ(test, obmf_core_quiesce(f->core), 0);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_FAILED);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_QUIESCE, -1, -1), 1);
	KUNIT_EXPECT_EQ(test, obmf_core_resume(f->core), 0);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_FAILED);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_RESUME, -1, -1), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->releases), 0);
	KUNIT_EXPECT_NOT_NULL(test, chan(f, CH_I2C)->fdev);
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_FATAL_ERRORS), 1);

	f = core_setup(test, 0);
	KUNIT_EXPECT_EQ(test, obmf_core_quiesce(f->core), 0);
	obmf_core_fatal(f->core, -EIO);
	KUNIT_EXPECT_EQ(test, obmf_core_resume(f->core), 0);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_FAILED);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->releases), 0);
	KUNIT_EXPECT_NOT_NULL(test, chan(f, CH_I2C)->fdev);
}

/* The hold driver's remove waits until the case lets it go */
static DECLARE_COMPLETION(test_hold_entered);
static DECLARE_COMPLETION(test_hold_go);

static int test_hold_probe(struct auxiliary_device *adev,
			   const struct auxiliary_device_id *id)
{
	return 0;
}

static void test_hold_remove(struct auxiliary_device *adev)
{
	complete(&test_hold_entered);
	wait_for_completion_timeout(&test_hold_go,
				    msecs_to_jiffies(FAKE_WAIT_MS));
}

static struct auxiliary_driver test_hold_driver = {
	.name = "test-hold",
	.probe = test_hold_probe,
	.remove = test_hold_remove,
	.id_table = test_slow_ids,
};

struct test_unbind_call {
	struct work_struct work;
	struct obmf_fake *f;
};

static void test_unbind_work(struct work_struct *work)
{
	struct test_unbind_call *u =
		container_of(work, struct test_unbind_call, work);

	fake_unbind(u->f);
}

/*
 * A quiesce and a resume while an unbind waits for a function driver's
 * remove leave the core UNBINDING: the unbind goes on to stop the
 * transport once, and nothing gives the device up
 */
static void obmf_test_pm_unbinding(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_core *core = f->core;
	struct test_unbind_call u = { .f = f };
	int state, q, r;

	KUNIT_ASSERT_NULL(test, chan(f, CH_I2C)->fdev->adev.dev.driver);
	reinit_completion(&test_hold_entered);
	reinit_completion(&test_hold_go);
	KUNIT_ASSERT_EQ(test, auxiliary_driver_register(&test_hold_driver), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, test_slow_unregister,
						  &test_hold_driver),
			0);
	KUNIT_ASSERT_PTR_EQ(test, chan(f, CH_I2C)->fdev->adev.dev.driver,
			    &test_hold_driver.driver);

	INIT_WORK_ONSTACK(&u.work, test_unbind_work);
	queue_work(f->callwq, &u.work);
	if (!wait_for_completion_timeout(&test_hold_entered,
					 msecs_to_jiffies(FAKE_WAIT_MS))) {
		complete(&test_hold_go);
		flush_work(&u.work);
		destroy_work_on_stack(&u.work);
		KUNIT_FAIL_AND_ABORT(test, "the unbind never reached remove");
	}
	q = obmf_core_quiesce(core);
	r = obmf_core_resume(core);
	state = obmf_core_state(core);
	complete(&test_hold_go);
	flush_work(&u.work);
	destroy_work_on_stack(&u.work);

	KUNIT_EXPECT_EQ(test, q, 0);
	KUNIT_EXPECT_EQ(test, r, 0);
	KUNIT_EXPECT_EQ(test, state, OBMF_UNBINDING);
	KUNIT_EXPECT_NULL(test, f->core);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_STOP, -1, -1), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->releases), 0);
}

#define TEST_FLOOD 8

/* The fake whose channel the flood driver's unbind floods */
static struct obmf_fake *test_flood_fake;

static void test_flood(void *data)
{
	static const u8 other[] = { 0x01, 0x00 };
	struct obmf_fdev *fdev = data;
	struct obmf_fake *f = test_flood_fake;
	int i;

	WRITE_ONCE(f->answer_ret, -ETIMEDOUT);
	for (i = 0; i < TEST_FLOOD; i++)
		fake_inject(f, fdev->info->number, 0, other, sizeof(other));
}

static int test_flood_probe(struct auxiliary_device *adev,
			    const struct auxiliary_device_id *id)
{
	struct obmf_fdev *fdev = to_obmf_fdev(adev);
	int ret;

	ret = devm_obmf_enable(fdev);
	if (ret)
		return ret;
	return devm_add_action_or_reset(&adev->dev, test_flood, fdev);
}

static struct auxiliary_driver test_flood_driver = {
	.name = "test-flood",
	.probe = test_flood_probe,
	.id_table = test_slow_ids,
};

/*
 * Device requests that keep coming in an attached unbind, their answers
 * timing out: the first timeout stops the core, and no answer is sent
 * after it, so the unbind does not wait a timeout per request
 */
static void obmf_test_unbind_answers(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_fdev *fdev = chan(f, CH_I2C)->fdev;
	int ret, rx, answers;

	KUNIT_ASSERT_NULL(test, fdev->adev.dev.driver);
	test_flood_fake = f;
	ret = auxiliary_driver_register(&test_flood_driver);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ret = kunit_add_action_or_reset(test, test_slow_unregister,
					&test_flood_driver);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_PTR_EQ(test, fdev->adev.dev.driver,
			    &test_flood_driver.driver);

	rx = fake_count(f, FAKE_RX, CH_I2C, -1);
	answers = fake_count(f, FAKE_SEND, CH_I2C, 1);
	fake_unbind(f);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_RX, CH_I2C, -1),
			rx + TEST_FLOOD);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_I2C, 1), answers + 1);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_STOP, -1, -1), 1);
}

/* The last answer sent on channel @nr */
static struct fake_rec *last_answer(struct obmf_fake *f, int nr)
{
	int i = -1, last = -1;

	while ((i = fake_find(f, i + 1, FAKE_SEND, nr, 1)) >= 0)
		last = i;
	KUNIT_ASSERT_GE(f->test, last, 0);
	return &f->log[last];
}

/* The answers sent on channel @nr with header status @status */
static int answers_with(struct obmf_fake *f, int nr, u8 status)
{
	int i = -1, n = 0;

	while ((i = fake_find(f, i + 1, FAKE_SEND, nr, 1)) >= 0)
		n += (f->log[i].msg[1] & OBMF_HDR_STATUS) == status;
	return n;
}

/* The request the keep driver kept last */
static struct obmf_dreq *test_keep_dreq;

static int test_keep_request(struct obmf_fdev *fdev, struct obmf_dreq *dreq)
{
	WRITE_ONCE(test_keep_dreq, dreq);
	return -EINPROGRESS;
}

static const struct obmf_fdev_ops test_keep_ops = {
	.device_request = test_keep_request,
};

static int test_keep_probe(struct auxiliary_device *adev,
			   const struct auxiliary_device_id *id)
{
	struct obmf_fdev *fdev = to_obmf_fdev(adev);
	int ret;

	ret = devm_obmf_enable(fdev);
	if (ret)
		return ret;
	return devm_obmf_publish(fdev, &test_keep_ops);
}

/* Binds only a fake transport's GPIO device */
static const struct auxiliary_device_id test_keep_ids[] = {
	{ .name = "obmf.test-gpio" },
	{}
};

static struct auxiliary_driver test_keep_driver = {
	.name = "test-keep",
	.probe = test_keep_probe,
	.id_table = test_keep_ids,
};

/*
 * A driver unbound while it keeps a device request due an answer: the
 * unbind answers it, once, with the default answer
 */
static void obmf_test_unbind_kept(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct obmf_fdev *fdev = ch->fdev;
	struct obmf_dreq *dreq;
	struct fake_rec *r;
	u8 msg[16];

	KUNIT_ASSERT_NOT_NULL(test, fdev);
	KUNIT_ASSERT_NULL(test, fdev->adev.dev.driver);
	WRITE_ONCE(test_keep_dreq, NULL);
	KUNIT_ASSERT_EQ(test, auxiliary_driver_register(&test_keep_driver), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, test_slow_unregister,
						  &test_keep_driver),
			0);
	KUNIT_ASSERT_PTR_EQ(test, fdev->adev.dev.driver,
			    &test_keep_driver.driver);

	fake_rx(f, msg, gpio_notify(msg, CH_GPIO));
	flush_workqueue(f->core->wq);
	dreq = READ_ONCE(test_keep_dreq);
	KUNIT_ASSERT_NOT_NULL(test, dreq);
	KUNIT_EXPECT_TRUE(test, dreq->answer_due);
	KUNIT_EXPECT_EQ(test, dreq_out(ch), 1);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 1), 0);

	device_release_driver(&fdev->adev.dev);
	WRITE_ONCE(test_keep_dreq, NULL);
	KUNIT_EXPECT_NULL(test, fdev->adev.dev.driver);
	KUNIT_EXPECT_FALSE(test, ch->bound);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 1), 1);
	r = last_answer(f, CH_GPIO);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_EQ(test, r->msg[4], FAKE_GPIO_INTERRUPT_NOTIFY);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS), 1);
	KUNIT_EXPECT_EQ(test, dreq_out(ch), 0);
}

/* What the channel unbind cases' driver does in its teardown, and saw */
struct test_ub {
	struct obmf_fake *f;
	bool keep;
	unsigned int nreq;
	bool io;
	int ret[3];
	s64 ms[3];
	int errno_after;
	int io_ret;
};

static struct test_ub *test_ub_seen;

/*
 * Between unpublish and disable: @nreq requests on its channel, then
 * with @io one on another channel; once
 */
static void test_ub_teardown(void *data)
{
	struct obmf_fdev *fdev = data;
	struct test_ub *u = test_ub_seen;
	unsigned int i, n = u->nreq;
	ktime_t start;
	size_t rlen;
	u8 resp[8];

	u->nreq = 0;
	for (i = 0; i < n && i < ARRAY_SIZE(u->ret); i++) {
		start = ktime_get();
		u->ret[i] = obmf_request(fdev, 0x01, NULL, 0, resp,
					 sizeof(resp), &rlen, 0);
		u->ms[i] = ktime_ms_delta(ktime_get(), start);
		if (!i)
			u->errno_after = obmf_fdev_errno(fdev);
	}
	if (u->io)
		u->io_ret = obmf_ch_request(u->f->core->chans[CH_IO], 0x01,
					    NULL, 0, resp, sizeof(resp), &rlen,
					    0);
	u->io = false;
}

static int test_ub_probe(struct auxiliary_device *adev,
			 const struct auxiliary_device_id *id)
{
	struct obmf_fdev *fdev = to_obmf_fdev(adev);
	const struct obmf_fdev_ops *ops = test_ub_seen->keep ? &test_keep_ops :
							       NULL;
	int ret;

	ret = devm_obmf_enable(fdev);
	if (!ret)
		ret = devm_add_action_or_reset(&adev->dev, test_ub_teardown,
					       fdev);
	if (!ret)
		ret = devm_obmf_publish(fdev, ops);
	return ret;
}

static struct auxiliary_driver test_ub_driver = {
	.name = "test-unbind",
	.probe = test_ub_probe,
	.id_table = test_slow_ids,
};

/* The core cases' fake with test_ub_driver bound to the I2C channel */
static struct obmf_fake *ub_setup(struct kunit *test, bool keep,
				  struct test_ub **up)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_fdev *fdev = chan(f, CH_I2C)->fdev;
	struct test_ub *u;

	u = kunit_kzalloc(test, sizeof(*u), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, u);
	u->f = f;
	u->keep = keep;
	test_ub_seen = u;
	/* The channel the teardown also sends on (io), with its buffers */
	chan(f, CH_IO);
	KUNIT_ASSERT_NOT_NULL(test, fdev);
	KUNIT_ASSERT_NULL(test, fdev->adev.dev.driver);
	KUNIT_ASSERT_EQ(test, auxiliary_driver_register(&test_ub_driver), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, test_slow_unregister,
						  &test_ub_driver),
			0);
	KUNIT_ASSERT_PTR_EQ(test, fdev->adev.dev.driver,
			    &test_ub_driver.driver);
	*up = u;
	return f;
}

/* Unbinds the I2C channel's driver only; its time in ms */
static s64 ub_unbind(struct obmf_fake *f)
{
	struct device *dev = &chan(f, CH_I2C)->fdev->adev.dev;
	ktime_t start = ktime_get();

	device_release_driver(dev);
	KUNIT_EXPECT_NULL(f->test, dev->driver);
	return ktime_ms_delta(ktime_get(), start);
}

/* The bound on one request: a hold, its own wait, and some slack */
#define UB_REQ_MS (2 * OBMF_DEFAULT_TIMEOUT_MS + 300)

/*
 * The core unbound while a channel is held for a reply the device never
 * sends: the first teardown request refused on it stops the core, as a
 * timeout would, so the next two, made after the stop, fail -ENODEV at
 * once instead of waiting for the hold each
 */
static void obmf_test_core_unbind_held(struct kunit *test)
{
	struct test_ub *u;
	struct obmf_fake *f = ub_setup(test, false, &u);
	struct obmf_channel *ch = chan(f, CH_I2C);
	struct test_log *log = test_log_case(test, f->tp.dev);
	ktime_t t;
	size_t rlen;
	u8 resp[8];

	WRITE_ONCE(f->silent_ch, CH_I2C);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 0x01, NULL, 0, resp, sizeof(resp),
					&rlen, 100),
			-ETIMEDOUT);
	KUNIT_ASSERT_TRUE(test, READ_ONCE(ch->slot.held));
	u->nreq = 3;
	t = ktime_get();
	fake_unbind(f);
	KUNIT_EXPECT_LT(test, ktime_ms_delta(ktime_get(), t),
			OBMF_DEFAULT_TIMEOUT_MS + 500);
	KUNIT_EXPECT_EQ(test, u->ret[0], -EBUSY);
	KUNIT_EXPECT_EQ(test, u->ret[1], -ENODEV);
	KUNIT_EXPECT_EQ(test, u->ret[2], -ENODEV);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "during unbind"), 1);
}

/*
 * A function driver unbound while the device has stopped answering, its
 * teardown making three requests on a channel an earlier timeout holds:
 * none is sent, each fails -EBUSY within its own wait. The core stays
 * live, another channel is answered during and after the unbind; once
 * the late reply came, the next binding's requests are answered.
 */
static void obmf_test_ch_unbind_silent(struct kunit *test)
{
	struct test_ub *u;
	struct obmf_fake *f = ub_setup(test, false, &u);
	struct obmf_channel *ch = chan(f, CH_I2C);
	struct obmf_fdev *fdev = ch->fdev;
	struct test_log *log = test_log_case(test, f->tp.dev);
	long ev = ev_cnt(f->core, OBMF_EV_NO_RESPONSE);
	int sends, i;
	size_t rlen;
	u8 resp[8];

	WRITE_ONCE(f->silent_ch, CH_I2C);
	/* Reported, and the next request waits the hold */
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 0x01, NULL, 0, resp, sizeof(resp),
					&rlen, 100),
			-ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_NO_RESPONSE), ev + 1);
	sends = fake_count(f, FAKE_SEND, CH_I2C, 0);
	u->nreq = 3;
	u->io = true;
	KUNIT_EXPECT_LT(test, ub_unbind(f), 3 * UB_REQ_MS);
	for (i = 0; i < 3; i++) {
		KUNIT_EXPECT_EQ_MSG(test, u->ret[i], -EBUSY, "request %d", i);
		KUNIT_EXPECT_LT_MSG(test, u->ms[i], UB_REQ_MS, "request %d", i);
	}
	KUNIT_EXPECT_EQ(test, u->errno_after, 0);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_I2C, 0), sends);
	KUNIT_EXPECT_EQ(test, u->io_ret, 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_NO_RESPONSE), ev + 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_HELD_REFUSED), 3);
	KUNIT_EXPECT_EQ(test, test_log_wait(test, log, "during unbind", 1, 500),
			0);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);
	KUNIT_EXPECT_EQ(test, obmf_fdev_errno(fdev), 0);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(chan(f, CH_IO), 0x01, NULL, 0, resp,
					sizeof(resp), &rlen, 0),
			0);

	/* The late reply; the next binding's requests are answered */
	WRITE_ONCE(f->silent_ch, 0);
	fake_inject(f, CH_I2C, OBMF_HDR_RQRESP, (u8[]){ 0x01, 0x00 }, 2);
	KUNIT_EXPECT_FALSE(test, ch->slot.held);
	KUNIT_ASSERT_EQ(test, device_attach(&fdev->adev.dev), 1);
	KUNIT_EXPECT_EQ(test, obmf_fdev_errno(fdev), 0);
	KUNIT_EXPECT_EQ(test,
			obmf_request(fdev, 0x01, NULL, 0, resp, sizeof(resp),
				     &rlen, 0),
			0);
}

/*
 * The same with every send timing out: each request fails on its own
 * send's timeout, with no hold, and a device request on the channel still
 * gets its default answer
 */
static void obmf_test_ch_unbind_send_timeout(struct kunit *test)
{
	static const u8 other[] = { 0x01, 0x00 };
	struct test_ub *u;
	struct obmf_fake *f = ub_setup(test, false, &u);
	struct obmf_channel *ch = chan(f, CH_I2C);
	struct test_log *log = test_log_case(test, f->tp.dev);
	long tx_errors = ch_cnt(ch, OBMF_CH_TX_ERRORS);
	int sends = fake_count(f, FAKE_SEND, CH_I2C, 0);
	long answers, dflt;

	fake_push(f, &(struct fake_step){ .send_ret = -ETIMEDOUT });
	fake_push(f, &(struct fake_step){ .send_ret = -ETIMEDOUT });
	u->nreq = 2;
	KUNIT_EXPECT_LT(test, ub_unbind(f), 500);
	KUNIT_EXPECT_EQ(test, u->ret[0], -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, u->errno_after, 0);
	KUNIT_EXPECT_EQ(test, u->ret[1], -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_I2C, 0), sends + 2);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TX_ERRORS), tx_errors + 2);

	answers = ch_cnt(ch, OBMF_CH_TX_ANSWERS);
	dflt = ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS);
	fake_inject(f, CH_I2C, 0, other, sizeof(other));
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS), dflt + 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TX_ANSWERS), answers + 1);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "during unbind"), 0);
}

/*
 * A device that answers one reply late during a function driver's
 * unbind: the teardown request after the timeout waits for that reply,
 * which ends the hold, then goes out and is answered, as at any time
 */
static void obmf_test_ch_unbind_transient(struct kunit *test)
{
	struct test_ub *u;
	struct obmf_fake *f = ub_setup(test, false, &u);
	struct obmf_channel *ch = chan(f, CH_I2C);
	long ev = ev_cnt(f->core, OBMF_EV_NO_RESPONSE);
	long timeouts = ch_cnt(ch, OBMF_CH_TIMEOUTS);
	int sends = fake_count(f, FAKE_SEND, CH_I2C, 0);

	fake_push(f, &(struct fake_step){
			     .how = FAKE_WORK,
			     .delay_ms = OBMF_DEFAULT_TIMEOUT_MS + 300,
			     .channel = -1,
			     .echo = true,
			     .plen = 1,
		     });
	u->nreq = 2;
	KUNIT_EXPECT_LT(test, ub_unbind(f), 2 * UB_REQ_MS);
	KUNIT_EXPECT_EQ(test, u->ret[0], -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, u->errno_after, 0);
	KUNIT_EXPECT_EQ(test, u->ret[1], 0);
	KUNIT_EXPECT_LT(test, u->ms[1], UB_REQ_MS);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_I2C, 0), sends + 2);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_NO_RESPONSE), ev + 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TIMEOUTS), timeouts + 1);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);
}

/*
 * Two device requests the driver kept when it is unbound: the first
 * default answer's send times out, the second answer is still sent, and
 * a request after the unbind goes out and is answered
 */
static void obmf_test_ch_unbind_answer_timeout(struct kunit *test)
{
	static const u8 other[] = { 0x01, 0x00 };
	struct test_ub *u;
	struct obmf_fake *f = ub_setup(test, true, &u);
	struct obmf_channel *ch = chan(f, CH_I2C);
	struct test_log *log = test_log_case(test, f->tp.dev);
	int answers = fake_count(f, FAKE_SEND, CH_I2C, 1);
	long tx = ch_cnt(ch, OBMF_CH_TX_ANSWERS);
	int sends, i;
	size_t rlen;
	u8 resp[8];

	for (i = 0; i < 2; i++)
		fake_inject(f, CH_I2C, 0, other, sizeof(other));
	flush_workqueue(f->core->wq);
	KUNIT_ASSERT_EQ(test, dreq_out(ch), 2);
	WRITE_ONCE(f->answer_once, true);
	WRITE_ONCE(f->answer_ret, -ETIMEDOUT);
	ub_unbind(f);
	WRITE_ONCE(test_keep_dreq, NULL);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_I2C, 1), answers + 2);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TX_ANSWERS), tx + 1);
	KUNIT_EXPECT_EQ(test, dreq_out(ch), 0);
	sends = fake_count(f, FAKE_SEND, CH_I2C, 0);
	/* The buffers a next driver's enable allocates */
	chan(f, CH_I2C);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 0x01, NULL, 0, resp, sizeof(resp),
					&rlen, 0),
			0);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_I2C, 0), sends + 1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "during unbind"), 0);
}

/*
 * A function driver unbound while the device answers: every request is
 * answered and nothing is logged. Once it is unbound, an answer whose
 * send times out changes nothing for the next request.
 */
static void obmf_test_ch_unbind_answered(struct kunit *test)
{
	static const u8 other[] = { 0x01, 0x00 };
	struct test_ub *u;
	struct obmf_fake *f = ub_setup(test, false, &u);
	struct obmf_channel *ch = chan(f, CH_I2C);
	struct test_log *log = test_log_case(test, f->tp.dev);
	size_t rlen;
	u8 resp[8];
	int i;

	u->nreq = 3;
	ub_unbind(f);
	for (i = 0; i < 3; i++)
		KUNIT_EXPECT_EQ(test, u->ret[i], 0);
	KUNIT_EXPECT_EQ(test, u->errno_after, 0);

	WRITE_ONCE(f->answer_once, true);
	WRITE_ONCE(f->answer_ret, -ETIMEDOUT);
	fake_inject(f, CH_I2C, 0, other, sizeof(other));
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->answer_ret), 0);
	/* The buffers a next driver's enable allocates */
	chan(f, CH_I2C);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 0x01, NULL, 0, resp, sizeof(resp),
					&rlen, 0),
			0);
	KUNIT_EXPECT_EQ(test, test_log_wait(test, log, "during unbind", 1, 500),
			0);
}

/*
 * The interface unbound with the driver bound and the device silent: the
 * core stops at the first timeout, with one line, and the next request
 * fails -ENODEV at once
 */
static void obmf_test_ch_unbind_interface(struct kunit *test)
{
	struct test_ub *u;
	struct obmf_fake *f = ub_setup(test, false, &u);
	struct test_log *log = test_log_case(test, f->tp.dev);

	WRITE_ONCE(f->silent_ch, CH_I2C);
	u->nreq = 2;
	fake_unbind(f);
	KUNIT_EXPECT_EQ(test, u->ret[0], -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, u->ret[1], -ENODEV);
	KUNIT_EXPECT_LT(test, u->ms[1], 300);
	KUNIT_EXPECT_EQ(test,
			test_log_wait(test, log, "device stopped", 1, 1000), 1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "during unbind"), 1);
}

/* The other channels that send while one channel's driver is unbound */
static const int ub_busy_chs[] = { CH_GPIO, CH_IPMI, CH_SPI, CH_SERIAL, CH_IO };

/*
 * The device takes no data, and five other channels send in a loop, each
 * send taking its whole timeout: each request of a channel's unbind, on a
 * channel an earlier timeout holds, fails -EBUSY within its own wait,
 * nothing sent, and the other channels go on
 */
static void obmf_test_ch_unbind_busy(struct kunit *test)
{
	struct test_ub *u;
	struct obmf_fake *f = ub_setup(test, false, &u);
	struct obmf_channel *ch = chan(f, CH_I2C);
	int n = ARRAY_SIZE(ub_busy_chs);
	struct test_busy *b;
	size_t rlen;
	u8 resp[8];
	s64 ms;
	int i;

	/* A reply timeout first: the unbind's requests wait on the hold */
	WRITE_ONCE(f->silent_ch, CH_I2C);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 0x01, NULL, 0, resp, sizeof(resp),
					&rlen, 100),
			-ETIMEDOUT);
	WRITE_ONCE(f->send_sleep_ret, -ETIMEDOUT);
	WRITE_ONCE(f->send_sleep_ms, OBMF_MAX_TIMEOUT_MS);
	b = test_busy_start(f, ub_busy_chs, n, 0);
	u->nreq = 3;
	ms = ub_unbind(f);
	KUNIT_EXPECT_LT(test, ms, 3 * UB_REQ_MS);
	for (i = 0; i < 3; i++) {
		KUNIT_EXPECT_EQ_MSG(test, u->ret[i], -EBUSY, "request %d", i);
		KUNIT_EXPECT_LT_MSG(test, u->ms[i], UB_REQ_MS, "request %d", i);
	}
	test_busy_end(f, b, n);
	WRITE_ONCE(f->send_sleep_ms, 0);
	WRITE_ONCE(f->send_sleep_ret, 0);
	for (i = 0; i < n; i++) {
		KUNIT_EXPECT_EQ(test,
				obmf_ch_request(b[i].ch, 0x01, NULL, 0, resp,
						sizeof(resp), &rlen, 0),
				0);
	}
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);
}

/*
 * A driver that answers a device request and then returns -EINPROGRESS:
 * the answer is the only one sent, and the request is not kept
 */
static void obmf_test_answer_then_keep(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct obmf_test_fn *fn = test_fn_publish(f, ch);
	bool kept;
	u8 msg[16];

	fn->answer_keep = true;
	fake_rx(f, msg, gpio_notify(msg, CH_GPIO));
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, atomic_read(&fn->calls), 1);
	KUNIT_EXPECT_EQ(test, fn->answer_ret, 0);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 1), 1);
	KUNIT_EXPECT_EQ(test, answers_with(f, CH_GPIO, OBMF_STATUS_SUCCESS), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS), 0);
	KUNIT_EXPECT_EQ(test, dreq_out(ch), 0);
	scoped_guard(spinlock_irqsave, &ch->dreq_lock)
		kept = !list_empty(&ch->kept);
	KUNIT_EXPECT_FALSE(test, kept);
}

/*
 * Table 22: a serial device request is a command byte and a length, then
 * at least that many bytes. A shorter one is malformed and answered
 * invalid; one with its bytes, or more, is delivered (here: no driver, so
 * the default answer). An answer of the channel's answer limit, echo
 * byte included, is sent; one byte more is refused -EMSGSIZE.
 */
static void obmf_test_dreq_len_bounds(struct kunit *test)
{
	static const u8 none[] = { 0x00, 0x02 };
	static const u8 short_by_one[] = { 0x00, 0x02, 0x00, 'o' };
	static const u8 exact[] = { 0x00, 0x01, 0x00, 'o' };
	static const u8 empty[] = { 0x00, 0x00, 0x00 };
	static const u8 more[] = { 0x00, 0x01, 0x00, 'o', 'k' };
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_SERIAL);
	struct obmf_channel *gpio = chan(f, CH_GPIO);
	struct obmf_test_fn *fn;
	long malformed, dreqs;
	size_t lim = gpio->info.max_answer;
	u8 msg[16], *body;

	KUNIT_ASSERT_NULL(test, ch->fdev->adev.dev.driver);
	malformed = if_cnt(f->core, OBMF_IF_RX_MALFORMED);
	dreqs = ch_cnt(ch, OBMF_CH_RX_DEVICE_REQUESTS);
	fake_inject(f, CH_SERIAL, 0, none, sizeof(none));
	fake_inject(f, CH_SERIAL, 0, short_by_one, sizeof(short_by_one));
	fake_inject(f, CH_SERIAL, 0, exact, sizeof(exact));
	fake_inject(f, CH_SERIAL, 0, empty, sizeof(empty));
	fake_inject(f, CH_SERIAL, 0, more, sizeof(more));
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_DEVICE_REQUESTS),
			dreqs + 5);
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_RX_MALFORMED),
			malformed + 2);
	KUNIT_EXPECT_EQ(test, answers_with(f, CH_SERIAL, OBMF_STATUS_INVALID),
			2);
	KUNIT_EXPECT_EQ(test, answers_with(f, CH_SERIAL, OBMF_STATUS_SUCCESS),
			3);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS), 5);

	/* the GPIO type echoes the command byte */
	body = kunit_kzalloc(test, lim, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, body);
	fn = test_fn_publish(f, gpio);
	fn->keep = true;
	fake_rx(f, msg, gpio_notify(msg, CH_GPIO));
	flush_workqueue(f->core->wq);
	KUNIT_ASSERT_NOT_NULL(test, fn->kept);
	KUNIT_EXPECT_EQ(test,
			obmf_respond(&fn->fdev, fn->kept, OBMF_STATUS_SUCCESS,
				     body, lim),
			-EMSGSIZE);
	fn->kept = NULL;
	fake_rx(f, msg, gpio_notify(msg, CH_GPIO));
	flush_workqueue(f->core->wq);
	KUNIT_ASSERT_NOT_NULL(test, fn->kept);
	KUNIT_EXPECT_EQ(test,
			obmf_respond(&fn->fdev, fn->kept, OBMF_STATUS_SUCCESS,
				     body, lim - 1),
			0);
	KUNIT_EXPECT_EQ(test, last_answer(f, CH_GPIO)->len, OBMF_HDR_LEN + lim);
}

/*
 * Device requests due an answer while the delivery is held take the reserve,
 * then the queue, then are owed; each is answered once, the owed one with
 * the default answer
 */
static void obmf_test_dreq_flood(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct obmf_test_fn *fn = test_fn_publish(f, ch);
	int n = OBMF_DREQ_RESERVE + OBMF_DREQ_QUEUE_MAX + 1, i;
	unsigned int queued, owed;
	u8 msg[16];

	fn->hold = true;
	for (i = 0; i < n; i++)
		fake_rx(f, msg, gpio_notify(msg, CH_GPIO));
	KUNIT_ASSERT_TRUE(test, test_wait(&fn->entered));
	scoped_guard(spinlock_irqsave, &ch->dreq_lock) {
		queued = ch->queued;
		owed = ch->owed;
	}
	KUNIT_EXPECT_EQ(test, dreq_out(ch), n - 1);
	KUNIT_EXPECT_EQ(test, queued, OBMF_DREQ_QUEUE_MAX);
	KUNIT_EXPECT_EQ(test, owed, 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_DROPPED), 1);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 1), 0);

	fn->hold = false;
	complete(&fn->release);
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, atomic_read(&fn->calls), n - 1);
	KUNIT_EXPECT_EQ(test, fn->answer_ret, 0);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 1), n);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TX_ANSWERS), n);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS), 1);
	KUNIT_EXPECT_EQ(test, dreq_out(ch), 0);
	KUNIT_EXPECT_EQ(test, ch->owed, 0);
}

/*
 * dreq_max_depth is the most device request records in use at
 * once: one for requests answered in turn, all but the one dropped in a
 * flood, and no fewer once they are answered
 */
static void obmf_test_dreq_max_depth(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct obmf_test_fn *fn = test_fn_publish(f, ch);
	int n = OBMF_DREQ_RESERVE + OBMF_DREQ_QUEUE_MAX + 1, i;
	u8 msg[16];

	for (i = 0; i < 3; i++) {
		fake_rx(f, msg, gpio_notify(msg, CH_GPIO));
		flush_workqueue(f->core->wq);
	}
	KUNIT_EXPECT_EQ(test, atomic_read(&fn->calls), 3);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DREQ_MAX_DEPTH), 1);

	fn->hold = true;
	for (i = 0; i < n; i++)
		fake_rx(f, msg, gpio_notify(msg, CH_GPIO));
	KUNIT_ASSERT_TRUE(test, test_wait(&fn->entered));
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DREQ_MAX_DEPTH), n - 1);

	fn->hold = false;
	complete(&fn->release);
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, dreq_out(ch), 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_DROPPED), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DREQ_MAX_DEPTH), n - 1);
}

/*
 * GPIO datagrams, due no answer, take the queue, then the reserve, then are
 * dropped; none is answered
 */
static void obmf_test_dreq_datagrams(struct kunit *test)
{
	static const u8 dgram[] = { FAKE_GPIO_DATAGRAM, 0x01 };
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct obmf_test_fn *fn = test_fn_publish(f, ch);
	int n = OBMF_DREQ_RESERVE + OBMF_DREQ_QUEUE_MAX + 1, i;
	unsigned int queued, owed;

	fn->hold = true;
	for (i = 0; i < n; i++) {
		/* The reserve is kept for requests due an answer */
		if (i == OBMF_DREQ_QUEUE_MAX) {
			scoped_guard(spinlock_irqsave, &ch->dreq_lock)
				queued = ch->queued;
			KUNIT_EXPECT_EQ(test, queued, OBMF_DREQ_QUEUE_MAX);
		}
		fake_inject(f, CH_GPIO, 0, dgram, sizeof(dgram));
	}
	KUNIT_ASSERT_TRUE(test, test_wait(&fn->entered));
	scoped_guard(spinlock_irqsave, &ch->dreq_lock) {
		queued = ch->queued;
		owed = ch->owed;
	}
	KUNIT_EXPECT_EQ(test, dreq_out(ch), n - 1);
	KUNIT_EXPECT_EQ(test, queued, OBMF_DREQ_QUEUE_MAX);
	KUNIT_EXPECT_EQ(test, owed, 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_DROPPED), 1);

	fn->hold = false;
	complete(&fn->release);
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, atomic_read(&fn->calls), n - 1);
	KUNIT_EXPECT_EQ(test, fn->cmd, FAKE_GPIO_DATAGRAM);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 1), 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS), 0);
	KUNIT_EXPECT_EQ(test, dreq_out(ch), 0);
}

/*
 * The default answers with no driver bound, or one that published no
 * operations (I2C, when i2c-obmf is built in): a serial write is refused
 * with nothing taken, a GPIO interrupt acknowledged, a Set Values from a
 * GPIO Producer answered invalid, anything else answered busy
 */
static void obmf_test_default_answers(struct kunit *test)
{
	static const u8 write[] = { 0x00, 0x02, 0x00, 'o', 'k' };
	static const u8 notify[] = { FAKE_GPIO_INTERRUPT_NOTIFY, 0x01 };
	static const u8 other[] = { 0x01, 0x00 };
	struct obmf_fake *f = core_setup(test, 0);
	struct fake_rec *r;

	fake_inject(f, CH_SERIAL, 0, write, sizeof(write));
	fake_inject(f, CH_GPIO, 0, notify, sizeof(notify));
	fake_inject(f, CH_I2C, 0, other, sizeof(other));
	fake_inject(f, CH_TPM, 0, other, sizeof(other));
	flush_workqueue(f->core->wq);

	r = last_answer(f, CH_SERIAL);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_EQ(test, r->len, OBMF_HDR_LEN + 3);
	KUNIT_EXPECT_EQ(test, r->msg[4], FAKE_SERIAL_NACK);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(r->msg + 5), 0);
	r = last_answer(f, CH_GPIO);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_EQ(test, r->len, OBMF_HDR_LEN + 1);
	KUNIT_EXPECT_EQ(test, r->msg[4], FAKE_GPIO_INTERRUPT_NOTIFY);
	r = last_answer(f, CH_I2C);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_BUSY);
	KUNIT_EXPECT_EQ(test, r->len, OBMF_HDR_LEN + 1);
	KUNIT_EXPECT_EQ(test, r->msg[4], 0x01);
	r = last_answer(f, CH_TPM);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_BUSY);
	KUNIT_EXPECT_EQ(test, r->len, OBMF_HDR_LEN);

	fake_inject(f, CH_GPIO, 0, other, sizeof(other));
	flush_workqueue(f->core->wq);
	r = last_answer(f, CH_GPIO);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_INVALID);
	KUNIT_EXPECT_EQ(test, r->msg[4], 0x01);

	KUNIT_EXPECT_EQ(test,
			ch_cnt(chan(f, CH_SERIAL), OBMF_CH_DEFAULT_ANSWERS), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, CH_GPIO), OBMF_CH_DEFAULT_ANSWERS),
			2);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, CH_I2C), OBMF_CH_DEFAULT_ANSWERS),
			1);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, CH_TPM), OBMF_CH_DEFAULT_ANSWERS),
			1);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_SERIAL, 1), 1);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_TPM, 1), 1);
}

/*
 * A core for the channels @c, created but not bound, so that device
 * requests reach it before discovery; early_bind() binds it
 */
static struct obmf_fake *early_setup(struct kunit *test,
				     const struct test_chan *c, int n)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);

	fake_layout(f, c, n);
	f->core = obmf_core_create(&f->tp);
	KUNIT_ASSERT_NOT_NULL(test, f->core);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, fake_unbind_action, f),
			0);
	return f;
}

/* The bind of an early_setup() core: discovery's errno or 0 */
static int early_bind(struct obmf_fake *f)
{
	int ret = obmf_core_bind(f->core);

	if (ret)
		return ret;
	flush_work(&f->core->bind_work);
	return f->core->bind_err;
}

/*
 * Device requests that come before the channel table are kept, counted
 * in rx_early, and once the table is published get the answers of a
 * channel with no driver, one each: a serial write refused with nothing
 * taken, a GPIO interrupt acknowledged, busy on IPMI and I2C, invalid from
 * a memory device Producer. One for a channel the table does not list is
 * dropped, counted in rx_no_channel.
 */
static void obmf_test_early_answers(struct kunit *test)
{
	static const u8 write[] = { 0x00, 0x02, 0x00, 'o', 'k' };
	static const u8 notify[] = { FAKE_GPIO_INTERRUPT_NOTIFY, 0x01 };
	static const u8 other[] = { 0x01, 0x00 };
	static const int nrs[] = { CH_SERIAL, CH_GPIO, CH_IPMI, CH_I2C,
				   CH_MEMDEV };
	struct obmf_fake *f =
		early_setup(test, core_chans, ARRAY_SIZE(core_chans));
	struct obmf_core *core = f->core;
	struct obmf_channel *ch;
	struct fake_rec *r;
	int i;

	fake_inject(f, CH_SERIAL, 0, write, sizeof(write));
	fake_inject(f, CH_GPIO, 0, notify, sizeof(notify));
	fake_inject(f, CH_IPMI, 0, other, sizeof(other));
	fake_inject(f, CH_I2C, 0, other, sizeof(other));
	fake_inject(f, CH_MEMDEV, 0, other, sizeof(other));
	fake_inject(f, 200, 0, other, sizeof(other));
	KUNIT_EXPECT_EQ(test, if_cnt(core, OBMF_IF_RX_EARLY), 6);
	KUNIT_EXPECT_EQ(test, if_cnt(core, OBMF_IF_RX_NO_CHANNEL), 0);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, -1, 1), 0);

	KUNIT_ASSERT_EQ(test, early_bind(f), 0);
	flush_workqueue(core->wq);
	for (i = 0; i < ARRAY_SIZE(nrs); i++) {
		ch = core->chans[nrs[i]];
		KUNIT_ASSERT_NOT_NULL(test, ch);
		KUNIT_EXPECT_EQ_MSG(test, fake_count(f, FAKE_SEND, nrs[i], 1),
				    1, "channel %d", nrs[i]);
		KUNIT_EXPECT_EQ_MSG(test,
				    ch_cnt(ch, OBMF_CH_RX_DEVICE_REQUESTS), 1,
				    "channel %d", nrs[i]);
		KUNIT_EXPECT_EQ_MSG(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS),
				    1, "channel %d", nrs[i]);
	}
	r = last_answer(f, CH_SERIAL);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_EQ(test, r->len, OBMF_HDR_LEN + 3);
	KUNIT_EXPECT_EQ(test, r->msg[4], FAKE_SERIAL_NACK);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(r->msg + 5), 0);
	r = last_answer(f, CH_GPIO);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_EQ(test, r->len, OBMF_HDR_LEN + 1);
	KUNIT_EXPECT_EQ(test, r->msg[4], FAKE_GPIO_INTERRUPT_NOTIFY);
	r = last_answer(f, CH_IPMI);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_BUSY);
	KUNIT_EXPECT_EQ(test, r->len, OBMF_HDR_LEN + 1);
	KUNIT_EXPECT_EQ(test, r->msg[4], 0x01);
	r = last_answer(f, CH_I2C);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_BUSY);
	KUNIT_EXPECT_EQ(test, r->msg[4], 0x01);
	r = last_answer(f, CH_MEMDEV);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_INVALID);
	KUNIT_EXPECT_EQ(test, r->len, OBMF_HDR_LEN);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 200, -1), 0);
	KUNIT_EXPECT_EQ(test, if_cnt(core, OBMF_IF_RX_NO_CHANNEL), 1);
	KUNIT_EXPECT_EQ(test, if_cnt(core, OBMF_IF_RX_EARLY), 6);
}

/*
 * One device request per channel is kept before the channel table: a
 * second one is dropped, counted in rx_no_channel, unless the kept one
 * may need no answer (a GPIO datagram's command, or no payload), which
 * then gives way. A request with no payload gets the invalid answer where
 * its type answers every request.
 */
static void obmf_test_early_one_per_channel(struct kunit *test)
{
	static const u8 write[] = { 0x00, 0x02, 0x00, 'o', 'k' };
	static const u8 again[] = { 0x00, 0x02, 0x00, 'n', 'o' };
	static const u8 notify[] = { FAKE_GPIO_INTERRUPT_NOTIFY, 0x01 };
	static const u8 dgram[] = { FAKE_GPIO_DATAGRAM, 0x01 };
	static const u8 other[] = { 0x01, 0x00 };
	struct obmf_fake *f =
		early_setup(test, core_chans, ARRAY_SIZE(core_chans));
	struct obmf_core *core = f->core;
	struct fake_rec *r;

	fake_inject(f, CH_GPIO, 0, dgram, sizeof(dgram));
	fake_inject(f, CH_GPIO, 0, notify, sizeof(notify));
	fake_inject(f, CH_GPIO, 0, dgram, sizeof(dgram));
	fake_inject(f, CH_SERIAL, 0, write, sizeof(write));
	fake_inject(f, CH_SERIAL, 0, again, sizeof(again));
	fake_inject(f, CH_IPMI, 0, NULL, 0);
	fake_inject(f, CH_TPM, 0, NULL, 0);
	fake_inject(f, CH_TPM, 0, other, sizeof(other));
	KUNIT_EXPECT_EQ(test, if_cnt(core, OBMF_IF_RX_EARLY), 8);
	KUNIT_EXPECT_EQ(test, if_cnt(core, OBMF_IF_RX_NO_CHANNEL), 4);

	KUNIT_ASSERT_EQ(test, early_bind(f), 0);
	flush_workqueue(core->wq);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 1), 1);
	r = last_answer(f, CH_GPIO);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_EQ(test, r->msg[4], FAKE_GPIO_INTERRUPT_NOTIFY);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_SERIAL, 1), 1);
	r = last_answer(f, CH_SERIAL);
	KUNIT_EXPECT_EQ(test, r->msg[4], FAKE_SERIAL_NACK);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(r->msg + 5), 0);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_IPMI, 1), 1);
	r = last_answer(f, CH_IPMI);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_INVALID);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_TPM, 1), 1);
	r = last_answer(f, CH_TPM);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_BUSY);
	KUNIT_EXPECT_EQ(test, if_cnt(core, OBMF_IF_RX_MALFORMED), 1);
	KUNIT_EXPECT_EQ(test, if_cnt(core, OBMF_IF_RX_NO_CHANNEL), 4);
}

/*
 * A GPIO datagram before the channel table gets no answer once it is
 * published: counted as a request no driver took
 */
static void obmf_test_early_datagram(struct kunit *test)
{
	static const u8 dgram[] = { FAKE_GPIO_DATAGRAM, 0x01 };
	struct obmf_fake *f =
		early_setup(test, core_chans, ARRAY_SIZE(core_chans));
	struct obmf_channel *ch;

	fake_inject(f, CH_GPIO, 0, dgram, sizeof(dgram));
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_RX_EARLY), 1);
	KUNIT_ASSERT_EQ(test, early_bind(f), 0);
	flush_workqueue(f->core->wq);
	ch = f->core->chans[CH_GPIO];
	KUNIT_ASSERT_NOT_NULL(test, ch);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 1), 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_DEVICE_REQUESTS), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_DROPPED), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS), 0);
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_RX_NO_CHANNEL), 0);
}

/*
 * A device request kept before the channel table gets no answer when the
 * table never comes: the driver unbound before discovery, or discovery
 * failed, which says so once, and the driver unbound after
 */
static void obmf_test_early_unbind(struct kunit *test)
{
	static const u8 write[] = { 0x00, 0x02, 0x00, 'o', 'k' };
	struct obmf_fake *f;
	long n;
	int how;

	for (how = 0; how < 2; how++) {
		f = early_setup(test, core_chans, ARRAY_SIZE(core_chans));
		fake_inject(f, CH_SERIAL, 0, write, sizeof(write));
		KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_RX_EARLY), 1);
		if (how) {
			f->read_ret = -ENODEV;
			KUNIT_EXPECT_EQ(test, early_bind(f), -ENODEV);
			KUNIT_EXPECT_EQ(test, obmf_core_state(f->core),
					OBMF_FAILED);
			flush_workqueue(f->core->wq);
			n = ev_cnt(f->core, OBMF_EV_EARLY_UNANSWERED);
			KUNIT_EXPECT_EQ(test, n, 1);
		}
		fake_unbind(f);
		KUNIT_EXPECT_EQ_MSG(test,
				    fake_count(f, FAKE_SEND, CH_SERIAL, -1), 0,
				    "how %d", how);
	}
}

/*
 * A device request kept before the channel table stays kept across a
 * suspend that ends discovery, and is answered once the discovery that
 * the resume runs publishes the table
 */
static void obmf_test_early_resume(struct kunit *test)
{
	static const u8 write[] = { 0x00, 0x02, 0x00, 'o', 'k' };
	struct obmf_fake *f =
		early_setup(test, core_chans, ARRAY_SIZE(core_chans));
	struct fake_rec *r;

	fake_inject(f, CH_SERIAL, 0, write, sizeof(write));
	KUNIT_ASSERT_EQ(test, obmf_core_bind(f->core), 0);
	KUNIT_EXPECT_EQ(test, obmf_core_quiesce(f->core), 0);
	KUNIT_EXPECT_NE(test, f->core->bind_err, 0);
	KUNIT_ASSERT_FALSE(test, f->core->table);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_SERIAL, -1), 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_EARLY_UNANSWERED), 0);

	KUNIT_ASSERT_EQ(test, obmf_core_resume(f->core), 0);
	flush_work(&f->core->bind_work);
	KUNIT_ASSERT_EQ(test, f->core->bind_err, 0);
	flush_workqueue(f->core->wq);
	KUNIT_ASSERT_EQ(test, fake_count(f, FAKE_SEND, CH_SERIAL, 1), 1);
	r = last_answer(f, CH_SERIAL);
	KUNIT_EXPECT_EQ(test, r->msg[4], FAKE_SERIAL_NACK);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(r->msg + 5), 0);
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_RX_EARLY), 1);
}

/* The case at the publish edge, its core and what its hooks do */
struct early_edge {
	struct obmf_fake *f;
	struct completion at_publish;
	struct completion go;
	bool hold;
	int early_calls;
};

static struct early_edge *early_edge_x;

static void early_edge_publish(struct obmf_core *core, bool published)
{
	static const u8 write[] = { 0x00, 0x02, 0x00, 'o', 'k' };
	static const u8 notify[] = { FAKE_GPIO_INTERRUPT_NOTIFY, 0x01 };
	struct early_edge *x = READ_ONCE(early_edge_x);

	if (!x || core->tp != &x->f->tp)
		return;
	if (!published && x->hold) {
		complete(&x->at_publish);
		wait_for_completion_timeout(&x->go,
					    msecs_to_jiffies(FAKE_WAIT_MS));
	} else if (published && !x->hold) {
		fake_inject(x->f, CH_SERIAL, 0, write, sizeof(write));
		fake_inject(x->f, CH_GPIO, 0, notify, sizeof(notify));
	}
}

/*
 * Lets the held bind work publish and sweep, and waits for its end; only
 * in the case that holds it, on the case's thread: in the other case a
 * request that found no table would come from the bind work itself,
 * which cannot wait for its own end
 */
static void early_edge_early(struct obmf_core *core)
{
	struct early_edge *x = READ_ONCE(early_edge_x);

	if (!x || core->tp != &x->f->tp || !x->hold || x->early_calls++)
		return;
	complete(&x->go);
	flush_work(&core->bind_work);
}

static void early_edge_off(void *data)
{
	WRITE_ONCE(obmf_core_kunit_publish_hook, NULL);
	WRITE_ONCE(obmf_core_kunit_early_hook, NULL);
	WRITE_ONCE(early_edge_x, NULL);
}

static struct early_edge *early_edge_start(struct kunit *test,
					   struct obmf_fake *f, bool hold)
{
	struct early_edge *x = kunit_kzalloc(test, sizeof(*x), GFP_KERNEL);
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, x);
	x->f = f;
	x->hold = hold;
	init_completion(&x->at_publish);
	init_completion(&x->go);
	ret = kunit_add_action_or_reset(test, early_edge_off, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	WRITE_ONCE(early_edge_x, x);
	WRITE_ONCE(obmf_core_kunit_publish_hook, early_edge_publish);
	WRITE_ONCE(obmf_core_kunit_early_hook, early_edge_early);
	return x;
}

/*
 * Device requests that come between the publish of the channel table and
 * the answer of the requests kept before it take the normal path: each
 * gets one answer, the default one, and none is kept
 */
static void obmf_test_early_publish_edge(struct kunit *test)
{
	struct obmf_fake *f =
		early_setup(test, core_chans, ARRAY_SIZE(core_chans));
	struct obmf_core *core = f->core;
	struct obmf_channel *ch;
	struct fake_rec *r;

	early_edge_start(test, f, false);
	KUNIT_ASSERT_EQ(test, early_bind(f), 0);
	early_edge_off(NULL);
	flush_workqueue(core->wq);
	KUNIT_EXPECT_EQ(test, if_cnt(core, OBMF_IF_RX_EARLY), 0);
	KUNIT_ASSERT_EQ(test, fake_count(f, FAKE_SEND, CH_SERIAL, 1), 1);
	r = last_answer(f, CH_SERIAL);
	KUNIT_EXPECT_EQ(test, r->msg[4], FAKE_SERIAL_NACK);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(r->msg + 5), 0);
	KUNIT_ASSERT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 1), 1);
	r = last_answer(f, CH_GPIO);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_EQ(test, r->msg[4], FAKE_GPIO_INTERRUPT_NOTIFY);
	ch = core->chans[CH_SERIAL];
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_DEVICE_REQUESTS), 1);
}

/*
 * A device request whose lookup found no channel table, and that is kept
 * only after the table was published and the kept requests answered,
 * finds the table at its keep and takes the normal path: one answer, none
 * kept
 */
static void obmf_test_early_lookup_race(struct kunit *test)
{
	static const u8 write[] = { 0x00, 0x02, 0x00, 'o', 'k' };
	struct obmf_fake *f =
		early_setup(test, core_chans, ARRAY_SIZE(core_chans));
	struct obmf_core *core = f->core;
	struct early_edge *x;
	struct fake_rec *r;
	unsigned long t;

	x = early_edge_start(test, f, true);
	KUNIT_ASSERT_EQ(test, obmf_core_bind(core), 0);
	t = msecs_to_jiffies(FAKE_WAIT_MS);
	KUNIT_ASSERT_TRUE(test, wait_for_completion_timeout(&x->at_publish, t));
	KUNIT_ASSERT_FALSE(test, READ_ONCE(core->table));
	fake_inject(f, CH_SERIAL, 0, write, sizeof(write));
	early_edge_off(NULL);
	KUNIT_EXPECT_EQ(test, x->early_calls, 1);
	KUNIT_ASSERT_EQ(test, core->bind_err, 0);
	flush_workqueue(core->wq);
	KUNIT_EXPECT_EQ(test, if_cnt(core, OBMF_IF_RX_EARLY), 0);
	KUNIT_ASSERT_EQ(test, fake_count(f, FAKE_SEND, CH_SERIAL, 1), 1);
	r = last_answer(f, CH_SERIAL);
	KUNIT_EXPECT_EQ(test, r->msg[4], FAKE_SERIAL_NACK);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(r->msg + 5), 0);
}

/*
 * A serial write too short for Table 22 that comes before the channel
 * table is not decoded when kept: it gets the default answer, the NACK of
 * nothing taken, and only the same write sent again after the publish
 * gets the invalid answer of the normal path
 */
static void obmf_test_early_malformed(struct kunit *test)
{
	static const u8 shrt[] = { 0x00, 0x02 };
	struct obmf_fake *f =
		early_setup(test, core_chans, ARRAY_SIZE(core_chans));
	struct obmf_core *core = f->core;
	struct fake_rec *r;

	fake_inject(f, CH_SERIAL, 0, shrt, sizeof(shrt));
	KUNIT_ASSERT_EQ(test, early_bind(f), 0);
	flush_workqueue(core->wq);
	KUNIT_ASSERT_EQ(test, fake_count(f, FAKE_SEND, CH_SERIAL, 1), 1);
	r = last_answer(f, CH_SERIAL);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_EQ(test, r->msg[4], FAKE_SERIAL_NACK);
	KUNIT_EXPECT_EQ(test, if_cnt(core, OBMF_IF_RX_MALFORMED), 0);

	fake_inject(f, CH_SERIAL, 0, shrt, sizeof(shrt));
	flush_workqueue(core->wq);
	KUNIT_ASSERT_EQ(test, fake_count(f, FAKE_SEND, CH_SERIAL, 1), 2);
	r = last_answer(f, CH_SERIAL);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_INVALID);
	KUNIT_EXPECT_EQ(test, if_cnt(core, OBMF_IF_RX_MALFORMED), 1);
}

/*
 * The answer to a request kept before the channel table goes out once
 * across an attached unbind right after the bind (by the channel's work,
 * or by the unbind's answers to what is queued), and once across a
 * suspend and resume right after the bind; which path sends it is not
 * controlled
 */
static void obmf_test_early_owed_edges(struct kunit *test)
{
	static const u8 write[] = { 0x00, 0x02, 0x00, 'o', 'k' };
	struct obmf_fake *f;
	int n;

	f = early_setup(test, core_chans, ARRAY_SIZE(core_chans));
	fake_inject(f, CH_SERIAL, 0, write, sizeof(write));
	KUNIT_ASSERT_EQ(test, early_bind(f), 0);
	fake_unbind(f);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_SERIAL, 1), 1);

	f = early_setup(test, core_chans, ARRAY_SIZE(core_chans));
	fake_inject(f, CH_SERIAL, 0, write, sizeof(write));
	KUNIT_ASSERT_EQ(test, early_bind(f), 0);
	KUNIT_EXPECT_EQ(test, obmf_core_quiesce(f->core), 0);
	n = fake_count(f, FAKE_SEND, CH_SERIAL, 1);
	KUNIT_EXPECT_LE(test, n, 1);
	KUNIT_ASSERT_EQ(test, obmf_core_resume(f->core), 0);
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_SERIAL, 1), 1);
}

/*
 * An unbind that ends discovery, with a device request kept, answers it
 * no more and says nothing: the bind work ends without the failed state,
 * which alone reports the requests left unanswered (the unbind is the
 * user's own action)
 */
static void obmf_test_early_unbind_quiet(struct kunit *test)
{
	static const u8 write[] = { 0x00, 0x02, 0x00, 'o', 'k' };
	struct obmf_fake *f =
		early_setup(test, core_chans, ARRAY_SIZE(core_chans));
	struct test_log *log = test_log_case(test, f->tp.dev);
	int n;

	/* the first read gets the timeout status: discovery waits again */
	f->status_read = 1;
	fake_inject(f, CH_SERIAL, 0, write, sizeof(write));
	KUNIT_ASSERT_EQ(test, obmf_core_bind(f->core), 0);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, 1));
	KUNIT_ASSERT_FALSE(test, READ_ONCE(f->core->table));
	fake_unbind(f);
	n = test_log_lines(test, log, "device requests not answered");
	KUNIT_EXPECT_EQ(test, n, 0);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_SERIAL, -1), 0);
}

/*
 * A kept channel is on from discovery, so the device may send before a
 * driver publishes its ops: the request gets the default answer whatever
 * the channel's role
 */
static void obmf_test_default_answer_roles(struct kunit *test)
{
	static const struct test_chan c[] = {
		{ OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER, "gpio-0", 516 },
		{ OBMF_TYPE_GPIO, OBMF_ROLE_CONSUMER, "gpio-1", 516 },
		{ OBMF_TYPE_GPIO, OBMF_ROLE_SYMMETRIC, "gpio-2", 516 },
	};
	static const u8 notify[] = { FAKE_GPIO_INTERRUPT_NOTIFY, 0x01 };
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct fake_rec *r;
	int i;

	fake_layout(f, c, ARRAY_SIZE(c));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	for (i = 1; i <= ARRAY_SIZE(c); i++)
		fake_inject(f, i, 0, notify, sizeof(notify));
	flush_workqueue(f->core->wq);
	for (i = 1; i <= ARRAY_SIZE(c); i++) {
		KUNIT_EXPECT_NULL(test, chan(f, i)->ops);
		r = last_answer(f, i);
		KUNIT_EXPECT_EQ(test, r->msg[4], FAKE_GPIO_INTERRUPT_NOTIFY);
		KUNIT_EXPECT_EQ_MSG(test,
				    ch_cnt(chan(f, i), OBMF_CH_DEFAULT_ANSWERS),
				    1, "channel %d", i);
	}
}

/* Memory device channels: role 0, role 1 (the host produces it), role 2 */
static const struct test_chan memdev_chans[] = {
	{ OBMF_TYPE_MEMDEV, OBMF_ROLE_PRODUCER, "md-0", 516 },
	{ OBMF_TYPE_MEMDEV, OBMF_ROLE_CONSUMER, "md-1", 516 },
	{ OBMF_TYPE_MEMDEV, OBMF_ROLE_SYMMETRIC, "md-2", 516 },
};

/* A memory device Read (OBMF-ICP 1.0.0, 5.12.1, Table 61) */
static size_t memdev_read_req(u8 *p, u8 cmd, u32 addr, u16 size)
{
	p[0] = cmd;
	put_unaligned_le32(addr, p + 1);
	put_unaligned_le16(size, p + 5);
	return 7;
}

/*
 * A memory device request shorter than Command, Address and Data Size
 * (Table 61) cannot be decoded: it is answered invalid with no payload,
 * as the producer answers every request (Table 59), counted as malformed
 * and as a default answer. One byte longer it is queued.
 */
static void obmf_test_memdev_short_invalid(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct obmf_channel *ch;
	struct fake_rec *r;
	u8 req[8];

	fake_layout(f, memdev_chans, ARRAY_SIZE(memdev_chans));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	ch = chan(f, 2);
	memdev_read_req(req, OBMF_MEMDEV_READ, 0, 4);
	fake_inject(f, 2, 0, req, 6);
	flush_workqueue(f->core->wq);
	r = last_answer(f, 2);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_INVALID);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(r->msg + 2), 0);
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_RX_MALFORMED), 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_BAD_DREQ), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TX_ANSWERS), 1);

	fake_inject(f, 2, 0, req, 7);
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_RX_MALFORMED), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS), 2);
	r = last_answer(f, 2);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_BUSY);
}

/*
 * A memory device read with no driver bound gets the default answer with
 * no payload: busy (Table 4: "Channel not ready / busy") on a channel the
 * device consumes or shares, invalid on one it produces, whose Producer
 * never requests (Table 59)
 */
static void obmf_test_memdev_unbound_busy(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct fake_rec *r;
	u8 req[7];
	int i;

	fake_layout(f, memdev_chans, ARRAY_SIZE(memdev_chans));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	memdev_read_req(req, OBMF_MEMDEV_READ, 0x10, 16);
	for (i = 1; i <= ARRAY_SIZE(memdev_chans); i++)
		fake_inject(f, i, 0, req, sizeof(req));
	flush_workqueue(f->core->wq);
	for (i = 1; i <= ARRAY_SIZE(memdev_chans); i++) {
		r = last_answer(f, i);
		KUNIT_EXPECT_EQ_MSG(test, r->msg[1],
				    OBMF_HDR_RQRESP |
					    (i == 1 ? OBMF_STATUS_INVALID :
						      OBMF_STATUS_BUSY),
				    "channel %d", i);
		KUNIT_EXPECT_EQ_MSG(test, get_unaligned_le16(r->msg + 2), 0,
				    "channel %d", i);
		KUNIT_EXPECT_EQ_MSG(test,
				    ch_cnt(chan(f, i), OBMF_CH_DEFAULT_ANSWERS),
				    1, "channel %d", i);
	}
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_RX_MALFORMED), 0);
}

/*
 * Every GPIO command with no driver to take it, on each role. Table 16:
 * a Producer requests interrupts only, so its commands 0 to 3 are
 * invalid; from a Consumer or a symmetric device they are busy. Table 18:
 * 6 to 0xff are reserved, invalid on every role. An interrupt is
 * acknowledged; a datagram gets no answer.
 */
static void obmf_test_default_answer_gpio(struct kunit *test)
{
	static const struct test_chan c[] = {
		{ OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER, "gpio-0", 516 },
		{ OBMF_TYPE_GPIO, OBMF_ROLE_CONSUMER, "gpio-1", 516 },
		{ OBMF_TYPE_GPIO, OBMF_ROLE_SYMMETRIC, "gpio-2", 516 },
	};
	static const struct {
		u8 cmd;
		u8 status[3];
	} want[] = {
		{ 0x00,
		  { OBMF_STATUS_INVALID, OBMF_STATUS_BUSY, OBMF_STATUS_BUSY } },
		{ 0x01,
		  { OBMF_STATUS_INVALID, OBMF_STATUS_BUSY, OBMF_STATUS_BUSY } },
		{ 0x02,
		  { OBMF_STATUS_INVALID, OBMF_STATUS_BUSY, OBMF_STATUS_BUSY } },
		{ 0x03,
		  { OBMF_STATUS_INVALID, OBMF_STATUS_BUSY, OBMF_STATUS_BUSY } },
		{ FAKE_GPIO_INTERRUPT_NOTIFY,
		  { OBMF_STATUS_SUCCESS, OBMF_STATUS_SUCCESS,
		    OBMF_STATUS_SUCCESS } },
		{ 0x06,
		  { OBMF_STATUS_INVALID, OBMF_STATUS_INVALID,
		    OBMF_STATUS_INVALID } },
		{ 0xff,
		  { OBMF_STATUS_INVALID, OBMF_STATUS_INVALID,
		    OBMF_STATUS_INVALID } },
	};
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	u8 req[2] = { 0, 0x01 };
	struct fake_rec *r;
	int i, k;

	fake_layout(f, c, ARRAY_SIZE(c));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	for (i = 0; i < ARRAY_SIZE(want); i++) {
		req[0] = want[i].cmd;
		for (k = 0; k < ARRAY_SIZE(c); k++) {
			fake_inject(f, k + 1, 0, req, sizeof(req));
			flush_workqueue(f->core->wq);
			r = last_answer(f, k + 1);
			KUNIT_EXPECT_EQ_MSG(test, r->msg[1],
					    OBMF_HDR_RQRESP | want[i].status[k],
					    "command %#x channel %d",
					    want[i].cmd, k + 1);
			KUNIT_EXPECT_EQ(test, r->len, OBMF_HDR_LEN + 1);
			KUNIT_EXPECT_EQ(test, r->msg[4], want[i].cmd);
			KUNIT_EXPECT_EQ(test,
					ch_cnt(chan(f, k + 1),
					       OBMF_CH_DEFAULT_ANSWERS),
					i + 1);
		}
	}
	fake_inject(f, 1, 0, (const u8[]){ FAKE_GPIO_DATAGRAM, 0x01 }, 2);
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_DEFAULT_ANSWERS),
			ARRAY_SIZE(want));
}

/*
 * A serial write whose count runs past its data, or an empty IPMI request,
 * is malformed and answered invalid with no body but IPMI's echo, which
 * does not ask for it again; an empty GPIO request gets no answer,
 * and a well-formed write after them still gets the NACK
 */
static void obmf_test_dreq_malformed(struct kunit *test)
{
	static const u8 write[] = { 0x00, 0x03, 0x00, 'o', 'k' };
	static const u8 good[] = { 0x00, 0x02, 0x00, 'o', 'k' };
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ser = chan(f, CH_SERIAL);
	struct fake_rec *r;

	fake_inject(f, CH_SERIAL, 0, write, sizeof(write));
	fake_inject(f, CH_IPMI, 0, NULL, 0);
	fake_inject(f, CH_GPIO, 0, NULL, 0);
	flush_workqueue(f->core->wq);

	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_RX_MALFORMED), 3);
	KUNIT_EXPECT_EQ(test, ch_cnt(ser, OBMF_CH_PROTOCOL_ERRORS), 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(ser, OBMF_CH_DEFAULT_ANSWERS), 1);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_SERIAL, 1), 1);
	r = last_answer(f, CH_SERIAL);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_INVALID);
	KUNIT_EXPECT_EQ(test, r->len, OBMF_HDR_LEN);
	r = last_answer(f, CH_IPMI);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_INVALID);
	KUNIT_EXPECT_EQ(test, r->len, OBMF_HDR_LEN + 1);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 1), 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, CH_GPIO), OBMF_CH_DEFAULT_ANSWERS),
			0);

	fake_inject(f, CH_SERIAL, 0, good, sizeof(good));
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_SERIAL, 1), 2);
	r = last_answer(f, CH_SERIAL);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_EQ(test, r->len, OBMF_HDR_LEN + 3);
	KUNIT_EXPECT_EQ(test, r->msg[4], FAKE_SERIAL_NACK);
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_RX_MALFORMED), 3);
}

/*
 * A driver that returns 0 without answering: a request due an answer gets
 * the default answer, a datagram none
 */
static void obmf_test_dreq_unanswered(struct kunit *test)
{
	static const u8 dgram[] = { FAKE_GPIO_DATAGRAM, 0x01 };
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct obmf_test_fn *fn = test_fn_publish(f, ch);
	struct fake_rec *r;
	u8 msg[16];

	fn->ignore = true;
	fake_rx(f, msg, gpio_notify(msg, CH_GPIO));
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, atomic_read(&fn->calls), 1);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 1), 1);
	r = last_answer(f, CH_GPIO);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_EQ(test, r->msg[4], FAKE_GPIO_INTERRUPT_NOTIFY);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS), 1);
	KUNIT_EXPECT_EQ(test, dreq_out(ch), 0);

	fake_inject(f, CH_GPIO, 0, dgram, sizeof(dgram));
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, atomic_read(&fn->calls), 2);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 1), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS), 1);
	KUNIT_EXPECT_EQ(test, dreq_out(ch), 0);
}

/*
 * obmf_respond() on a request due no answer fails -EINVAL, and once the
 * transport has stopped -ENODEV; each ends the request and sends nothing.
 * obmf_dreq_drop() counts a request due no answer dropped and sends
 * nothing; one due an answer gets the default answer, once, and is not
 * counted dropped.
 */
static void obmf_test_respond_edges(struct kunit *test)
{
	static const u8 dgram[] = { FAKE_GPIO_DATAGRAM, 0x01 };
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct obmf_test_fn *fn = test_fn_publish(f, ch);
	struct fake_rec *r;
	u8 msg[16];

	fn->keep = true;
	fake_inject(f, CH_GPIO, 0, dgram, sizeof(dgram));
	flush_workqueue(f->core->wq);
	KUNIT_ASSERT_NOT_NULL(test, fn->kept);
	KUNIT_EXPECT_FALSE(test, fn->kept->answer_due);
	KUNIT_EXPECT_EQ(test, dreq_out(ch), 1);
	KUNIT_EXPECT_EQ(test,
			obmf_respond(&fn->fdev, fn->kept, OBMF_STATUS_SUCCESS,
				     NULL, 0),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, dreq_out(ch), 0);

	fn->kept = NULL;
	fake_inject(f, CH_GPIO, 0, dgram, sizeof(dgram));
	flush_workqueue(f->core->wq);
	KUNIT_ASSERT_NOT_NULL(test, fn->kept);
	obmf_dreq_drop(&fn->fdev, fn->kept);
	KUNIT_EXPECT_EQ(test, dreq_out(ch), 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_DROPPED), 1);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 1), 0);

	fn->kept = NULL;
	fake_rx(f, msg, gpio_notify(msg, CH_GPIO));
	flush_workqueue(f->core->wq);
	KUNIT_ASSERT_NOT_NULL(test, fn->kept);
	KUNIT_EXPECT_EQ(test, dreq_out(ch), 1);
	obmf_dreq_drop(&fn->fdev, fn->kept);
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, dreq_out(ch), 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_DROPPED), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS), 1);
	KUNIT_ASSERT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 1), 1);
	r = last_answer(f, CH_GPIO);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_EQ(test, r->msg[4], FAKE_GPIO_INTERRUPT_NOTIFY);

	fn->kept = NULL;
	fake_rx(f, msg, gpio_notify(msg, CH_GPIO));
	flush_workqueue(f->core->wq);
	KUNIT_ASSERT_NOT_NULL(test, fn->kept);
	f->stop_respond = true;
	fake_unbind(f);
	KUNIT_EXPECT_EQ(test, f->stop_respond_ret, -ENODEV);
	KUNIT_EXPECT_EQ(test, f->stop_out, 0);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 1), 1);
}

/* One memory device the device consumes, for the core's own cases */
static const struct test_chan md_consumer_chan[] = {
	{ OBMF_TYPE_MEMDEV, OBMF_ROLE_CONSUMER, "img", 516 },
};

/*
 * A read the driver of a memory device the device consumes keeps, then
 * drops: answered busy (Table 4), with no payload, once; nothing is
 * counted dropped, so the device's one outstanding request ends
 */
static void obmf_test_drop_answers(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct obmf_test_fn *fn;
	struct obmf_channel *ch;
	struct fake_rec *r;
	u8 req[7];

	fake_layout(f, md_consumer_chan, ARRAY_SIZE(md_consumer_chan));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	ch = chan(f, 1);
	fn = test_fn_publish(f, ch);
	fn->keep = true;
	fake_inject(f, 1, 0, req, memdev_read_req(req, OBMF_MEMDEV_READ, 0, 8));
	flush_workqueue(f->core->wq);
	KUNIT_ASSERT_NOT_NULL(test, fn->kept);
	KUNIT_EXPECT_TRUE(test, fn->kept->answer_due);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 1, 1), 0);
	obmf_dreq_drop(&fn->fdev, fn->kept);
	KUNIT_EXPECT_EQ(test, dreq_out(ch), 0);
	KUNIT_ASSERT_EQ(test, fake_count(f, FAKE_SEND, 1, 1), 1);
	r = last_answer(f, 1);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_BUSY);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(r->msg + 2), 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_DROPPED), 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS), 1);
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 1, 1), 1);
}

/*
 * A device request whose work runs once the transport has stopped gets
 * no answer: the core starts none, and nothing is counted as an error
 */
static void obmf_test_stop_default_answer(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);

	f->stop_dreq_ch = chan(f, CH_TPM);
	fake_unbind(f);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->sends_after_stop), 0);
	KUNIT_EXPECT_EQ(test, f->stop_dreq_answers, 0);
	KUNIT_EXPECT_EQ(test, f->stop_dreq_errors, 0);
}

/*
 * A software unbind with device requests read and not yet answered: the
 * transport stops reading, then each request gets its answer, the
 * default one, before the transport stops; none is left for the device
 * to wait on past the binding
 */
static void obmf_test_unbind_answers_queued(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	int i, last = -1, stop_rx, stop;
	unsigned int sends;

	chan(f, CH_IPMI);
	WRITE_ONCE(f->send_sleep_chans, BIT(CH_IPMI));
	WRITE_ONCE(f->send_sleep_ms, 200);
	sends = READ_ONCE(f->sends);
	for (i = 0; i < 3; i++)
		fake_inject(f, CH_IPMI, 0, (u8[]){ 0x01, i }, 2);
	/* the first answer is on its way, the other two queued */
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	fake_unbind(f);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_IPMI, 1), 3);
	KUNIT_EXPECT_EQ(test, answers_with(f, CH_IPMI, OBMF_STATUS_BUSY), 3);
	while ((i = fake_find(f, last + 1, FAKE_SEND, CH_IPMI, 1)) >= 0)
		last = i;
	stop_rx = fake_find(f, 0, FAKE_STOP_RX, -1, -1);
	stop = fake_find(f, 0, FAKE_STOP, -1, -1);
	KUNIT_EXPECT_GE(test, stop_rx, 0);
	KUNIT_EXPECT_LT(test, stop_rx, stop);
	KUNIT_EXPECT_LT(test, last, stop);
}

/* The message layer's channels */
static struct obmf_fake *reset_setup(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);

	fake_layout(f, core_chans, ARRAY_SIZE(core_chans));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	return f;
}

/* A driver with a channel_reset operation, published on channel @nr */
static struct obmf_test_fn *reset_fn(struct obmf_fake *f, int nr)
{
	struct obmf_channel *ch = chan(f, nr);
	struct obmf_test_fn *fn;

	fn = kunit_kzalloc(f->test, sizeof(*fn), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(f->test, fn);
	init_completion(&fn->entered);
	init_completion(&fn->release);
	fn->fdev.ch = ch;
	fn->fdev.info = &ch->info;
	ch->bound = true;
	guard(mutex)(&ch->dispatch_lock);
	ch->ops = &test_fn_reset_ops;
	ch->publisher = &fn->fdev;
	return fn;
}

/* A device request on channel @nr, delivered to its driver */
static void reset_dreq(struct obmf_fake *f, int nr, u8 cmd)
{
	fake_inject(f, nr, 0, &cmd, 1);
	flush_work(&chan(f, nr)->work);
}

/* A kept request on @fn's channel answered while every answer fails */
static int reset_fail_answer(struct obmf_fake *f, struct obmf_test_fn *fn,
			     int nr, int err)
{
	int ret;

	fn->keep = true;
	reset_dreq(f, nr, 0x31);
	WRITE_ONCE(f->answer_ret, err);
	ret = obmf_respond(&fn->fdev, fn->kept, OBMF_STATUS_SUCCESS, NULL, 0);
	WRITE_ONCE(f->answer_ret, 0);
	flush_workqueue(f->core->wq);
	return ret;
}

/*
 * As reset_fail_answer(), with the request @req of @len bytes, for a
 * channel whose requests need more than a command byte
 */
static int reset_fail_req(struct obmf_fake *f, struct obmf_test_fn *fn, int nr,
			  const u8 *req, size_t len, int err)
{
	int ret;

	fn->keep = true;
	fn->kept = NULL;
	fake_inject(f, nr, 0, req, len);
	flush_work(&chan(f, nr)->work);
	KUNIT_ASSERT_NOT_NULL(f->test, fn->kept);
	WRITE_ONCE(f->answer_ret, err);
	ret = obmf_respond(&fn->fdev, fn->kept, OBMF_STATUS_SUCCESS, NULL, 0);
	WRITE_ONCE(f->answer_ret, 0);
	flush_workqueue(f->core->wq);
	return ret;
}

/*
 * An answer the core cannot send on a channel that is not a memory
 * device's, here an IPMI and a serial channel whose drivers have a
 * channel_reset operation: each is reported and counted as an answer not
 * sent, and nothing is reset: no channel reset, no channel 0 write, no
 * call of the operation, no request dropped. The core stays live and the next
 * request on the channel is delivered and answered.
 */
static void obmf_test_answer_lost_no_reset(struct kunit *test)
{
	static const u8 write[] = { 0x00, 0x02, 0x00, 'o', 'k' };
	static const int nr[] = { CH_IPMI, CH_SERIAL };
	struct obmf_fake *f = reset_setup(test);
	struct obmf_test_fn *a = reset_fn(f, CH_IPMI);
	struct obmf_test_fn *b = reset_fn(f, CH_SERIAL);
	struct test_log *log = test_log_case(test, f->tp.dev);
	int ch0 = fake_count(f, FAKE_SEND, 0, 0);
	unsigned int sends;
	int i;

	memset(&chop, 0, sizeof(chop));
	KUNIT_EXPECT_EQ(test, reset_fail_answer(f, a, CH_IPMI, -EIO), -EIO);
	KUNIT_EXPECT_EQ(test,
			reset_fail_req(f, b, CH_SERIAL, write, sizeof(write),
				       -EPIPE),
			-EPIPE);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_ANSWER_NOT_SENT), 2);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "answer not sent"), 2);
	/* no "channel N: reset: ..." or "channel N: reset failed" */
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, ": reset"), 0);
	for (i = 0; i < ARRAY_SIZE(nr); i++) {
		struct obmf_channel *ch = chan(f, nr[i]);

		KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TX_ERRORS), 1);
		KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RESETS), 0);
		KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DISCARDED), 0);
		KUNIT_EXPECT_FALSE(test, READ_ONCE(ch->reset_due));
		KUNIT_EXPECT_FALSE(test, READ_ONCE(ch->reset_drop));
	}
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_RESET_FAILED), 0);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 0, 0), ch0);
	KUNIT_EXPECT_EQ(test, chop.calls, 0);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);

	/* the next request on the channel is delivered and answered */
	a->keep = false;
	sends = fake_count(f, FAKE_SEND, CH_IPMI, 1);
	reset_dreq(f, CH_IPMI, 0x32);
	KUNIT_EXPECT_EQ(test, atomic_read(&a->calls), 2);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_IPMI, 1), sends + 1);
	fake_unbind(f);
}

/*
 * A default answer that cannot be sent on a memory device channel of
 * each role, no driver bound. The reset clears CHANNEL_ENABLE, which the
 * host switches only on a channel the device consumes: on role 0 and
 * role 2 the answer is reported and counted and nothing is reset, no
 * channel 0 message and CHANNEL_CONTROL as it was; on role 1, switched
 * on first, the channel is reset alone by one write, CHANNEL_RESET with
 * CHANNEL_ENABLE clear, which clears the record of the switch.
 */
static void obmf_test_md_role_reset(struct kunit *test)
{
	static const int nr[] = { 1, 3, 2 };
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct obmf_channel *ch;
	u8 req[7], ctl, now;
	int i, ch0, w;

	fake_layout(f, memdev_chans, ARRAY_SIZE(memdev_chans));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	WRITE_ONCE(f->chreset_nr, 2);
	memdev_read_req(req, OBMF_MEMDEV_READ, 0x10, 16);
	for (i = 0; i < ARRAY_SIZE(nr); i++) {
		ch = chan(f, nr[i]);
		KUNIT_ASSERT_EQ(test, ch->info.role, nr[i] - 1);
		if (nr[i] == 2) {
			KUNIT_ASSERT_EQ(test, obmf_ch_enable(ch, true), 0);
			KUNIT_ASSERT_TRUE(test, READ_ONCE(ch->may_be_on));
		}
		scoped_guard(spinlock_irqsave, &f->lock)
			ctl = f->mem[fake_ch_off(f, nr[i]) + FAKE_CH_CONTROL];
		ch0 = fake_count(f, FAKE_SEND, 0, 0);
		w = ch0_writes(f);
		WRITE_ONCE(f->answer_once, true);
		WRITE_ONCE(f->answer_ret, -EIO);
		fake_inject(f, nr[i], 0, req, sizeof(req));
		flush_workqueue(f->core->wq);
		flush_work(&ch->reset_work);
		KUNIT_EXPECT_EQ_MSG(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS),
				    1, "channel %d", nr[i]);
		KUNIT_EXPECT_EQ_MSG(test, ch_cnt(ch, OBMF_CH_TX_ERRORS), 1,
				    "channel %d", nr[i]);
		KUNIT_EXPECT_FALSE(test, READ_ONCE(ch->reset_due));
		if (nr[i] == 2) {
			KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RESETS), 1);
			KUNIT_EXPECT_EQ(test, f->chresets, 1);
			KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 1);
			KUNIT_EXPECT_EQ(test, ch0_write_byte(f, w),
					OBMF_CH_CONTROL_RESET);
			scoped_guard(spinlock_irqsave, &f->lock)
				now = f->mem[fake_ch_off(f, 2) +
					     FAKE_CH_CONTROL];
			KUNIT_EXPECT_EQ(test, now, 0);
			KUNIT_EXPECT_FALSE(test, READ_ONCE(ch->may_be_on));
			continue;
		}
		KUNIT_EXPECT_EQ_MSG(test, ch_cnt(ch, OBMF_CH_RESETS), 0,
				    "channel %d", nr[i]);
		KUNIT_EXPECT_EQ_MSG(test, fake_count(f, FAKE_SEND, 0, 0), ch0,
				    "channel %d", nr[i]);
		scoped_guard(spinlock_irqsave, &f->lock)
			now = f->mem[fake_ch_off(f, nr[i]) + FAKE_CH_CONTROL];
		KUNIT_EXPECT_EQ_MSG(test, now, ctl, "channel %d", nr[i]);
		KUNIT_EXPECT_FALSE(test, READ_ONCE(ch->reset_drop));
	}
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_ANSWER_NOT_SENT), 3);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_RESET), 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_RESET_FAILED), 0);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);
}

/*
 * A driver with a channel_reset operation writes the reset of its memory
 * device channel (DEVICE_ROLE 1) itself: the core calls it from the
 * channel reset, without dispatch_lock, and writes no CHANNEL_CONTROL of
 * its own; the driver's write keeps CHANNEL_ENABLE set and the record of
 * the switch on (in Errata 1 (3 Dec 2026) the write is CHANNEL_RESET alone, and
 * the record follows the device's CHANNEL_ENABLED after the reset: off,
 * as this driver does not switch the channel on again), and the reset is
 * counted. The helper refuses a call
 * from outside that operation, nothing sent. A failed operation fails
 * the reset, reported, nothing written.
 */
static void obmf_test_md_ch_reset_op(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct obmf_channel *ch;
	struct obmf_test_fn *fn;
	int ch0, w, ret = 0;
	u8 req[7], ctl;
	bool sent = true;

	fake_layout(f, memdev_chans, ARRAY_SIZE(memdev_chans));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	ch = chan(f, 2);
	fn = reset_fn(f, 2);
	memset(&chop, 0, sizeof(chop));
	chop.on = true;
	WRITE_ONCE(f->chreset_nr, 2);
	memdev_read_req(req, OBMF_MEMDEV_READ, 0x10, 16);

	ch0 = fake_count(f, FAKE_SEND, 0, 0);
	obmf_test_warns(test)
	{
		ret = obmf_fdev_reset(&fn->fdev, true, &sent);
	}
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);
	KUNIT_EXPECT_FALSE(test, sent);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 0, 0), ch0);

	w = ch0_writes(f);
	reset_fail_req(f, fn, 2, req, sizeof(req), -EIO);
	flush_work(&ch->reset_work);
	KUNIT_EXPECT_EQ(test, chop.calls, 1);
	KUNIT_EXPECT_TRUE(test, chop.in_work);
	KUNIT_EXPECT_FALSE(test, chop.dispatch_held);
	KUNIT_EXPECT_EQ(test, f->chresets, 1);
	/* the driver's write alone, RESET with ENABLE in the 1.0.0 layout */
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 1);
	KUNIT_EXPECT_EQ(test, ch0_write_byte(f, w), FAKE_RESET_ON);
	scoped_guard(spinlock_irqsave, &f->lock)
		ctl = f->mem[fake_ch_off(f, 2) + FAKE_CH_CONTROL];
	KUNIT_EXPECT_EQ(test, ctl, FAKE_CTL_TAKEN);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ch->may_be_on), !FAKE_RESWITCH);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RESETS), 1);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ch->reset_drop));

	chop.err = -EIO;
	w = ch0_writes(f);
	reset_fail_req(f, fn, 2, req, sizeof(req), -EIO);
	flush_work(&ch->reset_work);
	KUNIT_EXPECT_EQ(test, chop.calls, 2);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_RESET_FAILED), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RESETS), 1);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ch->reset_drop));
	fake_unbind(f);
}

/* A driver's publish and switch on against the core's own channel reset */
static struct {
	struct completion at_write, go, published;
	struct work_struct publish;
	struct obmf_test_fn *fn;
	int on_ret;
} chpub;

static void chpub_core_hook(struct obmf_channel *ch)
{
	complete(&chpub.at_write);
	wait_for_completion_timeout(&chpub.go, msecs_to_jiffies(FAKE_WAIT_MS));
}

/* What a probe does: publish the operations, then switch the channel on */
static void chpub_work(struct work_struct *work)
{
	struct obmf_test_fn *fn = chpub.fn;
	struct obmf_channel *ch = fn->fdev.ch;

	scoped_guard(mutex, &ch->dispatch_lock) {
		ch->ops = &test_fn_reset_ops;
		ch->publisher = &fn->fdev;
	}
	chpub.on_ret = obmf_fdev_switch(&fn->fdev, true);
	complete(&chpub.published);
}

static void chpub_off(void *data)
{
	WRITE_ONCE(obmf_core_kunit_ch_reset_core_hook, NULL);
	complete(&chpub.go);
	flush_work(&chpub.publish);
}

/*
 * A memory device channel (DEVICE_ROLE 1) reset with no driver
 * published: the core writes CHANNEL_RESET itself, CHANNEL_ENABLE clear.
 * A driver that publishes while that write is about to go out, then
 * switches the channel on, waits for it: the device sees the reset, then
 * the switch on, and the channel ends on, the record of the switch set,
 * the driver's channel_reset not called.
 */
static void obmf_test_md_ch_reset_publish(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	unsigned long wait = msecs_to_jiffies(FAKE_WAIT_MS);
	struct obmf_channel *ch;
	struct obmf_test_fn *fn;
	u8 req[7], ctl;
	bool early, done;
	int w;

	fake_layout(f, memdev_chans, ARRAY_SIZE(memdev_chans));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	ch = chan(f, 2);
	fn = kunit_kzalloc(test, sizeof(*fn), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fn);
	init_completion(&fn->entered);
	init_completion(&fn->release);
	fn->fdev.ch = ch;
	fn->fdev.info = &ch->info;
	ch->bound = true;
	memset(&chop, 0, sizeof(chop));
	chop.on = true;
	chpub.fn = fn;
	chpub.on_ret = -EINVAL;
	init_completion(&chpub.at_write);
	init_completion(&chpub.go);
	init_completion(&chpub.published);
	INIT_WORK(&chpub.publish, chpub_work);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, chpub_off, NULL),
			0);
	WRITE_ONCE(f->chreset_nr, 2);
	WRITE_ONCE(obmf_core_kunit_ch_reset_core_hook, chpub_core_hook);
	w = ch0_writes(f);
	/* the default answer to a read, its send failing */
	WRITE_ONCE(f->answer_once, true);
	WRITE_ONCE(f->answer_ret, -EIO);
	fake_inject(f, 2, 0, req,
		    memdev_read_req(req, OBMF_MEMDEV_READ, 0x10, 16));
	KUNIT_ASSERT_TRUE(test,
			  wait_for_completion_timeout(&chpub.at_write, wait));
	queue_work(system_unbound_wq, &chpub.publish);
	early = wait_for_completion_timeout(&chpub.published,
					    msecs_to_jiffies(300));
	complete(&chpub.go);
	/* One complete(): a publish within the 300 ms took it */
	done = early || wait_for_completion_timeout(&chpub.published, wait);
	KUNIT_ASSERT_TRUE(test, done);
	flush_work(&ch->reset_work);
	WRITE_ONCE(obmf_core_kunit_ch_reset_core_hook, NULL);
	KUNIT_EXPECT_FALSE(test, early);
	KUNIT_EXPECT_EQ(test, chpub.on_ret, 0);
	KUNIT_EXPECT_EQ(test, chop.calls, 0);
	KUNIT_EXPECT_EQ(test, f->chresets, 1);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 2);
	KUNIT_EXPECT_EQ(test, ch0_write_byte(f, w), OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_EQ(test, ch0_write_byte(f, w + 1), FAKE_SW_ON);
	scoped_guard(spinlock_irqsave, &f->lock)
		ctl = f->mem[fake_ch_off(f, 2) + FAKE_CH_CONTROL];
	KUNIT_EXPECT_EQ(test, ctl, FAKE_CTL_TAKEN);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ch->may_be_on));
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RESETS), 1);
	fake_unbind(f);
}

/* The driver of the case below: enabled, then published when told */
static struct {
	struct completion enabled, start;
	struct work_struct reg;
	int reg_ret;
} chprobe;

static const struct obmf_fdev_ops chprobe_ops = {
	.channel_reset = test_fn_channel_reset,
};

static int chprobe_probe(struct auxiliary_device *adev,
			 const struct auxiliary_device_id *id)
{
	struct obmf_fdev *fdev = to_obmf_fdev(adev);
	int ret;

	ret = devm_obmf_enable(fdev);
	complete(&chprobe.enabled);
	if (ret)
		return ret;
	wait_for_completion_timeout(&chprobe.start,
				    msecs_to_jiffies(FAKE_WAIT_MS));
	ret = devm_obmf_publish(fdev, &chprobe_ops);
	if (!ret)
		chpub.on_ret = obmf_fdev_switch(fdev, true);
	complete(&chpub.published);
	return ret;
}

static const struct auxiliary_device_id chprobe_ids[] = {
	{ .name = "obmf.test-memdev_host" },
	{}
};

static struct auxiliary_driver chprobe_driver = {
	.name = "test-chprobe",
	.probe = chprobe_probe,
	.id_table = chprobe_ids,
};

static void chprobe_reg_work(struct work_struct *work)
{
	chprobe.reg_ret = auxiliary_driver_register(&chprobe_driver);
}

static void chprobe_off(void *data)
{
	WRITE_ONCE(obmf_core_kunit_ch_reset_core_hook, NULL);
	complete(&chprobe.start);
	complete(&chpub.go);
	flush_work(&chprobe.reg);
	if (!chprobe.reg_ret)
		auxiliary_driver_unregister(&chprobe_driver);
}

/*
 * The same through a driver's probe: devm_obmf_publish() called while
 * the core's own reset write is about to go out waits for that write,
 * so the driver's switch on reaches the device after the reset, and the
 * channel ends on with the driver's operations in place
 */
static void obmf_test_md_ch_reset_probe(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	unsigned long wait = msecs_to_jiffies(FAKE_WAIT_MS);
	struct obmf_channel *ch;
	u8 req[7], ctl;
	bool early, done;
	int w;

	fake_layout(f, memdev_chans, ARRAY_SIZE(memdev_chans));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	ch = f->core->chans[2];
	KUNIT_ASSERT_NOT_NULL(test, ch);
	KUNIT_ASSERT_NOT_NULL(test, ch->fdev);
	KUNIT_ASSERT_NULL(test, ch->fdev->adev.dev.driver);
	/* found on, so a publish that came first would switch it off */
	KUNIT_ASSERT_TRUE(test, READ_ONCE(ch->may_be_on));
	memset(&chop, 0, sizeof(chop));
	chpub.on_ret = -EINVAL;
	chprobe.reg_ret = -EINVAL;
	init_completion(&chpub.at_write);
	init_completion(&chpub.go);
	init_completion(&chpub.published);
	init_completion(&chprobe.enabled);
	init_completion(&chprobe.start);
	INIT_WORK(&chprobe.reg, chprobe_reg_work);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, chprobe_off, NULL), 0);
	queue_work(system_unbound_wq, &chprobe.reg);
	KUNIT_ASSERT_TRUE(test,
			  wait_for_completion_timeout(&chprobe.enabled, wait));
	KUNIT_ASSERT_TRUE(test, READ_ONCE(ch->bound));
	WRITE_ONCE(f->chreset_nr, 2);
	WRITE_ONCE(obmf_core_kunit_ch_reset_core_hook, chpub_core_hook);
	w = ch0_writes(f);
	/* the default answer to a read, its send failing */
	WRITE_ONCE(f->answer_once, true);
	WRITE_ONCE(f->answer_ret, -EIO);
	fake_inject(f, 2, 0, req,
		    memdev_read_req(req, OBMF_MEMDEV_READ, 0x10, 16));
	KUNIT_ASSERT_TRUE(test,
			  wait_for_completion_timeout(&chpub.at_write, wait));
	complete(&chprobe.start);
	early = wait_for_completion_timeout(&chpub.published,
					    msecs_to_jiffies(300));
	complete(&chpub.go);
	done = early || wait_for_completion_timeout(&chpub.published, wait);
	KUNIT_ASSERT_TRUE(test, done);
	flush_work(&chprobe.reg);
	flush_work(&ch->reset_work);
	WRITE_ONCE(obmf_core_kunit_ch_reset_core_hook, NULL);
	KUNIT_EXPECT_FALSE(test, early);
	KUNIT_EXPECT_EQ(test, chprobe.reg_ret, 0);
	KUNIT_EXPECT_PTR_EQ(test, ch->fdev->adev.dev.driver,
			    &chprobe_driver.driver);
	KUNIT_EXPECT_EQ(test, chpub.on_ret, 0);
	KUNIT_EXPECT_EQ(test, chop.calls, 0);
	KUNIT_EXPECT_EQ(test, f->chresets, 1);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 2);
	KUNIT_EXPECT_EQ(test, ch0_write_byte(f, w), OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_EQ(test, ch0_write_byte(f, w + 1), FAKE_SW_ON);
	scoped_guard(spinlock_irqsave, &f->lock)
		ctl = f->mem[fake_ch_off(f, 2) + FAKE_CH_CONTROL];
	KUNIT_EXPECT_EQ(test, ctl, FAKE_CTL_TAKEN);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ch->may_be_on));
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RESETS), 1);
	scoped_guard(mutex, &ch->dispatch_lock) {
		KUNIT_EXPECT_PTR_EQ(test, ch->ops, &chprobe_ops);
		KUNIT_EXPECT_PTR_EQ(test, ch->publisher, ch->fdev);
	}
}

/*
 * The test-only hooks of the channel reset's start and of the unbind's
 * check: the reset waits until the unbind has checked, and the unbind
 * then lets it run before it goes on
 */
static struct completion test_gone_in, test_gone_go;
static struct obmf_channel *test_gone_ch;

static void test_gone_reset_hook(struct obmf_core *core)
{
	complete(&test_gone_in);
	wait_for_completion_timeout(&test_gone_go,
				    msecs_to_jiffies(FAKE_WAIT_MS));
}

static void test_gone_unbind_hook(struct obmf_core *core)
{
	complete(&test_gone_go);
	if (test_gone_ch)
		flush_work(&test_gone_ch->reset_work);
}

static void test_gone_hooks_off(void *data)
{
	WRITE_ONCE(obmf_core_kunit_ch_reset_start_hook, NULL);
	WRITE_ONCE(obmf_core_kunit_unbind_hook, NULL);
	test_gone_ch = NULL;
}

static void test_gone_hooks(struct kunit *test, struct obmf_channel *ch)
{
	int ret;

	init_completion(&test_gone_in);
	init_completion(&test_gone_go);
	test_gone_ch = ch;
	WRITE_ONCE(obmf_core_kunit_ch_reset_start_hook, test_gone_reset_hook);
	WRITE_ONCE(obmf_core_kunit_unbind_hook, test_gone_unbind_hook);
	ret = kunit_add_action_or_reset(test, test_gone_hooks_off, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
}

static bool reset_mark(struct obmf_channel *ch, bool failed)
{
	guard(spinlock_irqsave)(&ch->dreq_lock);
	return obmf_ch_mark_reset(ch, failed);
}

/*
 * Failed channel resets on channels 1 and 65, whose marks lie in different
 * words of the core's bitmap: obmf/state reads needs_reset while either is
 * marked, in each order of their ends, and live once neither is; a mark
 * set or cleared again changes nothing and is not counted.
 */
static void obmf_test_reset_failed_words(struct kunit *test)
{
	static const u8 nr[] = { 1, 65 };
	struct obmf_core *core = kunit_kzalloc(test, sizeof(*core), GFP_KERNEL);
	struct obmf_channel *ch[ARRAY_SIZE(nr)];
	int i;

	KUNIT_ASSERT_NOT_NULL(test, core);
	core->ch0 = kunit_kzalloc(test, sizeof(*core->ch0), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, core->ch0);
	core->state = OBMF_LIVE;
	core->added = true;
	KUNIT_ASSERT_NE(test, BIT_WORD(nr[0]), BIT_WORD(nr[1]));
	for (i = 0; i < ARRAY_SIZE(nr); i++) {
		ch[i] = kunit_kzalloc(test, sizeof(*ch[i]), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, ch[i]);
		ch[i]->core = core;
		ch[i]->info.number = nr[i];
		spin_lock_init(&ch[i]->dreq_lock);
	}

	KUNIT_EXPECT_TRUE(test, reset_mark(ch[0], true));
	KUNIT_EXPECT_EQ(test, obmf_core_intf_state(core),
			OBMF_INTF_NEEDS_RESET);
	KUNIT_EXPECT_TRUE(test, reset_mark(ch[1], true));
	KUNIT_EXPECT_FALSE(test, reset_mark(ch[1], true));
	KUNIT_EXPECT_EQ(test, atomic_read(&core->nr_reset_failed), 2);
	/* Channel 1 ends first; then it fails again and 65 ends */
	KUNIT_EXPECT_TRUE(test, reset_mark(ch[0], false));
	KUNIT_EXPECT_FALSE(test, reset_mark(ch[0], false));
	KUNIT_EXPECT_EQ(test, obmf_core_intf_state(core),
			OBMF_INTF_NEEDS_RESET);
	KUNIT_EXPECT_TRUE(test, reset_mark(ch[0], true));
	KUNIT_EXPECT_TRUE(test, reset_mark(ch[1], false));
	KUNIT_EXPECT_EQ(test, obmf_core_intf_state(core),
			OBMF_INTF_NEEDS_RESET);
	KUNIT_EXPECT_TRUE(test, reset_mark(ch[0], false));
	KUNIT_EXPECT_EQ(test, atomic_read(&core->nr_reset_failed), 0);
	KUNIT_EXPECT_EQ(test, obmf_core_intf_state(core), OBMF_INTF_LIVE);
}

static struct kunit_case obmf_core_cases[] = {
	KUNIT_CASE(obmf_test_request_encode),
	KUNIT_CASE(obmf_test_request_lengths),
	KUNIT_CASE(obmf_test_reply_longer),
	KUNIT_CASE(obmf_test_echo_masks),
	KUNIT_CASE(obmf_test_echo_whole_byte),
	KUNIT_CASE(obmf_test_mmio_forms),
	KUNIT_CASE(obmf_test_status_errno),
	KUNIT_CASE(obmf_test_status_types),
	KUNIT_CASE(obmf_test_gpio_values),
	KUNIT_CASE(obmf_test_wait_clamp),
	KUNIT_CASE(obmf_test_wait_timeout),
	KUNIT_CASE_SLOW(obmf_test_wait_floor),
	KUNIT_CASE(obmf_test_wait_send_late),
	KUNIT_CASE(obmf_test_reply_contexts),
	KUNIT_CASE(obmf_test_first_reply_wins),
	KUNIT_CASE(obmf_test_late_reply),
	KUNIT_CASE_SLOW(obmf_test_late_hold),
	KUNIT_CASE(obmf_test_hold_unbind),
	KUNIT_CASE_SLOW(obmf_test_reply_other_channel),
	KUNIT_CASE(obmf_test_reply_at_expiry),
	KUNIT_CASE(obmf_test_stale_completion),
	KUNIT_CASE(obmf_test_send_errors),
	KUNIT_CASE(obmf_test_rx_malformed),
	KUNIT_CASE(obmf_test_rx_notify_types),
	KUNIT_CASE(obmf_test_rx_before_publish),
	KUNIT_CASE(obmf_test_early_answers),
	KUNIT_CASE(obmf_test_early_one_per_channel),
	KUNIT_CASE(obmf_test_early_datagram),
	KUNIT_CASE(obmf_test_early_unbind),
	KUNIT_CASE(obmf_test_early_resume),
	KUNIT_CASE(obmf_test_early_publish_edge),
	KUNIT_CASE(obmf_test_early_lookup_race),
	KUNIT_CASE(obmf_test_early_malformed),
	KUNIT_CASE(obmf_test_early_owed_edges),
	KUNIT_CASE_SLOW(obmf_test_early_unbind_quiet),
	KUNIT_CASE(obmf_test_late_reply_limit),
	KUNIT_CASE(obmf_test_late_reply_resume),
	KUNIT_CASE(obmf_test_hold_across_suspend),
	KUNIT_CASE(obmf_test_hold_resume_race),
	KUNIT_CASE(obmf_test_fatal),
	KUNIT_CASE(obmf_test_stopped),
	KUNIT_CASE(obmf_test_unplug_waiters),
	KUNIT_CASE(obmf_test_unplug_queued),
	KUNIT_CASE(obmf_test_unplug_sending),
	KUNIT_CASE(obmf_test_owed_unplug),
	KUNIT_CASE(obmf_test_owed_failed),
	KUNIT_CASE(obmf_test_owed_queued),
	KUNIT_CASE(obmf_test_quiesce_armed_reply),
	KUNIT_CASE(obmf_test_quiesce_armed_timeout),
	KUNIT_CASE(obmf_test_quiesce_new_request),
	KUNIT_CASE(obmf_test_quiesce_dreq_held),
	KUNIT_CASE(obmf_test_quiesce_delivery),
	KUNIT_CASE(obmf_test_resume_fails),
	KUNIT_CASE(obmf_test_unbind_timeout),
	KUNIT_CASE(obmf_test_unbind_send_timeout),
	KUNIT_CASE(obmf_test_unbind_answers),
	KUNIT_CASE(obmf_test_dreq_flood),
	KUNIT_CASE(obmf_test_dreq_datagrams),
	KUNIT_CASE(obmf_test_dreq_max_depth),
	KUNIT_CASE(obmf_test_default_answers),
	KUNIT_CASE(obmf_test_default_answer_roles),
	KUNIT_CASE(obmf_test_memdev_short_invalid),
	KUNIT_CASE(obmf_test_memdev_unbound_busy),
	KUNIT_CASE(obmf_test_default_answer_gpio),
	KUNIT_CASE(obmf_test_dreq_malformed),
	KUNIT_CASE(obmf_test_dreq_unanswered),
	KUNIT_CASE(obmf_test_respond_edges),
	KUNIT_CASE(obmf_test_drop_answers),
	KUNIT_CASE(obmf_test_stop_default_answer),
	KUNIT_CASE(obmf_test_unbind_answers_queued),
	KUNIT_CASE(obmf_test_answer_lost_no_reset),
	KUNIT_CASE(obmf_test_md_role_reset),
	KUNIT_CASE(obmf_test_md_ch_reset_op),
	KUNIT_CASE(obmf_test_md_ch_reset_publish),
	KUNIT_CASE(obmf_test_md_ch_reset_probe),
	KUNIT_CASE(obmf_test_unbind_kept),
	KUNIT_CASE_SLOW(obmf_test_ch_unbind_silent),
	KUNIT_CASE_SLOW(obmf_test_core_unbind_held),
	KUNIT_CASE(obmf_test_ch_unbind_send_timeout),
	KUNIT_CASE_SLOW(obmf_test_ch_unbind_transient),
	KUNIT_CASE(obmf_test_ch_unbind_answer_timeout),
	KUNIT_CASE(obmf_test_ch_unbind_answered),
	KUNIT_CASE(obmf_test_ch_unbind_interface),
	KUNIT_CASE_SLOW(obmf_test_ch_unbind_busy),
	KUNIT_CASE(obmf_test_answer_then_keep),
	KUNIT_CASE(obmf_test_dreq_len_bounds),
	KUNIT_CASE(obmf_test_pm_failed),
	KUNIT_CASE(obmf_test_pm_unbinding),
	KUNIT_CASE(obmf_test_reset_failed_words),
	{}
};

static struct kunit_suite obmf_core_suite = {
	.name = "obmf-core",
	.test_cases = obmf_core_cases,
};

/* Discovery */

static const struct test_chan disc_chans[] = {
	{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, "i2c-0", 72, 0, 2 },
	{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "uart\xc3\xa9", 516, 0, 100 },
	{ OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER, NULL, 516 },
};

static int disc_hdr_send(struct obmf_fake *f, int from)
{
	struct fake_rec *r;
	int i = from - 1;

	while ((i = fake_find(f, i + 1, FAKE_SEND, 0, 0)) >= 0) {
		r = &f->log[i];
		if (r->msg[4] == FAKE_SHORT_READ &&
		    !get_unaligned_le32(r->msg + 6))
			return i;
	}
	return -1;
}

/* The channel 0 reads that start at @addr */
static int disc_reads_at(struct obmf_fake *f, u32 addr)
{
	struct fake_rec *r;
	int i = -1, n = 0;

	while ((i = fake_find(f, i + 1, FAKE_SEND, 0, 0)) >= 0) {
		r = &f->log[i];
		n += r->msg[4] == FAKE_SHORT_READ &&
		     get_unaligned_le32(r->msg + 6) == addr;
	}
	return n;
}

/*
 * Milliseconds between the header reads that start passes @a and @b. The
 * wait between passes is counted in jiffies, so on a busy machine it can
 * read up to one jiffy short of the time asked.
 */
static s64 disc_gap(struct obmf_fake *f, int a, int b)
{
	int i = -1, n = 0, ia = -1, ib = -1;

	while ((i = disc_hdr_send(f, i + 1)) >= 0) {
		if (n == a)
			ia = i;
		if (n == b)
			ib = i;
		n++;
	}
	if (ia < 0 || ib < 0)
		return -1;
	return ktime_ms_delta(f->log[ib].t, f->log[ia].t);
}

static void disc_check(struct kunit *test, struct obmf_fake *f)
{
	struct obmf_core *core = f->core;
	struct obmf_channel *ch;
	struct fake_rec *r;
	u32 cfg;
	int i;

	KUNIT_EXPECT_EQ(test, core->version_major, 1);
	KUNIT_EXPECT_EQ(test, core->version_minor, 0);
	KUNIT_EXPECT_EQ(test, core->vendor_id, 0x1234);
	KUNIT_EXPECT_EQ(test, core->device_id, 0x5678);
	KUNIT_EXPECT_STREQ(test, core->device_name, "obmf-test");

	ch = chan(f, 1);
	KUNIT_EXPECT_EQ(test, ch->info.type, OBMF_TYPE_I2C_CONTROLLER);
	KUNIT_EXPECT_STREQ(test, ch->info.name, "i2c-0");
	KUNIT_EXPECT_EQ(test, ch->info.max_req,
			min_t(size_t, 72 - FAKE_LIMIT_HDR,
			      f->tp.max_tx_msg - OBMF_HDR_LEN));
	ch = chan(f, 2);
	KUNIT_EXPECT_EQ(test, ch->info.type, OBMF_TYPE_SERIAL);
	KUNIT_EXPECT_STREQ(test, ch->info.name, "uart\xc3\xa9");
	KUNIT_EXPECT_EQ(test, ch->info.config_len, 100);
	KUNIT_EXPECT_MEMEQ(test, ch->info.config,
			   f->mem + fake_ch_off(f, 2) + FAKE_CH_HDR_LEN, 100);
	ch = chan(f, 3);
	KUNIT_EXPECT_STREQ(test, ch->info.name, "");
	KUNIT_EXPECT_NULL(test, core->chans[4]);

	/*
	 * reads cut to channel 0's chunk, which the caller checks; the 100
	 * configuration bytes take two
	 */
	cfg = fake_ch_off(f, 2) + FAKE_CH_HDR_LEN;
	i = -1;
	while ((i = fake_find(f, i + 1, FAKE_SEND, 0, 0)) >= 0) {
		r = &f->log[i];
		if ((r->msg[OBMF_HDR_LEN] & 7) != FAKE_SHORT_READ)
			continue;
		KUNIT_EXPECT_LE(test, get_unaligned_le16(r->msg + 10),
				core->ch0_chunk);
		if (get_unaligned_le32(r->msg + 6) == cfg)
			KUNIT_EXPECT_EQ(test, get_unaligned_le16(r->msg + 10),
					core->ch0_chunk);
		if (get_unaligned_le32(r->msg + 6) == cfg + core->ch0_chunk)
			KUNIT_EXPECT_EQ(test, get_unaligned_le16(r->msg + 10),
					100 - core->ch0_chunk);
	}
}

/*
 * Discovery, in both forms of the channel 0 short read response, the
 * second on the smallest link that carries a 64-byte payload (4 + 64)
 */
static void obmf_test_discover(struct kunit *test)
{
	struct obmf_fake *f;

	f = fake_create(test, FAKE_MAX_MSG, 0);
	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->head = false;
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	disc_check(test, f);
	KUNIT_EXPECT_EQ(test, f->core->ch0_chunk, 62);
	KUNIT_EXPECT_EQ(test, f->hdr_reads, 2);
	KUNIT_EXPECT_EQ(test, ch_cnt(f->core->ch0, OBMF_CH_PROTOCOL_ERRORS), 0);

	f = fake_create(test, OBMF_HDR_LEN + 64, 0);
	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->head = true;
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	disc_check(test, f);
	KUNIT_EXPECT_EQ(test, f->core->ch0_chunk, 62);
	KUNIT_EXPECT_EQ(test, f->core->mmio_form, OBMF_MMIO_FORM_HEAD);
}

/*
 * A device that takes channel 0 reads of a 64-byte response payload, the
 * MMIO head included, and no response over its read transfer size: each
 * read asks at most 62 bytes, and at most the transfer size less the
 * header and the head, so none is refused; on a transfer size of 64, 58.
 * Each limit reports on its own.
 */
static void obmf_test_ch0_read_least(struct kunit *test)
{
	static const struct {
		size_t max_msg;
		size_t chunk;
	} v[] = {
		{ FAKE_MAX_MSG, 62 },
		{ OBMF_HDR_LEN + 64, 62 },
		{ 64, 58 },
	};
	struct obmf_fake *f;
	long errs;
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(v); i++) {
		f = fake_create(test, v[i].max_msg, 0);
		fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
		f->head = true;
		f->ch0_least = true;
		ret = fake_bind(f);
		KUNIT_EXPECT_EQ_MSG(test, f->ch0_refused, 0, "limit %zu",
				    v[i].max_msg);
		KUNIT_EXPECT_EQ_MSG(test, ret, 0, "limit %zu", v[i].max_msg);
		if (ret)
			continue;
		KUNIT_EXPECT_EQ_MSG(test, f->core->ch0_chunk, v[i].chunk,
				    "limit %zu", v[i].max_msg);
		errs = ch_cnt(f->core->ch0, OBMF_CH_PROTOCOL_ERRORS);
		KUNIT_EXPECT_EQ_MSG(test, errs, 0, "limit %zu", v[i].max_msg);
		disc_check(test, f);
	}
}

/*
 * the status bytes come from channel 0; an update keeps the other bits, in
 * one short write of the byte
 */
static void obmf_test_ch_regs(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	u8 status, specific, control;
	struct obmf_fdev *fdev;
	struct fake_rec *r;
	unsigned int n;
	u8 *h;
	int i;

	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	fdev = chan(f, 1)->fdev;
	KUNIT_ASSERT_NOT_NULL(test, fdev);
	h = f->mem + fake_ch_off(f, 1);

	h[FAKE_CH_STATUS] = 0x81;
	h[FAKE_CH_SPEC_STATUS] = 0x42;
	KUNIT_EXPECT_EQ(test, obmf_ch_status_read(fdev, &status, &specific), 0);
	KUNIT_EXPECT_EQ(test, status, 0x81);
	KUNIT_EXPECT_EQ(test, specific, 0x42);

	h[FAKE_CH_SPEC_CONTROL] = 0xa5;
	KUNIT_EXPECT_EQ(test, obmf_ch_control_update(fdev, 0x0f, 0x03), 0);
	KUNIT_EXPECT_EQ(test, h[FAKE_CH_SPEC_CONTROL], 0xa3);
	i = send_index(f, 0);
	KUNIT_ASSERT_GE(test, i, 0);
	r = &f->log[i];
	KUNIT_EXPECT_EQ(test, r->len, OBMF_HDR_LEN + 7);
	KUNIT_EXPECT_EQ(test, r->msg[4], FAKE_SHORT_WRITE);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(r->msg + 6),
			fake_ch_off(f, 1) + FAKE_CH_SPEC_CONTROL);
	KUNIT_EXPECT_EQ(test, r->msg[10], 0xa3);

	/* A mask of 0 changes nothing and sends nothing */
	i = READ_ONCE(f->sends);
	KUNIT_EXPECT_EQ(test, obmf_ch_control_update(fdev, 0, 0xff), 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), i);
	KUNIT_EXPECT_EQ(test, h[FAKE_CH_SPEC_CONTROL], 0xa3);

	/* The two type-specific bytes, in one read of both */
	h[FAKE_CH_SPEC_STATUS] = 0x5a;
	h[FAKE_CH_SPEC_CONTROL] = 0x96;
	n = READ_ONCE(f->sends);
	KUNIT_EXPECT_EQ(test, obmf_ch_specific_read(fdev, &specific, &control),
			0);
	KUNIT_EXPECT_EQ(test, specific, 0x5a);
	KUNIT_EXPECT_EQ(test, control, 0x96);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), n + 1);
	r = &f->log[send_index(f, 0)];
	KUNIT_EXPECT_EQ(test, r->msg[4], FAKE_SHORT_READ);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(r->msg + 6),
			fake_ch_off(f, 1) + FAKE_CH_SPEC_STATUS);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(r->msg + 10), 2);
}

/*
 * obmf_request_status() gives the status of the device's answer, also
 * where another event gives the same errno, and 0 when nothing answered
 * the request: no answer in time, a refusal on the channel held for that
 * answer, a request over the channel's limit
 */
static void obmf_test_request_status(struct kunit *test)
{
	static const struct {
		u8 status;
		int ret;
	} rows[] = {
		{ OBMF_STATUS_SUCCESS, 0 },
		{ OBMF_STATUS_I2C_TIMEOUT, -ETIME },
		{ OBMF_STATUS_I2C_BUS_BUSY, -EBUSY },
		{ OBMF_STATUS_TIMEOUT, -ETIME },
		{ OBMF_STATUS_BUSY, -EBUSY },
		{ OBMF_STATUS_I2C_NACK, -ENXIO },
	};
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_I2C);
	struct fake_step s = {
		.how = FAKE_INLINE,
		.channel = -1,
		.echo = true,
	};
	struct obmf_fdev *fdev = ch->fdev;
	u8 *big, resp[8], st;
	size_t rlen;
	int i;

	KUNIT_ASSERT_NOT_NULL(test, fdev);
	for (i = 0; i < ARRAY_SIZE(rows); i++) {
		s.status = rows[i].status;
		fake_push(f, &s);
		st = 0xff;
		KUNIT_EXPECT_EQ_MSG(test,
				    obmf_request_status(fdev, 0x01, NULL, 0,
							resp, sizeof(resp),
							&rlen, 0, &st),
				    rows[i].ret, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, st, rows[i].status, "row %d", i);
	}

	/* After an answer of 0x43: no answer, then the held channel's refusal */
	WRITE_ONCE(f->silent_ch, CH_I2C);
	st = 0xff;
	KUNIT_EXPECT_EQ(test,
			obmf_request_status(fdev, 0x01, NULL, 0, resp,
					    sizeof(resp), &rlen, 100, &st),
			-ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, st, 0);
	st = 0xff;
	KUNIT_EXPECT_EQ(test,
			obmf_request_status(fdev, 0x01, NULL, 0, resp,
					    sizeof(resp), &rlen, 100, &st),
			-EBUSY);
	KUNIT_EXPECT_EQ(test, st, 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_HELD_REFUSED), 1);
	WRITE_ONCE(f->silent_ch, 0);
	fake_inject(f, CH_I2C, OBMF_HDR_RQRESP, (u8[]){ 0x01, 0x00 }, 2);
	KUNIT_EXPECT_FALSE(test, ch->slot.held);

	big = kunit_kzalloc(test, ch->info.max_req, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, big);
	st = 0xff;
	KUNIT_EXPECT_EQ(test,
			obmf_request_status(fdev, 0x01, big, ch->info.max_req,
					    resp, sizeof(resp), &rlen, 0, &st),
			-EMSGSIZE);
	KUNIT_EXPECT_EQ(test, st, 0);
}

/*
 * An unsupported major version fails at once; a newer minor version binds
 */
static void obmf_test_discover_version(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);

	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->mem[1] = 0x02;
	KUNIT_EXPECT_EQ(test, fake_bind(f), -ENODEV);
	KUNIT_EXPECT_EQ(test, f->hdr_reads, 1);
	KUNIT_EXPECT_EQ(test, f->reads, 1);

	f = fake_create(test, FAKE_MAX_MSG, 0);
	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->mem[0] = 0x07;
	KUNIT_EXPECT_EQ(test, fake_bind(f), 0);
	KUNIT_EXPECT_EQ(test, f->core->version_minor, 7);
}

static const struct {
	const char *name;
	const char *want;
} disc_names[] = {
	{ "uart\xc3\xa9", "uart\xc3\xa9" },
	{ "\xe2\x82\xac\xf0\x9f\x98\x80", "\xe2\x82\xac\xf0\x9f\x98\x80" },
	{ "abcdefghijklmnop", "abcdefghijklmnop" },
	{ "a\001b", "" },
	{ "a\x7f", "" },
	{ "ab\xc3", "" },
	{ "\xe2\x28\xa1", "" },
	{ "\xc0\xaf", "" },
	{ "\xe0\x80\xaf", "" },
	{ "\xf0\x80\x80\xaf", "" },
	{ "\xed\xa0\x80", "" },
	{ "\xf4\x90\x80\x80", "" },
	{ "\xf8\x88\x80\x80\x80", "" },
	{ "ab", "ab" },
};

/*
 * A name is valid UTF-8 without control characters up to its first NUL, or
 * no name; overlong forms, surrogates and code points past U+10FFFF are not
 * valid UTF-8
 */
static void obmf_test_discover_names(struct kunit *test)
{
	struct test_chan c[ARRAY_SIZE(disc_names)];
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	int i, last = ARRAY_SIZE(disc_names);

	for (i = 0; i < last; i++)
		c[i] = (struct test_chan){ OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER,
					   disc_names[i].name, 516 };
	fake_layout(f, c, last);
	/* Bytes after the first NUL do not count */
	f->mem[fake_ch_off(f, last) + 2 + 3] = 0xff;
	memcpy(f->mem + 6, "0123456789abcdef0123456789abcdef", 32);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	for (i = 0; i < last; i++)
		KUNIT_EXPECT_STREQ_MSG(test, chan(f, i + 1)->info.name,
				       disc_names[i].want, "channel %d", i + 1);
	KUNIT_EXPECT_STREQ(test, f->core->device_name,
			   "0123456789abcdef0123456789abcdef");

	f = fake_create(test, FAKE_MAX_MSG, 0);
	fake_layout(f, c, 1);
	memcpy(f->mem + 6, "obmf\xe0\x80\xaf", 7);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_EXPECT_STREQ(test, f->core->device_name, "");
}

/*
 * OBMF-ICP 1.0.0, 5.15, Table 65: CHANNEL_SPECIFIC_STATUS, at the build's
 * layout's offset, is kept as discovery read it; the byte after it,
 * CHANNEL_SPECIFIC_CONTROL, set apart on each channel, is not taken for it
 */
static void obmf_test_discover_specific_status(struct kunit *test)
{
	static const struct test_chan c[] = {
		{ OBMF_TYPE_IPMI, OBMF_ROLE_PRODUCER, "ipmi-0", 516 },
		{ OBMF_TYPE_IPMI, OBMF_ROLE_PRODUCER, "ipmi-1", 516 },
	};
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	u8 *h;

	fake_layout(f, c, ARRAY_SIZE(c));
	h = f->mem + fake_ch_off(f, 1);
	h[FAKE_CH_SPEC_STATUS] = 0x05;
	h[FAKE_CH_SPEC_CONTROL] = 0xa0;
	h = f->mem + fake_ch_off(f, 2);
	h[FAKE_CH_SPEC_STATUS] = 0x00;
	h[FAKE_CH_SPEC_CONTROL] = 0x5a;
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_EXPECT_EQ(test, chan(f, 1)->info.specific_status, 0x05);
	KUNIT_EXPECT_EQ(test, chan(f, 2)->info.specific_status, 0x00);
}

/*
 * A channel whose header gives another number, lies over channel 0's header,
 * overlaps a channel found before it, or has limits below its type's head,
 * plus the 4-byte message header in the 1.0.0 layout, is absent; a zero
 * offset is skipped; the other channels bind, each channel at that minimum
 * binding with its type's head as its request limit. Expected, from
 * i2c-obmf: "channel limits 4/4 too small" for i2c-8, which is kept and
 * refused by its driver.
 */
static void obmf_test_discover_checks(struct kunit *test)
{
	static const struct test_chan c[] = {
		{ OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER, "number", 516 },
		{ OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER, "in-hdr", 516 },
		{ OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER, "host", 516, 0, 64 },
		{ OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER, "overlap", 516 },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "uart-6",
		  FAKE_LIMIT_HDR + 2 },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "uart-7",
		  FAKE_LIMIT_HDR + 3 },
		{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, "i2c-7",
		  FAKE_LIMIT_HDR + 3 },
		{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, "i2c-8",
		  FAKE_LIMIT_HDR + 4 },
		{ OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER, "gpio-4",
		  FAKE_LIMIT_HDR },
		{ OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER, "gpio-5",
		  FAKE_LIMIT_HDR + 1 },
		{ OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER, "zero", 516 },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "resp-6", 516 },
		{ OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER, "last", 516 },
	};
	static const bool bound[] = { false, false, true, false, false,
				      true,  false, true, false, true,
				      false, false, true };
	/*
	 * The request limit of each bound channel, in both layouts: 516 less
	 * a 4-byte message header, the link's cut (FAKE_MAX_MSG), or the
	 * type's head
	 */
	static const size_t max_req[] = { 0, 0, 512, 0, 0, 3,  0,
					  4, 0, 1,   0, 0, 512 };
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	u8 *m = f->mem;
	u32 off;
	int i;

	fake_layout(f, c, ARRAY_SIZE(c));
	m[fake_ch_off(f, 1) + 1] = 9;
	/* Over channel 0's registers before the table, numbered 2 */
	m[0x2b] = 2;
	put_unaligned_le32(0x2a, m + FAKE_CH0_OFFSETS + 4);
	/* Channel 4's header inside channel 3's configuration */
	off = fake_ch_off(f, 3) + FAKE_CH_HDR_LEN + 16;
	memcpy(m + off, m + fake_ch_off(f, 4), FAKE_CH_HDR_LEN);
	put_unaligned_le32(off, m + FAKE_CH0_OFFSETS + 4 * 3);
	put_unaligned_le32(0, m + FAKE_CH0_OFFSETS + 4 * 10);
	put_unaligned_le16(FAKE_LIMIT_HDR + 2,
			   m + fake_ch_off(f, 12) + FAKE_CH_MAX_RESP);

	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);
	for (i = 0; i < ARRAY_SIZE(c); i++) {
		if (!bound[i]) {
			KUNIT_EXPECT_NULL_MSG(test, f->core->chans[i + 1],
					      "channel %d", i + 1);
			continue;
		}
		KUNIT_EXPECT_STREQ(test, chan(f, i + 1)->info.name, c[i].name);
		KUNIT_EXPECT_EQ_MSG(test, chan(f, i + 1)->info.max_req,
				    max_req[i], "channel %d", i + 1);
	}
}

/*
 * A channel whose header ends at the top of the 32-bit space (at
 * 0xffffffe0 before Errata 1, 0xffffffdc in it), so its 64 bytes of
 * configuration would run past it; the other channels bind. Expected:
 * "channel 2: bad layout at <that offset>, ignored".
 */
static void obmf_test_discover_wrap(struct kunit *test)
{
	static const struct test_chan c[] = {
		{ OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER, "low", 516 },
		{ OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER, "wrap", 516, 0, 64 },
		{ OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER, "high", 516 },
	};
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	const u32 off = 0U - FAKE_CH_HDR_LEN;
	u8 *m = f->mem;

	fake_layout(f, c, ARRAY_SIZE(c));
	memcpy(m + f->mem_len - FAKE_CH_HDR_LEN, m + fake_ch_off(f, 2),
	       FAKE_CH_HDR_LEN);
	put_unaligned_le32(off, m + FAKE_CH0_OFFSETS + 4);
	f->hi_base = off;

	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_EXPECT_EQ(test, disc_reads_at(f, off), 1);
	KUNIT_EXPECT_NULL(test, f->core->chans[2]);
	KUNIT_EXPECT_STREQ(test, chan(f, 1)->info.name, "low");
	KUNIT_EXPECT_STREQ(test, chan(f, 3)->info.name, "high");
}

/*
 * A channel the device produces or shares (role 0 or 2) with
 * CHANNEL_ENABLE or CONFIGURATION_VALID clear, or both, is left out after
 * its header is read, before its configuration; the other channels bind.
 * Expected: the warnings "channel 2: not enabled, ignored", "channel 3:
 * configuration not valid, ignored", "channel 4: not enabled,
 * configuration not valid, ignored" and "channel 6: not enabled,
 * ignored".
 */
static void obmf_test_discover_unusable(struct kunit *test)
{
	static const struct test_chan c[] = {
		{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, "i2c", 516, 0,
		  2 },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "off", 516,
		  FAKE_OFF_ENABLE, 64 },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "invalid", 516,
		  FAKE_OFF_VALID, 64 },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "both", 516,
		  FAKE_OFF_ENABLE | FAKE_OFF_VALID, 64 },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "uart", 516, 0, 64 },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_SYMMETRIC, "sym-off", 516,
		  FAKE_OFF_ENABLE, 64 },
	};
	static const int out[] = { 2, 3, 4, 6 };
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	u32 off;
	int k, i;

	fake_layout(f, c, ARRAY_SIZE(c));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	for (k = 0; k < ARRAY_SIZE(out); k++) {
		i = out[k];
		off = fake_ch_off(f, i);
		KUNIT_EXPECT_NULL_MSG(test, f->core->chans[i], "channel %d", i);
		KUNIT_EXPECT_EQ_MSG(test, disc_reads_at(f, off), 1,
				    "channel %d", i);
		KUNIT_EXPECT_EQ_MSG(test,
				    disc_reads_at(f, off + FAKE_CH_HDR_LEN), 0,
				    "channel %d", i);
	}
	KUNIT_EXPECT_NOT_NULL(test, chan(f, 1)->fdev);
	KUNIT_EXPECT_NOT_NULL(test, chan(f, 5)->fdev);
	KUNIT_EXPECT_EQ(test, chan(f, 5)->info.config_len, 64);
}

/*
 * A channel the device consumes (role 1) found off with a valid
 * configuration is kept, with its configuration and a function device,
 * since the host switches it on; with CONFIGURATION_VALID clear it is
 * left out as any other. One of a type no driver of the host serves as
 * its producer is never switched on, so found off it is left out.
 * Expected: the warnings "channel 2: configuration not valid, ignored",
 * "channel 3: not enabled, ignored" and "channel 4: not enabled,
 * ignored".
 */
static void obmf_test_discover_consumer_disabled_kept(struct kunit *test)
{
	static const struct test_chan c[] = {
		{ OBMF_TYPE_MEMDEV, OBMF_ROLE_CONSUMER, "md-off", 516,
		  FAKE_OFF_ENABLE, 16 },
		{ OBMF_TYPE_MEMDEV, OBMF_ROLE_CONSUMER, "md-invalid", 516,
		  FAKE_OFF_ENABLE | FAKE_OFF_VALID, 16 },
		{ OBMF_TYPE_GPIO, OBMF_ROLE_CONSUMER, "gpio-off", 516,
		  FAKE_OFF_ENABLE, 16 },
		{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_CONSUMER, "i2c-off", 516,
		  FAKE_OFF_ENABLE, 2 },
	};
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct obmf_channel *ch;
	u32 cfg;
	int i;

	fake_layout(f, c, ARRAY_SIZE(c));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	ch = chan(f, 1);
	KUNIT_EXPECT_EQ(test, ch->control & OBMF_CH_CONTROL_ENABLE, 0);
	KUNIT_EXPECT_EQ(test, ch->info.config_len, 16);
	cfg = fake_ch_off(f, 1) + FAKE_CH_HDR_LEN;
	KUNIT_EXPECT_EQ(test, disc_reads_at(f, cfg), 1);
	KUNIT_EXPECT_NOT_NULL(test, ch->fdev);
	for (i = 2; i <= 4; i++) {
		KUNIT_EXPECT_NULL_MSG(test, f->core->chans[i], "channel %d", i);
		cfg = fake_ch_off(f, i) + FAKE_CH_HDR_LEN;
		KUNIT_EXPECT_EQ_MSG(test, disc_reads_at(f, cfg), 0,
				    "channel %d", i);
	}
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 0);
}

/*
 * The enable discovery takes. In the 1.0.0 layout CHANNEL_ENABLE. In
 * Errata 1 (3 Dec 2026), Issue 7, CHANNEL_ENABLED: a channel the device
 * switches is kept on CHANNEL_ENABLED with nothing in CHANNEL_CONTROL, and left
 * out with CHANNEL_ENABLE pending but CHANNEL_ENABLED clear; a memory
 * device channel the device consumes whose RUNTIME_CONFIG_SUPPORTED is 0
 * is the device's to switch: kept with CHANNEL_ENABLED, marked so,
 * counted and warned once, and left out without it; with
 * RUNTIME_CONFIG_SUPPORTED 1 it is the host's, kept found off. Nothing
 * is written.
 */
static void obmf_test_discover_enabled(struct kunit *test)
{
	static const struct test_chan c[] = {
		{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, "i2c", 516, 0,
		  2 },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "latch", 516,
		  FAKE_OFF_ENABLE, 64 },
		{ OBMF_TYPE_MEMDEV, OBMF_ROLE_CONSUMER, "md-dev-on", 516,
		  FAKE_OFF_RUNTIME, 16 },
		{ OBMF_TYPE_MEMDEV, OBMF_ROLE_CONSUMER, "md-dev-off", 516,
		  FAKE_OFF_RUNTIME | FAKE_OFF_ENABLE, 16 },
		{ OBMF_TYPE_MEMDEV, OBMF_ROLE_CONSUMER, "md-host-off", 516,
		  FAKE_OFF_ENABLE, 16 },
	};
	const bool v100 = IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0);
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct test_log *log = test_log_case(test, f->tp.dev);
	struct obmf_channel *ch;
	int n;
	u8 *h;

	fake_layout(f, c, ARRAY_SIZE(c));
	/* a switch on another party wrote and did not apply */
	if (!v100)
		f->mem[fake_ch_off(f, 2) + FAKE_CH_CONTROL] =
			OBMF_CH_CONTROL_ENABLE;
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);

	ch = chan(f, 1);
	h = f->mem + fake_ch_off(f, 1);
	KUNIT_EXPECT_NOT_NULL(test, ch->fdev);
	KUNIT_EXPECT_EQ(test, h[FAKE_CH_CONTROL], FAKE_CTL_TAKEN);
	if (!v100)
		KUNIT_EXPECT_TRUE(test, get_unaligned_le16(h + FAKE_CH_STATUS) &
						OBMF_CH_STATUS_ENABLED);
	KUNIT_EXPECT_NULL(test, f->core->chans[2]);
	n = test_log_lines(test, log, "channel 2: not enabled, ignored");
	KUNIT_EXPECT_EQ(test, n, 1);

	ch = chan(f, 3);
	KUNIT_EXPECT_NOT_NULL(test, ch->fdev);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ch->dev_switched), !v100);
	KUNIT_EXPECT_EQ(test, obmf_ch_host_switched(ch), v100);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ch->may_be_on));
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEVICE_SWITCHED),
			v100 ? 0 : 1);
	n = test_log_lines(test, log,
			   "channel 3: runtime configuration not available");
	KUNIT_EXPECT_EQ(test, n, v100 ? 0 : 1);
	n = test_log_lines(test, log, "runtime configuration not available");
	KUNIT_EXPECT_EQ(test, n, v100 ? 0 : 1);

	if (v100) {
		KUNIT_EXPECT_NOT_NULL(test, f->core->chans[4]);
	} else {
		KUNIT_EXPECT_NULL(test, f->core->chans[4]);
		n = test_log_lines(test, log,
				   "channel 4: not enabled, ignored");
		KUNIT_EXPECT_EQ(test, n, 1);
	}

	ch = chan(f, 5);
	KUNIT_EXPECT_NOT_NULL(test, ch->fdev);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ch->dev_switched));
	KUNIT_EXPECT_TRUE(test, obmf_ch_host_switched(ch));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ch->may_be_on));
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEVICE_SWITCHED), 0);

	KUNIT_EXPECT_EQ(test, f->core->bind_warns, v100 ? 1 : 3);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 0);
}

/*
 * A device that lists 30 unusable channels gets OBMF_BIND_WARN_MAX of
 * their warnings and one line for the rest, at every bind; a second
 * device bound at once gets its own
 */
static void obmf_test_discover_unusable_many(struct kunit *test)
{
	static const char more[] = " 20 more configuration warnings not logged";
	const int n = 30;
	struct obmf_fake *f;
	struct test_log *log;
	struct test_chan *c;
	int i, dev;

	c = kunit_kcalloc(test, n + 1, sizeof(*c), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, c);
	for (i = 0; i <= n; i++)
		c[i] = (struct test_chan){ OBMF_TYPE_SERIAL,
					   OBMF_ROLE_PRODUCER,
					   "off",
					   516,
					   FAKE_OFF_ENABLE,
					   0 };
	c[n].name = "uart";
	c[n].off = 0;
	c[n].config_len = 64;
	for (dev = 0; dev < 2; dev++) {
		f = fake_create(test, FAKE_MAX_MSG, 0);
		log = test_log_start(test, f->tp.dev);
		fake_layout(f, c, n + 1);
		KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
		for (i = 1; i <= n; i++)
			KUNIT_EXPECT_NULL_MSG(test, f->core->chans[i],
					      "channel %d", i);
		KUNIT_EXPECT_NOT_NULL(test, chan(f, n + 1)->fdev);
		KUNIT_EXPECT_EQ(test,
				test_log_lines(test, log, ": not enabled"),
				OBMF_BIND_WARN_MAX);
		KUNIT_EXPECT_EQ(test, test_log_lines(test, log, more), 1);
		KUNIT_EXPECT_EQ(test, f->core->bind_warns, n);
	}
}

/*
 * A fatal error after discovery's last read fails the bind at the INIT to
 * LIVE edge, with no function device; one while that read is armed fails the
 * read
 */
static void obmf_test_discover_fatal(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	int i;

	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_EXPECT_NOT_NULL(test, chan(f, 1)->fdev);
	KUNIT_EXPECT_NOT_NULL(test, chan(f, 2)->fdev);

	f = fake_create(test, FAKE_MAX_MSG, 0);
	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->fatal_hdr = 2;
	KUNIT_EXPECT_EQ(test, fake_bind(f), -EIO);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_FAILED);
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_FATAL_ERRORS), 1);
	KUNIT_EXPECT_EQ(test, f->hdr_reads, 2);
	for (i = 1; i <= ARRAY_SIZE(disc_chans); i++)
		KUNIT_EXPECT_NULL(test, chan(f, i)->fdev);

	f = fake_create(test, FAKE_MAX_MSG, 0);
	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->fatal_hdr = 2;
	f->fatal_armed = true;
	KUNIT_EXPECT_EQ(test, fake_bind(f), -EIO);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_FAILED);
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_FATAL_ERRORS), 1);
	KUNIT_EXPECT_EQ(test, f->hdr_reads, 2);
	KUNIT_EXPECT_NULL(test, f->core->chans[1]);
}

/*
 * A channel's configuration is at most 32 KiB, all of them together at most
 * 256 KiB; a channel past either is absent
 */
static void obmf_test_discover_sizes(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct test_chan c[11];
	int i;

	for (i = 0; i < ARRAY_SIZE(c); i++)
		c[i] = (struct test_chan){
			OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER, "gpio", 516, 0,
			SZ_32K
		};
	c[1].config_len = SZ_32K + 1;
	c[9].config_len = 1;
	c[10].config_len = 0;
	fake_mem(f, SZ_512K);
	fake_layout(f, c, ARRAY_SIZE(c));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	for (i = 0; i < ARRAY_SIZE(c); i++) {
		if (i == 1 || i == 9) {
			KUNIT_EXPECT_NULL_MSG(test, f->core->chans[i + 1],
					      "channel %d", i + 1);
			continue;
		}
		KUNIT_EXPECT_EQ(test, chan(f, i + 1)->info.config_len,
				c[i].config_len);
	}
	KUNIT_EXPECT_MEMEQ(test, chan(f, 9)->info.config,
			   f->mem + fake_ch_off(f, 9) + FAKE_CH_HDR_LEN,
			   SZ_32K);
}

/* a read failing -ENODEV is not retried */
static void obmf_test_discover_enodev(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);

	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->read_ret = -ENODEV;
	KUNIT_EXPECT_EQ(test, fake_bind(f), -ENODEV);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 0, 0), 1);
	/* Probe has returned: a failed discovery leaves the core failed */
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_FAILED);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->releases), 1);
}

/*
 * No reset at bind: an answer a binding before this one left on the
 * device, sent after the start, is read and dropped before discovery's
 * first read, counted late, and discovery reads as on a clean device.
 * The first read goes out a response wait at least after the start.
 */
static void obmf_test_probe_drain(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	int start, send;

	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->stray_ms = 300;
	f->ch0_delay_ms = 600;
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);
	KUNIT_EXPECT_EQ(test, ch_cnt(f->core->ch0, OBMF_CH_RX_LATE), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(f->core->ch0, OBMF_CH_PROTOCOL_ERRORS), 0);
	KUNIT_EXPECT_EQ(test, f->hdr_reads, 2);
	start = fake_find(f, 0, FAKE_START, -1, -1);
	send = fake_find(f, 0, FAKE_SEND, -1, -1);
	KUNIT_ASSERT_GE(test, start, 0);
	KUNIT_ASSERT_GT(test, send, start);
	KUNIT_EXPECT_GE(test, ktime_ms_delta(f->log[send].t, f->log[start].t),
			OBMF_DEFAULT_TIMEOUT_MS - jiffies_to_msecs(1));
}

/*
 * A second stray answer, after the first response wait, makes the bind
 * drain on: the first read goes out a response wait at least after the
 * last stray, and both are dropped, counted late.
 */
static void obmf_test_probe_drain_quiet(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	int start, send;

	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->stray_ms = 300;
	f->stray2_ms = OBMF_DEFAULT_TIMEOUT_MS + 300;
	f->ch0_delay_ms = 600;
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);
	KUNIT_EXPECT_EQ(test, ch_cnt(f->core->ch0, OBMF_CH_RX_LATE), 2);
	KUNIT_EXPECT_EQ(test, ch_cnt(f->core->ch0, OBMF_CH_PROTOCOL_ERRORS), 0);
	KUNIT_EXPECT_EQ(test, f->hdr_reads, 2);
	start = fake_find(f, 0, FAKE_START, -1, -1);
	send = fake_find(f, 0, FAKE_SEND, -1, -1);
	KUNIT_ASSERT_GE(test, start, 0);
	KUNIT_ASSERT_GT(test, send, start);
	KUNIT_EXPECT_GE(test, ktime_ms_delta(f->log[send].t, f->log[start].t),
			f->stray2_ms + OBMF_DEFAULT_TIMEOUT_MS -
				jiffies_to_msecs(1));
}

/*
 * A device request before the channel table makes the bind drain on as
 * a stray answer does: the first read goes out a response wait at least
 * after it. The request is kept, counted in rx_early, and answered once
 * the table is published.
 */
static void obmf_test_probe_drain_early(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct fake_rec *r;
	int start, send;

	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->stray_dreq_ms = 300;
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_RX_EARLY), 1);
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_RX_NO_CHANNEL), 0);
	start = fake_find(f, 0, FAKE_START, -1, -1);
	send = fake_find(f, 0, FAKE_SEND, -1, -1);
	KUNIT_ASSERT_GE(test, start, 0);
	KUNIT_ASSERT_GT(test, send, start);
	KUNIT_EXPECT_GE(test, ktime_ms_delta(f->log[send].t, f->log[start].t),
			2 * OBMF_DEFAULT_TIMEOUT_MS - jiffies_to_msecs(1));
	KUNIT_ASSERT_EQ(test, fake_count(f, FAKE_SEND, 2, 1), 1);
	r = last_answer(f, 2);
	KUNIT_EXPECT_EQ(test, r->msg[4], FAKE_SERIAL_NACK);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(r->msg + 5), 0);
}

/*
 * A read with no answer in the first pass holds channel 0: the bind
 * waits one more response wait, the late answer ends the hold, and
 * discovery runs once more, which binds; one line tells it. With no
 * answer by then the bind fails, logged once, the interface given up,
 * and nothing more is read.
 */
static void obmf_test_discover_timeout_once(struct kunit *test)
{
	static const char retry[] = "discovery: late response, retrying";
	static const char failed[] = "discovery failed" FAKE_LAYOUT
				     ": -ETIMEDOUT";
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct test_log *log = test_log_case(test, f->tp.dev);

	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->late_read = 2;
	f->late_ms = OBMF_DEFAULT_TIMEOUT_MS + OBMF_DEFAULT_TIMEOUT_MS / 2;
	KUNIT_EXPECT_EQ(test, fake_bind(f), 0);
	/* The first pass's, then the retry's two: at its start and its end */
	KUNIT_EXPECT_EQ(test, f->hdr_reads, 3);
	KUNIT_EXPECT_EQ(test, ch_cnt(f->core->ch0, OBMF_CH_TIMEOUTS), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(f->core->ch0, OBMF_CH_RX_LATE), 1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, retry), 1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "discovery failed"), 0);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->releases), 0);
	fake_unbind(f);

	f = fake_create(test, FAKE_MAX_MSG, 0);
	log = test_log_start(test, f->tp.dev);
	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->drop_read = 2;
	KUNIT_EXPECT_EQ(test, fake_bind(f), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_FAILED);
	KUNIT_EXPECT_EQ(test, f->hdr_reads, 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->releases), 1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, failed), 1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, retry), 0);
}

/*
 * a read the device answers with its timeout status in the first pass
 * only: that pass is run again, and no timeout is counted
 */
static void obmf_test_discover_status_once(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);

	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->status_read = 2;
	KUNIT_EXPECT_EQ(test, fake_bind(f), 0);
	KUNIT_EXPECT_EQ(test, f->hdr_reads, 3);
	KUNIT_EXPECT_EQ(test, ch_cnt(f->core->ch0, OBMF_CH_STATUS_ERRORS), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(f->core->ch0, OBMF_CH_TIMEOUTS), 0);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);
}

/*
 * A device that never answers: probe returns before the first wait could
 * end, then the first read times out, the bind waits one more response
 * wait for its late answer, and the core fails after that one read, the
 * interface given up.
 */
static void obmf_test_discover_timeout_always(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	ktime_t t;
	int send;

	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->drop_hdr = true;
	t = ktime_get();
	KUNIT_ASSERT_EQ(test, fake_probe(f), 0);
	KUNIT_EXPECT_LT(test, ktime_ms_delta(ktime_get(), t),
			OBMF_DEFAULT_TIMEOUT_MS / 2);
	flush_work(&f->core->bind_work);
	/* The read's response wait, then the wait for its late answer */
	send = fake_find(f, 0, FAKE_SEND, -1, -1);
	KUNIT_ASSERT_GE(test, send, 0);
	KUNIT_EXPECT_GE(test, ktime_ms_delta(ktime_get(), f->log[send].t),
			2 * OBMF_DEFAULT_TIMEOUT_MS - jiffies_to_msecs(1));
	KUNIT_EXPECT_EQ(test, f->core->bind_err, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_FAILED);
	KUNIT_EXPECT_EQ(test, f->hdr_reads, 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(f->core->ch0, OBMF_CH_TIMEOUTS), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->releases), 1);
}

/*
 * An unbind, a suspend or a transport failure while the bind waits for
 * the late answer to a read that got none ends the wait at once: not
 * taken for the late answer, no discovery failure logged, nothing read
 * again; only the transport failure gives the interface up
 */
static void obmf_test_discover_late_ends(struct kunit *test)
{
	static const char late[] = "discovery: late response";
	static const char failed[] = "discovery failed";
	struct obmf_fake *f;
	struct test_log *log = NULL;
	ktime_t t;
	long n;
	int how;

	for (how = 0; how < 3; how++) {
		f = fake_create(test, FAKE_MAX_MSG, 0);
		if (!log)
			log = test_log_case(test, f->tp.dev);
		else
			log = test_log_start(test, f->tp.dev);
		fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
		f->drop_read = 2;
		KUNIT_ASSERT_EQ(test, fake_probe(f), 0);
		KUNIT_ASSERT_EQ(test,
				read_poll_timeout(ch_cnt, n, n >= 1, 10000,
						  FAKE_WAIT_MS * 1000, false,
						  f->core->ch0,
						  OBMF_CH_TIMEOUTS),
				0);
		msleep(OBMF_DEFAULT_TIMEOUT_MS / 10);
		t = ktime_get();
		if (how == 2) {
			obmf_core_fatal(f->core, -EIO);
			flush_work(&f->core->bind_work);
			KUNIT_EXPECT_EQ(test, obmf_core_state(f->core),
					OBMF_FAILED);
			KUNIT_EXPECT_EQ(test, f->core->bind_err, -ETIMEDOUT);
			n = if_cnt(f->core, OBMF_IF_FATAL_ERRORS);
			KUNIT_EXPECT_EQ(test, n, 1);
		} else if (how) {
			KUNIT_EXPECT_EQ(test, obmf_core_quiesce(f->core), 0);
			KUNIT_EXPECT_EQ(test, obmf_core_state(f->core),
					OBMF_QUIESCED);
			KUNIT_EXPECT_EQ(test, f->core->bind_err, -ETIMEDOUT);
		} else {
			fake_unbind(f);
		}
		KUNIT_EXPECT_LT_MSG(test, ktime_ms_delta(ktime_get(), t),
				    OBMF_DEFAULT_TIMEOUT_MS / 2, "how %d", how);
		KUNIT_EXPECT_EQ_MSG(test, test_log_lines(test, log, late), 0,
				    "how %d", how);
		KUNIT_EXPECT_EQ_MSG(test, test_log_lines(test, log, failed), 0,
				    "how %d", how);
		KUNIT_EXPECT_EQ_MSG(test, f->reads, 2, "how %d", how);
		KUNIT_EXPECT_EQ_MSG(test, atomic_read(&f->releases),
				    how == 2 ? 1 : 0, "how %d", how);
	}
}

/*
 * An unbind during discovery ends it at its pending read: no pass
 * again, no wait for the reply timeout, nothing sent after it
 */
static void obmf_test_discover_unbind(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	ktime_t t;

	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->drop_hdr = true;
	KUNIT_ASSERT_EQ(test, fake_probe(f), 0);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, 1));
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_INIT);
	t = ktime_get();
	fake_unbind(f);
	KUNIT_EXPECT_LT(test, ktime_ms_delta(ktime_get(), t),
			OBMF_DEFAULT_TIMEOUT_MS / 2);
	KUNIT_EXPECT_EQ(test, f->hdr_reads, 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), 1);
}

/*
 * A suspend during discovery ends it at its pending read; resume runs it
 * again, and the function devices come then
 */
static void obmf_test_discover_suspend(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	ktime_t t;

	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->drop_hdr = true;
	KUNIT_ASSERT_EQ(test, fake_probe(f), 0);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, 1));
	t = ktime_get();
	KUNIT_EXPECT_EQ(test, obmf_core_quiesce(f->core), 0);
	KUNIT_EXPECT_LT(test, ktime_ms_delta(ktime_get(), t),
			OBMF_DEFAULT_TIMEOUT_MS / 2);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_QUIESCED);
	KUNIT_EXPECT_EQ(test, f->core->bind_err, -EAGAIN);
	KUNIT_EXPECT_FALSE(test, f->core->table);
	KUNIT_EXPECT_EQ(test, f->hdr_reads, 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->releases), 0);

	WRITE_ONCE(f->drop_hdr, false);
	KUNIT_ASSERT_EQ(test, obmf_core_resume(f->core), 0);
	flush_work(&f->core->bind_work);
	KUNIT_EXPECT_EQ(test, f->core->bind_err, 0);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);
	KUNIT_EXPECT_EQ(test, f->hdr_reads, 3);
	KUNIT_EXPECT_NOT_NULL(test, chan(f, 1)->fdev);
	KUNIT_EXPECT_NOT_NULL(test, chan(f, 2)->fdev);
}

/*
 * An unbind or a suspend while discovery waits between two passes ends
 * the wait at once: no second pass, no wait for the rest of it
 */
static void obmf_test_discover_settle_ends(struct kunit *test)
{
	struct obmf_fake *f;
	ktime_t t;
	int how;

	for (how = 0; how < 2; how++) {
		f = fake_create(test, FAKE_MAX_MSG, 0);
		fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
		/* the first read gets the timeout status: the pass is retried */
		f->status_read = 1;
		KUNIT_ASSERT_EQ(test, fake_probe(f), 0);
		KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, 1));
		msleep(OBMF_DEFAULT_TIMEOUT_MS / 10);
		t = ktime_get();
		if (how) {
			KUNIT_EXPECT_EQ(test, obmf_core_quiesce(f->core), 0);
			KUNIT_EXPECT_EQ(test, f->core->bind_err, -EAGAIN);
		} else {
			fake_unbind(f);
		}
		KUNIT_EXPECT_LT_MSG(test, ktime_ms_delta(ktime_get(), t),
				    OBMF_DEFAULT_TIMEOUT_MS / 2, "how %d", how);
		KUNIT_EXPECT_EQ_MSG(test, READ_ONCE(f->sends), 1, "how %d",
				    how);
	}
}

static int fake_count_child(struct device *dev, void *data)
{
	(*(int *)data)++;
	return 0;
}

/* The devices below the transport's: the function devices */
static int fake_children(struct obmf_fake *f)
{
	int n = 0;

	device_for_each_child(f->tp.dev, &n, fake_count_child);
	return n;
}

static bool fake_wait_done(struct completion *done)
{
	return wait_for_completion_timeout(done,
					   msecs_to_jiffies(FAKE_WAIT_MS));
}

/*
 * A failed discovery gives the device up: the release is asked once, with
 * the core failed and no function device, and the unbind it starts runs
 * once the device lock is free
 */
static void obmf_test_discover_fail_release(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	bool entered;

	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->read_ret = -ENODEV;
	f->release_unbinds = true;
	f->release_hold = true;
	/* No assertion under the lock: the cleanup would wait for it */
	mutex_lock(&f->dev_lock);
	KUNIT_EXPECT_EQ(test, fake_probe(f), 0);
	entered = fake_wait_done(&f->release_entered);
	KUNIT_EXPECT_TRUE(test, entered);
	if (entered) {
		KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_FAILED);
		KUNIT_EXPECT_EQ(test, f->core->bind_err, -ENODEV);
		KUNIT_EXPECT_EQ(test, fake_children(f), 0);
	}
	complete(&f->release_go);
	mutex_unlock(&f->dev_lock);

	KUNIT_ASSERT_TRUE(test, fake_wait_done(&f->release_done));
	KUNIT_EXPECT_EQ(test, f->released, 1);
	KUNIT_EXPECT_NULL(test, f->core);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->releases), 1);
	KUNIT_EXPECT_EQ(test, fake_children(f), 0);
}

/*
 * An unbind racing a failed discovery. Before the failure, it ends the
 * discovery and no release is asked; after it, the release finds the
 * interface unbound. The unbind holds the device lock while it waits for
 * the bind work, so the bind work never takes that lock.
 */
static void obmf_test_discover_fail_unbind(struct kunit *test)
{
	struct obmf_fake *f;
	bool entered;

	f = fake_create(test, FAKE_MAX_MSG, 0);
	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->drop_hdr = true;
	f->release_unbinds = true;
	KUNIT_ASSERT_EQ(test, fake_probe(f), 0);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, 1));
	scoped_guard(mutex, &f->dev_lock)
		fake_unbind(f);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->releases), 0);

	f = fake_create(test, FAKE_MAX_MSG, 0);
	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->read_ret = -ENODEV;
	f->release_unbinds = true;
	f->release_hold = true;
	mutex_lock(&f->dev_lock);
	KUNIT_EXPECT_EQ(test, fake_probe(f), 0);
	entered = fake_wait_done(&f->release_entered);
	KUNIT_EXPECT_TRUE(test, entered);
	/* the release work is queued and waits for the lock */
	complete(&f->release_go);
	fake_unbind(f);
	mutex_unlock(&f->dev_lock);
	KUNIT_ASSERT_TRUE(test, entered);
	KUNIT_ASSERT_TRUE(test, fake_wait_done(&f->release_done));
	KUNIT_EXPECT_EQ(test, atomic_read(&f->releases), 1);
	KUNIT_EXPECT_EQ(test, f->released, 0);
}

/*
 * A discovery that fails gives the device up; a new bind runs discovery
 * again (the first read only fails), it succeeds, and no release is asked
 */
static void obmf_test_discover_fail_rebind(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	unsigned int reads;

	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->read_ret = -ENODEV;
	f->release_unbinds = true;
	KUNIT_ASSERT_EQ(test, fake_probe(f), 0);
	KUNIT_ASSERT_TRUE(test, fake_wait_done(&f->release_done));
	KUNIT_ASSERT_NULL(test, f->core);
	KUNIT_EXPECT_EQ(test, f->released, 1);
	reads = f->hdr_reads;

	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);
	KUNIT_EXPECT_GT(test, f->hdr_reads, reads);
	KUNIT_EXPECT_NOT_NULL(test, chan(f, 1)->fdev);
	KUNIT_EXPECT_GT(test, fake_children(f), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->releases), 1);
}

/*
 * A suspend that ends discovery, then a resume that fails: the core is
 * failed with no function device, and the resume gives the device up while
 * it holds the device lock, as the PM core does; the unbind runs once the
 * lock is free. A core that failed while quiesced is given up by a resume
 * that succeeds; one whose discovery failed before the suspend was given up
 * then, and a failed resume asks no second release.
 */
static void obmf_test_discover_suspend_fail(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	bool done;

	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->drop_hdr = true;
	f->release_unbinds = true;
	KUNIT_ASSERT_EQ(test, fake_probe(f), 0);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, 1));
	KUNIT_EXPECT_EQ(test, obmf_core_quiesce(f->core), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->releases), 0);
	f->resume_ret = -EPROTO;
	/* No assertion under the lock: the cleanup would wait for it */
	mutex_lock(&f->dev_lock);
	KUNIT_EXPECT_EQ(test, obmf_core_resume(f->core), -EPROTO);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_FAILED);
	KUNIT_EXPECT_EQ(test, fake_children(f), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->releases), 1);
	done = completion_done(&f->release_done);
	mutex_unlock(&f->dev_lock);
	KUNIT_EXPECT_FALSE(test, done);
	KUNIT_ASSERT_TRUE(test, fake_wait_done(&f->release_done));
	KUNIT_EXPECT_EQ(test, f->released, 1);
	KUNIT_EXPECT_NULL(test, f->core);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->releases), 1);
	KUNIT_EXPECT_EQ(test, fake_children(f), 0);

	f = fake_create(test, FAKE_MAX_MSG, 0);
	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->drop_hdr = true;
	KUNIT_ASSERT_EQ(test, fake_probe(f), 0);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, 1));
	KUNIT_EXPECT_EQ(test, obmf_core_quiesce(f->core), 0);
	obmf_core_fatal(f->core, -EIO);
	KUNIT_EXPECT_EQ(test, obmf_core_resume(f->core), 0);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_FAILED);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->releases), 1);

	f = fake_create(test, FAKE_MAX_MSG, 0);
	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->read_ret = -ENODEV;
	KUNIT_ASSERT_EQ(test, fake_probe(f), 0);
	flush_work(&f->core->bind_work);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->releases), 1);
	KUNIT_EXPECT_EQ(test, obmf_core_quiesce(f->core), 0);
	f->resume_ret = -EPROTO;
	KUNIT_EXPECT_EQ(test, obmf_core_resume(f->core), -EPROTO);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->releases), 1);
}

/* a device header that differs on every pass, and on one */
static void obmf_test_discover_header_changes(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);

	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->bump_from = 1;
	f->bump_to = UINT_MAX;
	KUNIT_EXPECT_EQ(test, fake_bind(f), -EIO);
	KUNIT_EXPECT_EQ(test, f->hdr_reads, 6);
	KUNIT_EXPECT_GE(test, disc_gap(f, 1, 2),
			OBMF_DEFAULT_TIMEOUT_MS - jiffies_to_msecs(1));
	KUNIT_EXPECT_GE(test, disc_gap(f, 3, 4),
			OBMF_DEFAULT_TIMEOUT_MS - jiffies_to_msecs(1));
	KUNIT_EXPECT_NULL(test, f->core->chans[1]);

	f = fake_create(test, FAKE_MAX_MSG, 0);
	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->bump_from = 2;
	f->bump_to = 2;
	KUNIT_EXPECT_EQ(test, fake_bind(f), 0);
	KUNIT_EXPECT_EQ(test, f->hdr_reads, 4);
	KUNIT_EXPECT_EQ(test, f->core->device_id, 0x5679);
}

/*
 * The CONFIG_STATUS and CONFIG_CONTROL bits, and the bits of the first and
 * the last byte of VENDOR_CONFIGURATION_OFFSET, the second channel 0 read
 * of a discovery pass finds set
 */
static u16 disc_st_set, disc_ctl_set;
static u8 disc_vc_first, disc_vc_last;

static void disc_ch0_change(struct obmf_fake *f, bool write, u32 addr, u8 val)
{
	u8 *st = f->mem + OBMF_CH0_CONFIG_STATUS;
	u8 *ctl = f->mem + OBMF_CH0_CONFIG_CONTROL;

	if (write || addr)
		return;
	guard(spinlock_irqsave)(&f->lock);
	if (f->hdr_reads != 1)
		return;
	if (OBMF_CH0_CONFIG_STATUS_LEN == 2)
		put_unaligned_le16(get_unaligned_le16(st) | disc_st_set, st);
	else
		*st |= disc_st_set;
	if (OBMF_CH0_CONFIG_CONTROL_LEN == 2)
		put_unaligned_le16(get_unaligned_le16(ctl) | disc_ctl_set, ctl);
	f->mem[OBMF_CH0_VENDOR_CONFIG] |= disc_vc_first;
	f->mem[OBMF_CH0_TABLE - 1] |= disc_vc_last;
}

/*
 * Channel 0 changing between the two reads of a pass. In Errata 1 (3 Dec 2026),
 * Issue 6, Table 64, CONFIG_CONTROL holds another party's options and
 * CONFIG_STATUS bits follow its apply and commit: a change there keeps
 * the pass, but one of MANUF_CONFIG_LOCK_SUPPORTED or MANUF_CONFIG_LOCKED,
 * which the host keeps, runs it again, and the second pass's values are
 * kept. In the 1.0.0 layout any change of CONFIG_STATUS runs it again;
 * it has no CONFIG_CONTROL. In both a change of
 * VENDOR_CONFIGURATION_OFFSET, its first byte or its last, runs it again.
 */
static void obmf_test_discover_ch0_settled(struct kunit *test)
{
	static const struct {
		u16 st, ctl;
		bool again;
		u8 vc_first, vc_last;
	} rows[] = {
		{ OBMF_CH0_STATUS_RUNTIME_APPLIED, 0, false },
		{ OBMF_CH0_STATUS_RUNTIME_SUPPORTED |
			  OBMF_CH0_STATUS_MANUF_VALID |
			  OBMF_CH0_STATUS_CONFIG_VALID | OBMF_CH0_STATUS_LOCKED,
		  0, false },
		{ 0, OBMF_CH0_CONTROL_PERSIST_ON_APPLY, false },
		{ 0, 0x001f, false },
		{ OBMF_CH0_STATUS_MANUF_LOCKED, 0, true },
		{ OBMF_CH0_STATUS_LOCK_SUPPORTED, 0, true },
		{ 0, 0, true, 0x01, 0 },
		{ 0, 0, true, 0, 0x80 },
	};
	const bool v100 = IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0);
	struct obmf_fake *f;
	bool again;
	int i;

	for (i = 0; i < ARRAY_SIZE(rows); i++) {
		/* the 1.0.0 layout has no CONFIG_CONTROL */
		if (v100 && rows[i].ctl)
			continue;
		f = fake_create(test, FAKE_MAX_MSG, 0);
		fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
		disc_st_set = rows[i].st;
		disc_ctl_set = rows[i].ctl;
		disc_vc_first = rows[i].vc_first;
		disc_vc_last = rows[i].vc_last;
		f->ch0_hook = disc_ch0_change;
		KUNIT_ASSERT_EQ_MSG(test, fake_bind(f), 0, "row %d", i);
		f->ch0_hook = NULL;
		again = rows[i].again || v100;
		KUNIT_EXPECT_EQ_MSG(test, f->hdr_reads, again ? 4 : 2, "row %d",
				    i);
		KUNIT_EXPECT_NOT_NULL_MSG(test, f->core->chans[1], "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, f->core->lock_supported,
				    !v100 && (rows[i].st &
					      OBMF_CH0_STATUS_LOCK_SUPPORTED),
				    "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, f->core->manuf_locked,
				    !v100 && (rows[i].st &
					      OBMF_CH0_STATUS_MANUF_LOCKED),
				    "row %d", i);
		fake_unbind(f);
	}
}

/* a stale reply of another length, once and always */
static void obmf_test_discover_stale_reply(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct obmf_channel *ch0;

	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->stale_first = true;
	KUNIT_EXPECT_EQ(test, fake_bind(f), 0);
	ch0 = f->core->ch0;
	KUNIT_EXPECT_EQ(test, f->hdr_reads, 3);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch0, OBMF_CH_PROTOCOL_ERRORS), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch0, OBMF_CH_RX_LATE), 1);
	KUNIT_EXPECT_GE(test, disc_gap(f, 0, 1),
			OBMF_DEFAULT_TIMEOUT_MS - jiffies_to_msecs(1));

	f = fake_create(test, FAKE_MAX_MSG, 0);
	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->stale_hdr = true;
	KUNIT_EXPECT_EQ(test, fake_bind(f), -EPROTO);
	KUNIT_EXPECT_EQ(test, f->hdr_reads, 3);
	KUNIT_EXPECT_EQ(test, ch_cnt(f->core->ch0, OBMF_CH_PROTOCOL_ERRORS), 3);
}

/* replies slowed so the first pass outlasts the 30 s budget */
static void obmf_test_discover_budget(struct kunit *test)
{
	static const struct test_chan slow[] = {
		{ OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER, "gpio", 516, 0, 3072 },
	};
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct test_log *log = test_log_case(test, f->tp.dev);
	ktime_t t;

	fake_layout(f, slow, ARRAY_SIZE(slow));
	f->ch0_delay_ms = 700;
	f->bump_from = 1;
	f->bump_to = UINT_MAX;
	t = ktime_get();
	KUNIT_EXPECT_EQ(test, fake_bind(f), -ETIMEDOUT);
	KUNIT_EXPECT_GE(test, ktime_ms_delta(ktime_get(), t), 30000);
	KUNIT_EXPECT_EQ(test, f->hdr_reads, 2);
	KUNIT_EXPECT_EQ(test, ch_cnt(f->core->ch0, OBMF_CH_TIMEOUTS), 0);
	/* the bind's own line, with the layout word */
	KUNIT_EXPECT_EQ(test,
			test_log_lines(test, log,
				       "discovery failed" FAKE_LAYOUT
				       ": -ETIMEDOUT"),
			1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "discovery failed"), 1);
}

/*
 * The bind line of device @name after its start, "OBMF-ICP 1.0 device
 * '<name>'" and the layout word, which the case checks; all of @buf if
 * the start differs
 */
static const char *info_tail(struct kunit *test, const char *buf,
			     const char *name)
{
	char head[OBMF_INFO_LEN];
	int n = scnprintf(head, sizeof(head), "OBMF-ICP 1.0 device '%s'%s",
			  name, FAKE_LAYOUT);

	KUNIT_EXPECT_EQ(test, strncmp(buf, head, n), 0);
	return strncmp(buf, head, n) ? buf : buf + n;
}

/*
 * The line of a bound device: the protocol, its version in BCD, the device
 * name and each channel in order, with its kind, number and name; a channel
 * with no function device is marked, one of a type with no kind named gives
 * the type, one left out is not listed. Expected: one "channel 2: not
 * enabled, ignored" warning.
 */
static void obmf_test_info_line(struct kunit *test)
{
	/* the line after the device name and the layout word */
	static const char *const tails[] = {
		": I2C ch1 'i2c-0', serial ch2 'uart\xc3\xa9', GPIO ch3 ''",
		": GPIO ch1 'gpio', serial ch2 '', type 0xf8 ch3 'oem' (no driver)",
	};
	static const struct test_chan kit[] = {
		{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, "I2C", 516, 0,
		  2 },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "UART", 516 },
	};
	static const struct test_chan gap[] = {
		{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, "I2C", 516, 0,
		  2 },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "off", 516,
		  FAKE_OFF_ENABLE },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "UART", 516 },
	};
	static const struct test_chan bare[] = {
		{ OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER, "gpio", 516 },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_SYMMETRIC, NULL, 516 },
		{ 0xf8, OBMF_ROLE_PRODUCER, "oem", 516 },
	};
	char buf[OBMF_INFO_LEN];
	const char *tail;
	struct obmf_fake *f;

	f = fake_create(test, FAKE_MAX_MSG, 0);
	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	obmf_core_info(f->core, buf);
	tail = info_tail(test, buf, "obmf-test");
	KUNIT_EXPECT_STREQ(test, tail, tails[0]);

	/* I2C on channel 1 and a UART on channel 2 */
	f = fake_create(test, FAKE_MAX_MSG, 0);
	fake_layout(f, kit, ARRAY_SIZE(kit));
	memcpy(f->mem + 6, "OpenSMA\0\0", 9);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	obmf_core_info(f->core, buf);
	KUNIT_EXPECT_STREQ(test, buf,
			   "OBMF-ICP 1.0 device 'OpenSMA'" FAKE_LAYOUT
			   ": I2C ch1 'I2C', serial ch2 'UART'");

	f = fake_create(test, FAKE_MAX_MSG, 0);
	fake_layout(f, gap, ARRAY_SIZE(gap));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	obmf_core_info(f->core, buf);
	KUNIT_EXPECT_STREQ(test, buf,
			   "OBMF-ICP 1.0 device 'obmf-test'" FAKE_LAYOUT
			   ": I2C ch1 'I2C', serial ch3 'UART'");

	f = fake_create(test, FAKE_MAX_MSG, 0);
	fake_layout(f, bare, 1);
	f->mem[0] = 0x12;
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	obmf_core_info(f->core, buf);
	KUNIT_EXPECT_STREQ(test, buf,
			   "OBMF-ICP 1.12 device 'obmf-test'" FAKE_LAYOUT
			   ": GPIO ch1 'gpio'");

	f = fake_create(test, FAKE_MAX_MSG, 0);
	fake_layout(f, bare, ARRAY_SIZE(bare));
	memset(f->mem + 6, 0, 32);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	obmf_core_info(f->core, buf);
	tail = info_tail(test, buf, "");
	KUNIT_EXPECT_STREQ(test, tail, tails[1]);
}

/*
 * The lines one GPIO Get and one Set carry, from the channel's limits: a
 * Get takes 1 + 2N payload bytes each way, a Set 1 + 2N out (OBMF-ICP
 * 1.0.0, 5.4, Tables 18 and 19). A limit with no room for a line gives 0;
 * outputs are not read; other types keep 0.
 */
static void obmf_test_gpio_quirks(struct kunit *test)
{
	static const struct test_chan c[] = {
		{ OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER, "big", 516 },
		{ OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER, "small", 8 },
		/* one byte short of a line's 3 in either layout */
		{ OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER, "none",
		  FAKE_LIMIT_HDR + 2 },
		{ OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER, "resp", 516 },
		{ OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER, "req", 516 },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "uart", 516 },
	};
	/*
	 * the 1.0.0 limits read as counting the 4-byte message header (the
	 * 1.0.0 text does not say), Errata 1's do not count it
	 */
	static const u16 want_100[][2] = {
		{ 255, 255 }, { 1, 1 }, { 0, 0 },
		{ 3, 255 },   { 2, 2 }, { 0, 0 },
	};
	static const u16 want_e1[][2] = {
		{ 255, 255 }, { 3, 3 }, { 0, 0 },
		{ 5, 255 },   { 4, 4 }, { 0, 0 },
	};
	const u16(*want)[2] =
		IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0) ? want_100 : want_e1;
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	const struct obmf_channel_quirks *q;
	int i;

	fake_layout(f, c, ARRAY_SIZE(c));
	put_unaligned_le16(11, f->mem + fake_ch_off(f, 4) + FAKE_CH_MAX_RESP);
	put_unaligned_le16(9, f->mem + fake_ch_off(f, 5) + FAKE_CH_MAX_REQ);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	for (i = 0; i < ARRAY_SIZE(c); i++) {
		q = &chan(f, i + 1)->info.quirks;
		KUNIT_EXPECT_EQ_MSG(test, q->gpio_per_get, want[i][0],
				    "channel %d", i + 1);
		KUNIT_EXPECT_EQ_MSG(test, q->gpio_per_set, want[i][1],
				    "channel %d", i + 1);
	}
}

#define INFO_CH(sep, n) sep "serial ch" #n " 'abcdefghijklmnop'"

/*
 * Twenty channels: the line lists those that fit and counts the others. A
 * device name that leaves room for the sixth channel to the last byte,
 * whatever the layout word's length, then one a byte longer, which does
 * not
 */
static void obmf_test_info_many(struct kunit *test)
{
	static const char abc[] = "abcdefghijklmnopqrstuvwxyz012345";
	/* the line's room: OBMF_INFO_LEN less " and 255 more" and a NUL */
	const size_t room = OBMF_INFO_LEN - sizeof(" and 255 more") - 1;
	const size_t chs = 6 * strlen(INFO_CH(", ", 1));
	const size_t name = room - chs - strlen(INFO_DEV(""));
	struct test_chan c[20];
	char buf[OBMF_INFO_LEN], want[OBMF_INFO_LEN + 64];
	struct obmf_fake *f;
	int i, k, len, n = 0;

	KUNIT_ASSERT_LT(test, name, 31);
	for (i = 0; i < ARRAY_SIZE(c); i++)
		c[i] = (struct test_chan){ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER,
					   "abcdefghijklmnop", 516 };
	for (k = 0; k < 2; k++) {
		f = fake_create(test, FAKE_MAX_MSG, 0);
		fake_layout(f, c, ARRAY_SIZE(c));
		memset(f->mem + 6, 0, 32);
		memcpy(f->mem + 6, abc, name + k);
		KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
		obmf_core_info(f->core, buf);
		len = scnprintf(want, sizeof(want),
				"OBMF-ICP 1.0 device '%.*s'%s", (int)(name + k),
				abc, FAKE_LAYOUT);
		for (i = 1; i <= 6 - k; i++)
			len += scnprintf(want + len, sizeof(want) - len,
					 "%s serial ch%d 'abcdefghijklmnop'",
					 i == 1 ? ":" : ",", i);
		scnprintf(want + len, sizeof(want) - len, " and %d more",
			  14 + k);
		KUNIT_EXPECT_STREQ(test, buf, want);
	}
	for (i = 1; i < OBMF_NR_CHANNELS; i++)
		n += !!f->core->chans[i];
	KUNIT_EXPECT_EQ(test, n, ARRAY_SIZE(c));
}

/*
 * Each channel type has its kind in the line; type 0 and the first type
 * past the last kind give the type
 */
static void obmf_test_info_kinds(struct kunit *test)
{
	/* the line after the device name and the layout word */
	static const char *const tails[] = {
		": type 0x00 ch1 '' (no driver), MMIO ch2 '', I2C-target ch3 '' (no driver), I3C ch4 '' (no driver), IPMI ch5 '' (no driver), SPI ch6 '', IO ch7 '' (no driver)",
		": memory ch1 '' (no driver), TPM ch2 '' (no driver), RTC ch3 '' (no driver), type 0x0d ch4 '' (no driver)",
	};
	static const struct test_chan one[] = {
		{ OBMF_TYPE_CONFIG, OBMF_ROLE_PRODUCER, NULL, 516 },
		{ OBMF_TYPE_MMIO, OBMF_ROLE_PRODUCER, NULL, 516 },
		{ OBMF_TYPE_I2C_TARGET, OBMF_ROLE_PRODUCER, NULL, 516 },
		{ OBMF_TYPE_I3C, OBMF_ROLE_PRODUCER, NULL, 516 },
		{ OBMF_TYPE_IPMI, OBMF_ROLE_PRODUCER, NULL, 516 },
		{ OBMF_TYPE_SPI, OBMF_ROLE_PRODUCER, NULL, 516, 0, 20 },
		{ OBMF_TYPE_IO, OBMF_ROLE_PRODUCER, NULL, 516 },
	};
	static const struct test_chan two[] = {
		{ OBMF_TYPE_MEMDEV, OBMF_ROLE_PRODUCER, NULL, 516 },
		{ OBMF_TYPE_TPM, OBMF_ROLE_PRODUCER, NULL, 516 },
		{ OBMF_TYPE_RTC, OBMF_ROLE_PRODUCER, NULL, 516 },
		{ OBMF_TYPE_RTC + 1, OBMF_ROLE_PRODUCER, NULL, 516 },
	};
	char buf[OBMF_INFO_LEN];
	const char *tail;
	struct obmf_fake *f;

	f = fake_create(test, FAKE_MAX_MSG, 0);
	fake_layout(f, one, ARRAY_SIZE(one));
	memset(f->mem + 6, 0, 32);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	obmf_core_info(f->core, buf);
	tail = info_tail(test, buf, "");
	KUNIT_EXPECT_STREQ(test, tail, tails[0]);

	f = fake_create(test, FAKE_MAX_MSG, 0);
	fake_layout(f, two, ARRAY_SIZE(two));
	memset(f->mem + 6, 0, 32);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	obmf_core_info(f->core, buf);
	tail = info_tail(test, buf, "");
	KUNIT_EXPECT_STREQ(test, tail, tails[1]);
}

/*
 * The two register layouts as the texts give them, typed from the tables
 * and never taken from <linux/usb/obmf.h>, for the rows that check the
 * driver's layout: OBMF-ICP 1.0.0, 5.15, Tables 64, 65 and 77, and
 * OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026), Issue 6 (Table 64), Issue 7 (Table 65)
 * and Issue 2 (Table 77)
 */
struct lay_lit {
	const char *word;
	/* a field that is not there: 0 bytes where the next begins */
	u8 ch0_reserved, ch0_reserved_len;
	u8 config_status, config_status_len;
	u8 config_control, config_control_len;
	u8 vendor, table;
	u8 ch_reserved, ch_reserved_len;
	u8 status, status_len, control, control_len;
	u8 spec_status, spec_control, max_req, max_resp;
	u8 reserved, reserved_len, config_size, hdr_len;
	/* the bytes a payload limit counts beyond the payload */
	u8 limit_hdr;
	/* a GPIO configuration entry, Table 77 */
	u8 gpio_align, gpio_align_len, gpio_bias_strength, gpio_drive_strength;
	u8 gpio_slew_rate, gpio_debounce, gpio_reserved, gpio_reserved_len;
};

static const struct lay_lit lay_v100 = {
	.word = "1.0.0",
	/* Table 64: "0x27 CONFIG_STATUS 1B", "0x28 VENDOR_CONFIGURATION_OFFSET 4B" */
	.ch0_reserved = 0x27,
	.ch0_reserved_len = 0,
	.config_status = 0x27,
	.config_status_len = 1,
	/* no reserved byte before CONFIG_STATUS, no CONFIG_CONTROL */
	.config_control = 0x28,
	.config_control_len = 0,
	.vendor = 0x28,
	/* Table 64: "0x2C ... Nth CHANNEL_OFFSET" at 0x2C + 4 * (N - 1) */
	.table = 0x2c,
	/* Table 65: CHANNEL_STATUS 0x13 to CONFIGURATION_DATA 0x20 */
	.ch_reserved = 0x13,
	.ch_reserved_len = 0,
	.status = 0x13,
	.status_len = 1,
	.control = 0x14,
	.control_len = 1,
	.spec_status = 0x15,
	.spec_control = 0x16,
	.max_req = 0x17,
	.max_resp = 0x19,
	.reserved = 0x1b,
	.reserved_len = 1,
	.config_size = 0x1c,
	.hdr_len = 0x20,
	/* not stated by the text: the reading the 1.0.0 build keeps */
	.limit_hdr = 4,
	/* Table 77: "0x27 GPIO_BIAS_PULL_STRENGTH 2B" ... "0x2F RESERVED 3B" */
	.gpio_align = 0x27,
	.gpio_align_len = 0,
	.gpio_bias_strength = 0x27,
	.gpio_drive_strength = 0x29,
	.gpio_slew_rate = 0x2b,
	.gpio_debounce = 0x2d,
	.gpio_reserved = 0x2f,
	.gpio_reserved_len = 3,
};

static const struct lay_lit lay_e1 = {
	.word = "errata1",
	/* Issue 6: "0x27 RESERVED 1B", "0x28 CONFIG_STATUS 2B" */
	.ch0_reserved = 0x27,
	.ch0_reserved_len = 1,
	.config_status = 0x28,
	.config_status_len = 2,
	/* Issue 6: "0x2A CONFIG_CONTROL 2B" */
	.config_control = 0x2a,
	.config_control_len = 2,
	/* Issue 6: "0x2C VENDOR_CONFIGURATION_OFFSET 4B", "0x30 CHANNEL_OFFSET" */
	.vendor = 0x2c,
	.table = 0x30,
	/* Issue 7: "0x13 RESERVED 1B", "0x14 CHANNEL_STATUS 2B" */
	.ch_reserved = 0x13,
	.ch_reserved_len = 1,
	.status = 0x14,
	.status_len = 2,
	/* Issue 7: "0x16 CHANNEL_CONTROL 2B" */
	.control = 0x16,
	.control_len = 2,
	/* Issue 7: 0x18, 0x19, "0x1A MAX_REQUEST_PAYLOAD_SIZE", 0x1C */
	.spec_status = 0x18,
	.spec_control = 0x19,
	.max_req = 0x1a,
	.max_resp = 0x1c,
	/* Issue 7: "0x1E RESERVED 2B", "0x20 CONFIG_SIZE", "0x24 CONFIGURATION_DATA" */
	.reserved = 0x1e,
	.reserved_len = 2,
	.config_size = 0x20,
	.hdr_len = 0x24,
	/* Issue 7: "The 4-byte OBMF-ICP Message header (Table 3) is not included" */
	.limit_hdr = 0,
	/* Issue 2: "0x27 RESERVED 1B", "0x28 GPIO_BIAS_PULL_STRENGTH 2B" ... */
	.gpio_align = 0x27,
	.gpio_align_len = 1,
	.gpio_bias_strength = 0x28,
	.gpio_drive_strength = 0x2a,
	.gpio_slew_rate = 0x2c,
	.gpio_debounce = 0x2e,
	/* Issue 2: "0x30 RESERVED 2B" */
	.gpio_reserved = 0x30,
	.gpio_reserved_len = 2,
};

/* The layout this build is for, and the other one */
static const struct lay_lit *lay_built(void)
{
	return IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0) ? &lay_v100 : &lay_e1;
}

static const struct lay_lit *lay_other(void)
{
	return IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0) ? &lay_e1 : &lay_v100;
}

/* One channel of a layout image; @nr 0 leaves its table entry 0 */
struct lay_ch {
	u8 nr;
	u8 type;
	u8 role;
	u8 status;
	u8 control;
	u16 max_req;
	u16 max_resp;
	const u8 *config;
	u32 config_len;
};

/* Channel @nr's header offset, from @l's table */
static u32 lay_off(struct obmf_fake *f, const struct lay_lit *l, int nr)
{
	return get_unaligned_le32(f->mem + l->table + 4 * (nr - 1));
}

/*
 * Channel 0 with a table of @n entries and the headers of @c at @l's
 * offsets: from @first, or right after the table, 4-byte aligned, when
 * @first is 0 (the image the gadget function f_obmf builds). Device
 * "sl", version 1.0.
 */
static void lay_image(struct obmf_fake *f, const struct lay_lit *l, int n,
		      const struct lay_ch *c, int nc, u32 first)
{
	u32 off = first ?: ALIGN(l->table + 4 * n, 4);
	u8 *m = f->mem, *h;
	int i;

	f->lay = true;
	f->lay_table = l->table;
	f->lay_status = l->status;
	f->lay_control = l->control;
	memset(m, 0, f->mem_len);
	m[1] = 0x01;
	memcpy(m + 6, "sl", 2);
	m[0x26] = n;
	for (i = 0; i < nc; i++) {
		if (!c[i].nr)
			continue;
		KUNIT_ASSERT_LE(f->test, off + l->hdr_len + c[i].config_len,
				f->mem_len);
		put_unaligned_le32(off, m + l->table + 4 * (c[i].nr - 1));
		h = m + off;
		h[0] = c[i].type;
		h[1] = c[i].nr;
		memcpy(h + 2, "sl-ch", 5);
		h[0x12] = c[i].role;
		h[l->status] = c[i].status;
		h[l->control] = c[i].control;
		/*
		 * Errata 1 (3 Dec 2026), Issue 7: the runtime configuration
		 * available, as the gadget function f_obmf reports it, and a
		 * channel given on with CHANNEL_ENABLE reads CHANNEL_ENABLED
		 */
		if (l->status_len == 2)
			h[l->status + 1] =
				(OBMF_CH_STATUS_RUNTIME_SUPPORTED |
				 (c[i].control & OBMF_CH_CONTROL_ENABLE ?
					  OBMF_CH_STATUS_ENABLED :
					  0)) >>
				8;
		put_unaligned_le16(c[i].max_req, h + l->max_req);
		put_unaligned_le16(c[i].max_resp, h + l->max_resp);
		put_unaligned_le32(c[i].config_len, h + l->config_size);
		if (c[i].config_len)
			memcpy(h + l->hdr_len, c[i].config, c[i].config_len);
		off += ALIGN(l->hdr_len + c[i].config_len, 4);
	}
}

/* HEALTH_STATUS 1 (OK) and CONFIGURATION_VALID, in either layout */
#define LAY_OK (0x01 | BIT(5))

/*
 * Each register name of the build's layout has the place and the width
 * the text gives it; the suite's layout line names the build, for the
 * scorer of the run
 */
static void obmf_test_layout_names(struct kunit *test)
{
	const struct lay_lit *l = lay_built();

	kunit_info(test, "obmf layout: %s table %#x control %#x\n", l->word,
		   OBMF_CH0_TABLE, OBMF_CH_CONTROL);
	KUNIT_EXPECT_EQ(test, sizeof(struct obmf_ch0_prefix), l->ch0_reserved);
	KUNIT_EXPECT_EQ(test, OBMF_CH0_RESERVED_LEN, l->ch0_reserved_len);
	KUNIT_EXPECT_EQ(test, OBMF_CH0_CONFIG_STATUS, l->config_status);
	KUNIT_EXPECT_EQ(test, OBMF_CH0_CONFIG_STATUS_LEN, l->config_status_len);
	KUNIT_EXPECT_EQ(test, OBMF_CH0_CONFIG_CONTROL, l->config_control);
	KUNIT_EXPECT_EQ(test, OBMF_CH0_CONFIG_CONTROL_LEN,
			l->config_control_len);
	KUNIT_EXPECT_EQ(test, OBMF_CH0_VENDOR_CONFIG, l->vendor);
	KUNIT_EXPECT_EQ(test, OBMF_CH0_TABLE, l->table);
	KUNIT_EXPECT_EQ(test, sizeof(struct obmf_ch_prefix), l->ch_reserved);
	KUNIT_EXPECT_EQ(test, OBMF_CH_PREFIX_RESERVED_LEN, l->ch_reserved_len);
	KUNIT_EXPECT_EQ(test, OBMF_CH_STATUS, l->status);
	KUNIT_EXPECT_EQ(test, OBMF_CH_STATUS_LEN, l->status_len);
	KUNIT_EXPECT_EQ(test, OBMF_CH_CONTROL, l->control);
	KUNIT_EXPECT_EQ(test, OBMF_CH_CONTROL_LEN, l->control_len);
	KUNIT_EXPECT_EQ(test, OBMF_CH_SPECIFIC_STATUS, l->spec_status);
	KUNIT_EXPECT_EQ(test, OBMF_CH_SPECIFIC_CONTROL, l->spec_control);
	KUNIT_EXPECT_EQ(test, OBMF_CH_MAX_REQUEST, l->max_req);
	KUNIT_EXPECT_EQ(test, OBMF_CH_MAX_RESPONSE, l->max_resp);
	KUNIT_EXPECT_EQ(test, OBMF_CH_RESERVED, l->reserved);
	KUNIT_EXPECT_EQ(test, OBMF_CH_RESERVED_LEN, l->reserved_len);
	KUNIT_EXPECT_EQ(test, OBMF_CH_CONFIG_SIZE, l->config_size);
	KUNIT_EXPECT_EQ(test, OBMF_CH_HDR_LEN, l->hdr_len);
	KUNIT_EXPECT_EQ(test, OBMF_LIMIT_HDR, l->limit_hdr);
}

/*
 * A GPIO configuration entry of the build's layout has each field where
 * the text puts it; those before GPIO_BIAS_PULL_STRENGTH do not move
 */
static void obmf_test_layout_gpio(struct kunit *test)
{
	const struct lay_lit *l = lay_built();
	const struct obmf_gpio_cfg_entry *e = NULL;

	KUNIT_EXPECT_EQ(test, offsetof(typeof(*e), line.name), 0x02);
	KUNIT_EXPECT_EQ(test, offsetof(typeof(*e), line.direction), 0x22);
	KUNIT_EXPECT_EQ(test, offsetof(typeof(*e), line.default_output), 0x23);
	KUNIT_EXPECT_EQ(test, offsetof(typeof(*e), line.drive), 0x24);
	KUNIT_EXPECT_EQ(test, offsetof(typeof(*e), line.persist), 0x25);
	KUNIT_EXPECT_EQ(test, offsetof(typeof(*e), line.bias), 0x26);
	KUNIT_EXPECT_EQ(test, offsetof(typeof(*e), line.bias) + 1,
			l->gpio_align);
	KUNIT_EXPECT_EQ(test, OBMF_GPIO_ALIGN_LEN, l->gpio_align_len);
	KUNIT_EXPECT_EQ(test, offsetof(typeof(*e), line.bias_strength),
			l->gpio_bias_strength);
	KUNIT_EXPECT_EQ(test, offsetof(typeof(*e), line.drive_strength),
			l->gpio_drive_strength);
	KUNIT_EXPECT_EQ(test, offsetof(typeof(*e), line.slew_rate),
			l->gpio_slew_rate);
	KUNIT_EXPECT_EQ(test, offsetof(typeof(*e), line.debounce),
			l->gpio_debounce);
	KUNIT_EXPECT_EQ(test, offsetof(typeof(*e), reserved), l->gpio_reserved);
	KUNIT_EXPECT_EQ(test, sizeof(e->reserved), l->gpio_reserved_len);
	/* Table 76: "entry i starts at 0x02 + 0x32*i" */
	KUNIT_EXPECT_EQ(test, sizeof(*e), 0x32);
}

/* The channel 0 reads of @len bytes at @addr */
static int lay_reads(struct obmf_fake *f, u32 addr, u16 len)
{
	struct fake_rec *r;
	int i = -1, n = 0;

	while ((i = fake_find(f, i + 1, FAKE_SEND, 0, 0)) >= 0) {
		r = &f->log[i];
		n += r->msg[4] == FAKE_SHORT_READ &&
		     get_unaligned_le32(r->msg + 6) == addr &&
		     get_unaligned_le16(r->msg + 10) == len;
	}
	return n;
}

/* Channel 0 write @k (from 0): its address and its data, @len bytes */
static const u8 *lay_write(struct obmf_fake *f, int k, u32 *addr, size_t *len)
{
	struct fake_rec *r;
	int i = -1;

	while ((i = fake_find(f, i + 1, FAKE_SEND, 0, 0)) >= 0) {
		r = &f->log[i];
		if (r->msg[4] != FAKE_SHORT_WRITE || k--)
			continue;
		*addr = get_unaligned_le32(r->msg + 6);
		*len = r->len - OBMF_HDR_LEN - 6;
		return r->msg + 10;
	}
	KUNIT_FAIL(f->test, "no channel 0 write");
	*addr = 0;
	*len = 0;
	return NULL;
}

/* I2C configuration, Table 79: 100 kHz, bus recovery */
static const u8 lay_i2c_cfg[] = { 0x00, 0x01 };

/*
 * The payload limits read at the text's offsets, under the build's rule:
 * a request of the request limit less the bytes it counts beyond the
 * payload goes out, one byte more does not; a limit of the type's head
 * and those bytes binds, one byte less ignores the channel, either way.
 * The receive buffer holds the response limit and those bytes.
 */
static void obmf_test_layout_limits(struct kunit *test)
{
	const struct lay_lit *l = lay_built();
	/* the least payload of a type with no head of its own: one byte */
	const u16 least = 1 + l->limit_hdr;
	const struct lay_ch c[] = {
		{ 1, OBMF_TYPE_IPMI, OBMF_ROLE_PRODUCER, LAY_OK, 0x01, 0x40,
		  0x48 },
		{ 2, OBMF_TYPE_IPMI, OBMF_ROLE_PRODUCER, LAY_OK, 0x01, least,
		  least },
		{ 3, OBMF_TYPE_IPMI, OBMF_ROLE_PRODUCER, LAY_OK, 0x01,
		  least - 1, least },
		{ 4, OBMF_TYPE_IPMI, OBMF_ROLE_PRODUCER, LAY_OK, 0x01, least,
		  least - 1 },
	};
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	const size_t max = 0x40 - l->limit_hdr;
	u8 req[0x40] = {}, resp[16];
	struct obmf_channel *ch;
	size_t rlen;
	int n;

	KUNIT_ASSERT_GE(test, least, 1);
	lay_image(f, l, ARRAY_SIZE(c), c, ARRAY_SIZE(c), 0);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	ch = chan(f, 1);
	KUNIT_EXPECT_EQ(test, ch->info.max_req, max);
	KUNIT_EXPECT_EQ(test, ch->info.max_resp, 0x48 - l->limit_hdr);
	KUNIT_EXPECT_EQ(test, ch->rx_cap, 0x48 + l->limit_hdr);
	/* the command byte and max - 2, max - 1, max bytes of data */
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 0x01, req, max - 2, resp,
					sizeof(resp), &rlen, 0),
			0);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 0x01, req, max - 1, resp,
					sizeof(resp), &rlen, 0),
			0);
	n = READ_ONCE(f->sends);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 0x01, req, max, resp, sizeof(resp),
					&rlen, 0),
			-EMSGSIZE);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), n);
	KUNIT_EXPECT_NOT_NULL(test, f->core->chans[2]);
	KUNIT_EXPECT_NULL(test, f->core->chans[3]);
	KUNIT_EXPECT_NULL(test, f->core->chans[4]);
}

/* The build's layout in the bind line, after the device name */
static void obmf_test_layout_bind_line(struct kunit *test)
{
	const struct lay_lit *l = lay_built();
	const struct lay_ch c = { 1,
				  OBMF_TYPE_I2C_CONTROLLER,
				  OBMF_ROLE_PRODUCER,
				  LAY_OK,
				  0x01,
				  0x40,
				  0x48,
				  lay_i2c_cfg,
				  sizeof(lay_i2c_cfg) };
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	char buf[OBMF_INFO_LEN], want[OBMF_INFO_LEN];

	lay_image(f, l, 1, &c, 1, 0);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	obmf_core_info(f->core, buf);
	snprintf(want, sizeof(want),
		 "OBMF-ICP 1.0 device 'sl' (layout %s): I2C ch1 'sl-ch'",
		 l->word);
	KUNIT_EXPECT_STREQ(test, buf, want);
}

/*
 * The build's layout in the line of a failed discovery: channel 1's
 * header offset lies past the device's space, which refuses the read
 */
static void obmf_test_layout_failed_line(struct kunit *test)
{
	const struct lay_lit *l = lay_built();
	const struct lay_ch c = { 1,
				  OBMF_TYPE_I2C_CONTROLLER,
				  OBMF_ROLE_PRODUCER,
				  LAY_OK,
				  0x01,
				  0x40,
				  0x48,
				  lay_i2c_cfg,
				  sizeof(lay_i2c_cfg) };
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct test_log *log = test_log_case(test, f->tp.dev);
	char want[64];

	lay_image(f, l, 1, &c, 1, 0);
	put_unaligned_le32(f->mem_len, f->mem + l->table);
	KUNIT_EXPECT_EQ(test, fake_bind(f), -EIO);
	snprintf(want, sizeof(want), "discovery failed (layout %s): -EIO",
		 l->word);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, want), 1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "discovery failed"), 1);
}

static struct kunit_case obmf_ctrl_cases[] = {
	KUNIT_CASE(obmf_test_discover),
	KUNIT_CASE(obmf_test_ch0_read_least),
	KUNIT_CASE(obmf_test_ch_regs),
	KUNIT_CASE(obmf_test_request_status),
	KUNIT_CASE(obmf_test_discover_version),
	KUNIT_CASE(obmf_test_discover_names),
	KUNIT_CASE(obmf_test_discover_specific_status),
	KUNIT_CASE(obmf_test_discover_checks),
	KUNIT_CASE(obmf_test_discover_wrap),
	KUNIT_CASE(obmf_test_discover_unusable),
	KUNIT_CASE(obmf_test_discover_consumer_disabled_kept),
	KUNIT_CASE(obmf_test_discover_enabled),
	KUNIT_CASE(obmf_test_discover_fatal),
	KUNIT_CASE(obmf_test_discover_sizes),
	KUNIT_CASE(obmf_test_gpio_quirks),
	KUNIT_CASE(obmf_test_discover_enodev),
	KUNIT_CASE(obmf_test_info_line),
	KUNIT_CASE(obmf_test_info_many),
	KUNIT_CASE(obmf_test_info_kinds),
	KUNIT_CASE_SLOW(obmf_test_probe_drain),
	KUNIT_CASE_SLOW(obmf_test_probe_drain_quiet),
	KUNIT_CASE_SLOW(obmf_test_probe_drain_early),
	KUNIT_CASE_SLOW(obmf_test_discover_timeout_once),
	KUNIT_CASE(obmf_test_discover_status_once),
	KUNIT_CASE_SLOW(obmf_test_discover_timeout_always),
	KUNIT_CASE_SLOW(obmf_test_discover_late_ends),
	KUNIT_CASE_SLOW(obmf_test_discover_header_changes),
	KUNIT_CASE_SLOW(obmf_test_discover_ch0_settled),
	KUNIT_CASE_SLOW(obmf_test_discover_stale_reply),
	KUNIT_CASE_SLOW(obmf_test_discover_budget),
	KUNIT_CASE(obmf_test_discover_unbind),
	KUNIT_CASE(obmf_test_discover_suspend),
	KUNIT_CASE(obmf_test_discover_settle_ends),
	KUNIT_CASE(obmf_test_discover_fail_release),
	KUNIT_CASE(obmf_test_discover_fail_unbind),
	KUNIT_CASE(obmf_test_discover_fail_rebind),
	KUNIT_CASE(obmf_test_discover_suspend_fail),
	KUNIT_CASE(obmf_test_layout_names),
	KUNIT_CASE(obmf_test_layout_gpio),
	KUNIT_CASE(obmf_test_layout_limits),
	KUNIT_CASE(obmf_test_layout_bind_line),
	KUNIT_CASE(obmf_test_layout_failed_line),
	{}
};

static struct kunit_suite obmf_ctrl_suite = {
	.name = "obmf-ctrl",
	.test_cases = obmf_ctrl_cases,
};

/* Function devices */

static bool dbg_has(struct dentry *dir, const char *name)
{
	struct dentry *d = debugfs_lookup(name, dir);

	dput(d);
	return !IS_ERR_OR_NULL(d);
}

/*
 * The interface's counters, channel 0's, and a directory for each channel
 * with a function device only; all gone after unbind
 */
static void obmf_test_debugfs(struct kunit *test)
{
	static const char *const if_files[] = {
		"rx_messages",	 "tx_messages", "rx_malformed",
		"rx_no_channel", "rx_early",	"rx_urb_errors",
		"tx_urb_errors", "stalls",	"fatal_errors",
	};
	static const char *const ch_files[] = {
		"tx_requests",	   "rx_responses",	 "rx_late",
		"timeouts",	   "status_errors",	 "protocol_errors",
		"tx_errors",	   "rx_device_requests", "tx_answers",
		"default_answers", "rx_dropped",	 "rx_replaced",
		"dreq_max_depth",  "reset_discarded",	 "held_refused",
		"channel_resets",  "reset_dropped",	 "switch_deferred",
		"device_switched", "own_reset_pending",	 "own_apply_pending",
	};
	static const char *const ev_files[] = {
		"transport_failed",
		"in_stalled",
		"out_stalled",
		"in_clear_halt_failed",
		"out_clear_halt_failed",
		"in_overflow",
		"no_response",
		"device_error",
		"bad_response",
		"rx_short",
		"rx_size_over_transfer",
		"rx_trailing_bytes",
		"rx_unknown_channel",
		"bad_device_request",
		"answer_not_sent",
		"channel_health",
		"device_request_queue_full",
		"device_request_too_large",
		"channel_held",
		"channel_reset",
		"channel_reset_failed",
		"mmio_no_head",
		"early_unanswered",
		"int_in_response",
		"int_in_unexpected",
		"tx_dropped",
		"gpio_set_failed",
		"gpio_irq_config_failed",
		"gpio_irq_unused",
		"memdev_refused",
		"memdev_not_ready",
		"switch_failed",
		"memdev_no_image",
		"i2c_scl_held",
		"i2c_device_recovers",
		"i2c_recovered",
		"i2c_recovery_failed",
		"i2c_recovery_no_result",
		"mmio_disc_not_ready",
		"mmio_disc_size_error",
		"mmio_partial",
		"mmio_device_write",
		"mmio_device_refused",
	};
	static const char *const ch_dirs[] = { "ch0", "ch1", "ch2", "ch3" };
	struct test_chan c[ARRAY_SIZE(disc_chans) + 1];
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct dentry *dir, *root, *ev;
	int i, k;

	if (!IS_ENABLED(CONFIG_DEBUG_FS))
		kunit_skip(test, "needs CONFIG_DEBUG_FS");
	memcpy(c, disc_chans, sizeof(disc_chans));
	c[ARRAY_SIZE(disc_chans)] =
		(struct test_chan){ 0xf8, OBMF_ROLE_PRODUCER, "oem", 516 };
	fake_layout(f, c, ARRAY_SIZE(c));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	dir = f->core->dbg;
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dir);
	for (i = 0; i < ARRAY_SIZE(if_files); i++)
		KUNIT_EXPECT_TRUE_MSG(test, dbg_has(dir, if_files[i]), "%s",
				      if_files[i]);
	ev = debugfs_lookup("events", dir);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ev);
	KUNIT_EXPECT_EQ(test, (int)ARRAY_SIZE(ev_files), OBMF_EV_NR);
	for (i = 0; i < ARRAY_SIZE(ev_files); i++)
		KUNIT_EXPECT_TRUE_MSG(test, dbg_has(ev, ev_files[i]),
				      "events/%s", ev_files[i]);
	dput(ev);
	for (k = 0; k < ARRAY_SIZE(ch_dirs); k++) {
		struct dentry *ch = debugfs_lookup(ch_dirs[k], dir);

		KUNIT_ASSERT_NOT_ERR_OR_NULL_MSG(test, ch, "%s", ch_dirs[k]);
		for (i = 0; i < ARRAY_SIZE(ch_files); i++)
			KUNIT_EXPECT_TRUE_MSG(test, dbg_has(ch, ch_files[i]),
					      "%s/%s", ch_dirs[k], ch_files[i]);
		dput(ch);
	}
	KUNIT_EXPECT_FALSE(test, dbg_has(dir, "ch4"));

	root = dget(dir->d_parent);
	KUNIT_EXPECT_TRUE(test, dbg_has(root, dev_name(f->tp.dev)));
	fake_unbind(f);
	KUNIT_EXPECT_FALSE(test, dbg_has(root, dev_name(f->tp.dev)));
	dput(root);
}

/*
 * A label is "<device name>_<channel name>", the device name cut on a UTF-8
 * boundary to fit; with no device name the channel name, with no channel
 * name the function device's name. Expected, from i2c-obmf: its "no device
 * name" and "no channel name" warnings for the same labels.
 */
static void obmf_test_labels(struct kunit *test)
{
	static const struct test_chan c[] = {
		{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, "x", 516, 0,
		  2 },
		{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, NULL, 516, 0,
		  2 },
	};
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct obmf_fdev *fdev;
	char buf[48];

	fake_layout(f, c, ARRAY_SIZE(c));
	memset(f->mem + 6, 0, 32);
	memcpy(f->mem + 6, "abc\xc3\xa9", 5);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	fdev = chan(f, 1)->fdev;
	KUNIT_ASSERT_NOT_NULL(test, fdev);
	obmf_fdev_label(fdev, buf, sizeof(buf));
	KUNIT_EXPECT_STREQ(test, buf, "abc\xc3\xa9_x");
	obmf_fdev_label(fdev, buf, 8);
	KUNIT_EXPECT_STREQ(test, buf, "abc\xc3\xa9_x");
	obmf_fdev_label(fdev, buf, 7);
	KUNIT_EXPECT_STREQ(test, buf, "abc_x");
	obmf_fdev_label(fdev, buf, 5);
	KUNIT_EXPECT_STREQ(test, buf, "ab_x");
	fdev = chan(f, 2)->fdev;
	KUNIT_ASSERT_NOT_NULL(test, fdev);
	obmf_fdev_label(fdev, buf, sizeof(buf));
	KUNIT_EXPECT_STREQ(test, buf, dev_name(&fdev->adev.dev));

	f = fake_create(test, FAKE_MAX_MSG, 0);
	fake_layout(f, c, ARRAY_SIZE(c));
	memset(f->mem + 6, 0, 32);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	obmf_fdev_label(chan(f, 1)->fdev, buf, sizeof(buf));
	KUNIT_EXPECT_STREQ(test, buf, "x");
}

/* What the devres case's driver saw */
struct test_devres {
	int probe_ret;
	int req_ret;
	int req_state;
	bool req_unpublished;
};

static struct test_devres *test_devres_seen;

static const struct obmf_fdev_ops test_devres_ops = {};

static void test_devres_request(void *data)
{
	struct obmf_fdev *fdev = data;
	struct test_devres *t = test_devres_seen;
	size_t rlen;
	u8 resp[8];

	t->req_state = obmf_core_state(fdev->ch->core);
	t->req_unpublished = !fdev->ch->ops;
	t->req_ret =
		obmf_request(fdev, 0x01, NULL, 0, resp, sizeof(resp), &rlen, 0);
}

static int test_devres_probe(struct auxiliary_device *adev,
			     const struct auxiliary_device_id *id)
{
	struct obmf_fdev *fdev = container_of(adev, struct obmf_fdev, adev);
	int ret;

	ret = devm_obmf_enable(fdev);
	if (!ret)
		ret = devm_add_action_or_reset(&adev->dev, test_devres_request,
					       fdev);
	if (!ret)
		ret = devm_obmf_publish(fdev, &test_devres_ops);
	test_devres_seen->probe_ret = ret;
	return ret;
}

static struct auxiliary_driver test_devres_driver = {
	.name = "test-devres",
	.probe = test_devres_probe,
	.id_table = test_slow_ids,
};

/*
 * A function driver's devres runs in reverse at unbind:
 * unpublish, then a request the driver booked, answered while the core
 * is UNBINDING, then the transport stops. Neither bind nor unbind writes
 * through channel 0, so no channel is switched on or off. The helpers
 * called with no driver bound fail -EINVAL and book nothing, so a driver
 * binds afterwards.
 */
static void obmf_test_devres_order(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct obmf_fdev *fdev;
	struct test_devres *t;
	int req, stop;

	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);
	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	fdev = chan(f, 1)->fdev;
	KUNIT_ASSERT_NOT_NULL(test, fdev);
	KUNIT_ASSERT_NULL(test, fdev->adev.dev.driver);

	obmf_test_warns(test)
	{
		KUNIT_EXPECT_EQ(test, devm_obmf_enable(fdev), -EINVAL);
		KUNIT_EXPECT_EQ(test, devm_obmf_publish(fdev, &test_devres_ops),
				-EINVAL);
	}
	KUNIT_EXPECT_FALSE(test, chan(f, 1)->bound);

	test_devres_seen = t;
	KUNIT_ASSERT_EQ(test, auxiliary_driver_register(&test_devres_driver),
			0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, test_slow_unregister,
						  &test_devres_driver),
			0);
	KUNIT_EXPECT_EQ(test, t->probe_ret, 0);
	KUNIT_ASSERT_PTR_EQ(test, fdev->adev.dev.driver,
			    &test_devres_driver.driver);
	KUNIT_EXPECT_TRUE(test, chan(f, 1)->bound);
	KUNIT_EXPECT_PTR_EQ(test, chan(f, 1)->ops, &test_devres_ops);

	fake_unbind(f);
	KUNIT_EXPECT_EQ(test, t->req_ret, 0);
	KUNIT_EXPECT_EQ(test, t->req_state, OBMF_UNBINDING);
	KUNIT_EXPECT_TRUE(test, t->req_unpublished);
	req = fake_find(f, 0, FAKE_SEND, 1, 0);
	stop = fake_find(f, 0, FAKE_STOP, -1, -1);
	KUNIT_EXPECT_GE(test, req, 0);
	KUNIT_EXPECT_GT(test, stop, req);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 0);
}

/* Bytes of the send buffer, the reply buffer and the reserve of @ch */
static size_t ch_buf_bytes(struct obmf_channel *ch)
{
	size_t n = 0;
	int i;

	scoped_guard(mutex, &ch->slot.lock) {
		if (ch->tx_buf)
			n += ch->tx_cap;
		if (ch->slot.buf)
			n += ch->slot.cap;
	}
	guard(spinlock_irqsave)(&ch->dreq_lock);
	for (i = 0; i < OBMF_DREQ_RESERVE; i++)
		if (ch->reserve[i])
			n += ch->reserve[i]->cap;
	return n;
}

/* The channels but channel 0 that hold buffers, and their bytes */
static int fake_bufs_held(struct obmf_fake *f, size_t *bytes)
{
	size_t b;
	int i, n = 0;

	*bytes = 0;
	for (i = 1; i < OBMF_NR_CHANNELS; i++) {
		if (!f->core->chans[i])
			continue;
		b = ch_buf_bytes(f->core->chans[i]);
		n += !!b;
		*bytes += b;
	}
	return n;
}

static int test_lazy_probe(struct auxiliary_device *adev,
			   const struct auxiliary_device_id *id)
{
	struct obmf_fdev *fdev = container_of(adev, struct obmf_fdev, adev);
	int ret;

	ret = devm_obmf_enable(fdev);
	if (ret)
		return ret;
	return devm_obmf_publish(fdev, NULL);
}

static struct auxiliary_driver test_lazy_driver = {
	.name = "test-lazy",
	.probe = test_lazy_probe,
	.id_table = test_slow_ids,
};

/* 48 channels of 4 KiB payloads: one I2C, then IPMI, which no driver serves */
#define LAZY_NR 48
#define LAZY_LIMIT (OBMF_HDR_LEN + SZ_4K)

static struct obmf_fake *lazy_setup(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, LAZY_LIMIT, 0);
	struct test_chan *c;
	int i;

	c = kunit_kcalloc(test, LAZY_NR, sizeof(*c), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, c);
	c[0] = (struct test_chan){ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER,
				   "i2c", LAZY_LIMIT };
	for (i = 1; i < LAZY_NR; i++)
		c[i] = (struct test_chan){ OBMF_TYPE_IPMI, OBMF_ROLE_PRODUCER,
					   "ipmi", LAZY_LIMIT };
	f->lazy = true;
	fake_layout(f, c, LAZY_NR);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_ASSERT_NOT_NULL(test, f->core->chans[LAZY_NR]);
	return f;
}

/*
 * Lazy channel buffers: a device of many channels with 4 KiB payloads
 * takes no channel buffers at bind; a function driver's enable allocates
 * its channel's send buffer, reply buffer and three records, and its
 * unbind frees them.
 * Channel 0 has its own from the start.
 */
static void obmf_test_lazy_bufs_on_enable(struct kunit *test)
{
	struct obmf_fake *f = lazy_setup(test);
	struct obmf_channel *ch = chan(f, 1);
	size_t bytes, one;

	KUNIT_EXPECT_EQ(test, fake_bufs_held(f, &bytes), 0);
	KUNIT_EXPECT_EQ(test, bytes, 0);
	KUNIT_EXPECT_GT(test, ch_buf_bytes(f->core->ch0), 0);
	KUNIT_EXPECT_FALSE(test, ch->has_bufs);
	KUNIT_EXPECT_EQ(test, ch->rx_cap, LAZY_LIMIT);
	KUNIT_EXPECT_EQ(test, ch->dreq_cap, LAZY_LIMIT);

	KUNIT_ASSERT_EQ(test, auxiliary_driver_register(&test_lazy_driver), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, test_slow_unregister,
						  &test_lazy_driver),
			0);
	KUNIT_ASSERT_NOT_NULL(test, ch->fdev->adev.dev.driver);
	one = ch->tx_cap + ch->rx_cap + OBMF_DREQ_RESERVE * ch->dreq_cap;
	KUNIT_EXPECT_EQ(test, ch->tx_cap, OBMF_HDR_LEN + ch->info.max_req);
	KUNIT_EXPECT_EQ(test, fake_bufs_held(f, &bytes), 1);
	KUNIT_EXPECT_EQ(test, bytes, one);
	KUNIT_EXPECT_EQ(test, ch_buf_bytes(ch), one);
	KUNIT_EXPECT_TRUE(test, ch->has_bufs);

	auxiliary_driver_unregister(&test_lazy_driver);
	kunit_remove_action(test, test_slow_unregister, &test_lazy_driver);
	KUNIT_EXPECT_EQ(test, fake_bufs_held(f, &bytes), 0);
	KUNIT_EXPECT_EQ(test, bytes, 0);
	KUNIT_EXPECT_FALSE(test, ch->has_bufs);
	KUNIT_EXPECT_EQ(test, obmf_ch_request(ch, 1, NULL, 0, NULL, 0, NULL, 0),
			-ENODEV);
}

/*
 * Device requests on channels no driver enabled are answered from
 * their command bytes, each its own, with no channel buffer: a GPIO
 * interrupt acknowledged, a reserved command invalid, a consumer's
 * command busy, a datagram dropped; a serial write refused with nothing
 * accepted; a memory device read busy where the device consumes, invalid
 * where it produces. No record is left.
 */
static void obmf_test_lazy_unbound_dreq(struct kunit *test)
{
	static const struct test_chan c[] = {
		{ OBMF_TYPE_GPIO, OBMF_ROLE_CONSUMER, "gpio", 516 },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "uart", 516 },
		{ OBMF_TYPE_MEMDEV, OBMF_ROLE_CONSUMER, "md-c", 516 },
		{ OBMF_TYPE_MEMDEV, OBMF_ROLE_PRODUCER, "md-p", 516 },
	};
	static const struct {
		u8 cmd, status;
	} gpio[] = {
		{ FAKE_GPIO_INTERRUPT_NOTIFY, OBMF_STATUS_SUCCESS },
		{ 0x06, OBMF_STATUS_INVALID },
		{ 0x01, OBMF_STATUS_BUSY },
	};
	static const u8 write[] = { 0x00, 2, 0, 'a', 'b' };
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct fake_rec *r;
	size_t bytes;
	u8 req[7];
	int i, k;

	f->lazy = true;
	fake_layout(f, c, ARRAY_SIZE(c));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	for (i = 0; i < ARRAY_SIZE(gpio); i++) {
		fake_inject(f, 1, 0, (u8[]){ gpio[i].cmd, 0x01 }, 2);
		if (!i)
			fake_inject(f, 1, 0,
				    (const u8[]){ FAKE_GPIO_DATAGRAM, 0x01 },
				    2);
	}
	fake_inject(f, 2, 0, write, sizeof(write));
	memdev_read_req(req, OBMF_MEMDEV_READ, 0x10, 16);
	fake_inject(f, 3, 0, req, sizeof(req));
	fake_inject(f, 4, 0, req, sizeof(req));
	flush_workqueue(f->core->wq);

	k = -1;
	for (i = 0; i < ARRAY_SIZE(gpio); i++) {
		k = fake_find(f, k + 1, FAKE_SEND, 1, 1);
		KUNIT_ASSERT_GE_MSG(test, k, 0, "answer %d", i);
		r = &f->log[k];
		KUNIT_EXPECT_EQ_MSG(test, r->msg[1],
				    OBMF_HDR_RQRESP | gpio[i].status,
				    "answer %d", i);
		KUNIT_EXPECT_EQ_MSG(test, r->msg[4], gpio[i].cmd, "answer %d",
				    i);
	}
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 1, 1), ARRAY_SIZE(gpio));
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_RX_DROPPED), 1);
	r = last_answer(f, 2);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_EQ(test, r->len, OBMF_HDR_LEN + 3);
	KUNIT_EXPECT_EQ(test, r->msg[OBMF_HDR_LEN], 0x01);
	r = last_answer(f, 3);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_BUSY);
	r = last_answer(f, 4);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_INVALID);

	for (i = 1; i <= ARRAY_SIZE(c); i++) {
		KUNIT_EXPECT_EQ_MSG(test, chan(f, i)->queued, 0, "channel %d",
				    i);
		KUNIT_EXPECT_EQ_MSG(test, chan(f, i)->used, 0, "channel %d", i);
		KUNIT_EXPECT_EQ_MSG(test, chan(f, i)->owed, 0, "channel %d", i);
	}
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_DEFAULT_ANSWERS),
			ARRAY_SIZE(gpio));
	KUNIT_EXPECT_EQ(test, fake_bufs_held(f, &bytes), 0);
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_RX_MALFORMED), 0);
}

static int test_lazy_nomem(struct obmf_channel *ch)
{
	return -ENOMEM;
}

/*
 * An enable that finds no memory for the buffers fails the
 * driver's probe with -ENOMEM and leaves the channel unbound and without
 * buffers; its device requests still get the default answer
 */
static void obmf_test_lazy_enable_nomem(struct kunit *test)
{
	struct obmf_fake *f = lazy_setup(test);
	struct obmf_channel *ch = chan(f, 1);
	struct fake_rec *r;
	size_t bytes;

	kunit_activate_static_stub(test, obmf_ch_bufs_alloc, test_lazy_nomem);
	KUNIT_ASSERT_EQ(test, auxiliary_driver_register(&test_lazy_driver), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, test_slow_unregister,
						  &test_lazy_driver),
			0);
	kunit_deactivate_static_stub(test, obmf_ch_bufs_alloc);
	KUNIT_EXPECT_NULL(test, ch->fdev->adev.dev.driver);
	KUNIT_EXPECT_FALSE(test, ch->bound);
	KUNIT_EXPECT_EQ(test, fake_bufs_held(f, &bytes), 0);

	/* An I2C request no driver takes is answered busy */
	fake_inject(f, 1, 0, (const u8[]){ 0x01, 0x00 }, 2);
	flush_workqueue(f->core->wq);
	r = last_answer(f, 1);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_BUSY);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS), 1);
}

static bool dreq_queue_empty(struct obmf_channel *ch)
{
	guard(spinlock_irqsave)(&ch->dreq_lock);
	return list_empty(&ch->queue);
}

/*
 * Device requests that came before the enable keep no payload and
 * are never handed to the driver enabled after them, even when they are
 * delivered after its publish: one taken by the work and waiting for
 * the delivery lock, one still queued. Both get the default answer.
 */
static void obmf_test_lazy_bare_after_enable(struct kunit *test)
{
	static const struct test_chan c[] = {
		{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, "i2c", 516 },
	};
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct obmf_test_fn *fn = &f->fn;
	struct obmf_channel *ch;
	struct fake_rec *r;
	bool empty;
	int ret;

	f->lazy = true;
	fake_layout(f, c, ARRAY_SIZE(c));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	ch = chan(f, 1);

	mutex_lock(&ch->dispatch_lock);
	fake_inject(f, 1, 0, (const u8[]){ 0x01, 0x00 }, 2);
	ret = read_poll_timeout(dreq_queue_empty, empty, empty, 1000,
				FAKE_WAIT_MS * USEC_PER_MSEC, false, ch);
	KUNIT_EXPECT_EQ(test, ret, 0);
	fake_inject(f, 1, 0, (const u8[]){ 0x02, 0x00 }, 2);
	/* What test_fn_publish() sets, the delivery lock already held */
	KUNIT_EXPECT_EQ(test, obmf_ch_bufs_alloc(ch), 0);
	fn->fdev.ch = ch;
	fn->fdev.info = &ch->info;
	ch->ops = &test_fn_ops;
	ch->publisher = &fn->fdev;
	mutex_unlock(&ch->dispatch_lock);
	flush_workqueue(f->core->wq);

	KUNIT_EXPECT_EQ(test, atomic_read(&fn->calls), 0);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 1, 1), 2);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS), 2);
	r = last_answer(f, 1);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_BUSY);
	KUNIT_EXPECT_EQ(test, dreq_out(ch), 0);
}

#define BIG_LIMIT (OBMF_HDR_LEN + SZ_8K)

/*
 * A device that declares 8 KiB messages gets channel limits of
 * OBMF_MAX_MSG. A device request above its channel's limit is refused
 * from its command byte, Request size not supported, or Unsupported
 * transaction size on a memory device, bound or not, and reported; one
 * at the limit reaches the driver.
 */
static void obmf_test_lazy_dreq_too_large(struct kunit *test)
{
	static const struct test_chan c[] = {
		{ OBMF_TYPE_IPMI, OBMF_ROLE_PRODUCER, "ipmi", BIG_LIMIT },
		{ OBMF_TYPE_MEMDEV, OBMF_ROLE_CONSUMER, "md-c", BIG_LIMIT },
	};
	struct obmf_fake *f = fake_create(test, BIG_LIMIT, 0);
	struct obmf_channel *ch, *md;
	struct obmf_test_fn *fn;
	struct fake_rec *r;
	size_t len;
	u8 *msg;
	int k;

	msg = kunit_kzalloc(test, OBMF_HDR_LEN + OBMF_MAX_MSG + 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, msg);
	fake_layout(f, c, ARRAY_SIZE(c));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	ch = chan(f, 1);
	md = f->core->chans[2];
	KUNIT_ASSERT_NOT_NULL(test, md);
	KUNIT_EXPECT_EQ(test, ch->info.max_req, OBMF_MAX_PAYLOAD);
	KUNIT_EXPECT_EQ(test, ch->info.max_resp, OBMF_MAX_PAYLOAD);
	KUNIT_EXPECT_EQ(test, ch->info.max_answer, OBMF_MAX_PAYLOAD);
	KUNIT_EXPECT_EQ(test, ch->rx_cap, OBMF_MAX_MSG);
	KUNIT_EXPECT_EQ(test, md->rx_cap, OBMF_MAX_MSG);
	KUNIT_EXPECT_EQ(test, ch->dreq_cap, OBMF_MAX_MSG);
	KUNIT_EXPECT_EQ(test, md->dreq_cap, OBMF_MAX_MSG);
	fn = test_fn_publish(f, ch);

	/* IPMI: one byte over the limit, then at the limit */
	len = OBMF_HDR_LEN + OBMF_MAX_MSG + 1;
	msg[0] = 1;
	put_unaligned_le16(OBMF_MAX_MSG + 1, msg + 2);
	msg[OBMF_HDR_LEN] = 0x01;
	fake_rx(f, msg, len);
	put_unaligned_le16(OBMF_MAX_MSG, msg + 2);
	fake_rx(f, msg, len - 1);
	/* A memory device Write over the limit, no driver bound */
	msg[0] = 2;
	put_unaligned_le16(OBMF_MAX_MSG + 1, msg + 2);
	msg[OBMF_HDR_LEN] = OBMF_MEMDEV_WRITE;
	fake_rx(f, msg, len);
	flush_workqueue(f->core->wq);

	KUNIT_EXPECT_EQ(test, atomic_read(&fn->calls), 1);
	k = fake_find(f, 0, FAKE_SEND, 1, 1);
	KUNIT_ASSERT_GE(test, k, 0);
	r = &f->log[k];
	KUNIT_EXPECT_EQ(test, r->msg[1],
			OBMF_HDR_RQRESP | OBMF_STATUS_SIZE_UNSUPPORTED);
	r = last_answer(f, 1);
	KUNIT_EXPECT_EQ(test, r->msg[1], OBMF_HDR_RQRESP | OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 1, 1), 2);
	r = last_answer(f, 2);
	KUNIT_EXPECT_EQ(test, r->msg[1],
			OBMF_HDR_RQRESP | OBMF_STATUS_MEMDEV_SIZE_UNSUPPORTED);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_DREQ_TOO_LARGE), 2);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(md, OBMF_CH_DEFAULT_ANSWERS), 1);
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_RX_MALFORMED), 0);
	KUNIT_EXPECT_EQ(test, dreq_out(ch), 0);
}

/*
 * OBMF-ICP 1.0.0, 5.15, Table 65 bounds each message kind on a channel,
 * whichever end sends it: MAX_REQUEST_PAYLOAD_SIZE a Request,
 * MAX_RESPONSE_PAYLOAD_SIZE a Response. Rows: the request limit above
 * the response limit, below it, and above the transport's message size.
 */
static const u16 kind_limits[][2] = {
	{ 200, 100 },
	{ 100, 200 },
	{ FAKE_MAX_MSG + 100, 100 },
};

/*
 * One IPMI channel of request limit @req and response limit @resp, on a
 * transport that sends @tx and receives @rx bytes a message, FAKE_MAX_MSG
 * where 0
 */
static struct obmf_fake *kind_setup(struct kunit *test, u16 req, u16 resp,
				    u16 tx, u16 rx)
{
	const struct test_chan c[] = {
		{ OBMF_TYPE_IPMI, OBMF_ROLE_PRODUCER, "ipmi", req, 0, 0, resp },
	};
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);

	f->tp.max_tx_msg = tx ?: FAKE_MAX_MSG;
	f->tp.max_rx_msg = rx ?: FAKE_MAX_MSG;
	fake_layout(f, c, ARRAY_SIZE(c));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_ASSERT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);
	return f;
}

/*
 * The host's answer to a device request is a Response: the response
 * limit bounds it, whatever the request limit, cut to what the transport
 * sends, whatever it receives. An answer of the answer limit, echo byte
 * included, is sent; one byte more is refused -EMSGSIZE. Rows: request
 * limit, response limit, send and receive sizes, answer limit, response
 * limit to the host.
 */
static void obmf_test_answer_resp_limit(struct kunit *test)
{
	static const struct {
		u16 req, resp, tx, rx;
		size_t answer, max_resp;
	} t[] = {
		{ 200, 100, 0, 0, 100 - FAKE_LIMIT_HDR, 100 - FAKE_LIMIT_HDR },
		{ 100, 200, 0, 0, 200 - FAKE_LIMIT_HDR, 200 - FAKE_LIMIT_HDR },
		{ 200, 200, OBMF_HDR_LEN + 100, 0, 100, 200 - FAKE_LIMIT_HDR },
		{ 200, 200, 0, OBMF_HDR_LEN + 100, 200 - FAKE_LIMIT_HDR, 100 },
	};
	static const u8 req[] = { 0x01 };
	struct obmf_test_fn *fn;
	struct obmf_channel *ch;
	struct obmf_fake *f;
	u8 msg[16], *body;
	size_t lim;
	int i;

	for (i = 0; i < ARRAY_SIZE(t); i++) {
		f = kind_setup(test, t[i].req, t[i].resp, t[i].tx, t[i].rx);
		ch = chan(f, 1);
		lim = ch->info.max_answer;
		KUNIT_EXPECT_EQ_MSG(test, lim, t[i].answer, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, ch->info.max_resp, t[i].max_resp,
				    "row %d", i);
		body = kunit_kzalloc(test, lim, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, body);
		fn = test_fn_publish(f, ch);
		fn->keep = true;
		fake_rx(f, msg, fake_msg(msg, 1, 0, req, sizeof(req)));
		flush_workqueue(f->core->wq);
		KUNIT_ASSERT_NOT_NULL(test, fn->kept);
		KUNIT_EXPECT_EQ_MSG(test,
				    obmf_respond(&fn->fdev, fn->kept,
						 OBMF_STATUS_SUCCESS, body,
						 lim),
				    -EMSGSIZE, "row %d", i);
		fn->kept = NULL;
		fake_rx(f, msg, fake_msg(msg, 1, 0, req, sizeof(req)));
		flush_workqueue(f->core->wq);
		KUNIT_ASSERT_NOT_NULL(test, fn->kept);
		KUNIT_EXPECT_EQ_MSG(test,
				    obmf_respond(&fn->fdev, fn->kept,
						 OBMF_STATUS_SUCCESS, body,
						 lim - 1),
				    0, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, last_answer(f, 1)->len,
				    OBMF_HDR_LEN + lim, "row %d", i);
	}
}

/*
 * A device request is a Request: the request limit bounds it, whatever
 * the response limit. One of the request limit and what the limit counts
 * beyond the payload reaches the driver: the limit itself in
 * Errata 1 (3 Dec 2026), a header more in 1.0.0. One byte more is refused from
 * its command byte, Request size not supported, and reported. The transport's
 * message size cuts the request limit. The reserved records take the largest
 * device request, the reply buffer the largest response. Channel 0 takes device
 * requests as large as its responses.
 */
static void obmf_test_dreq_req_limit(struct kunit *test)
{
	const struct lay_lit *l = lay_built();
	struct obmf_test_fn *fn;
	struct obmf_channel *ch;
	struct obmf_fake *f;
	size_t cap;
	u8 *msg;
	int i;

	msg = kunit_kzalloc(test, OBMF_HDR_LEN + FAKE_MAX_MSG + 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, msg);
	for (i = 0; i < ARRAY_SIZE(kind_limits); i++) {
		f = kind_setup(test, kind_limits[i][0], kind_limits[i][1], 0,
			       0);
		ch = chan(f, 1);
		cap = min_t(size_t, kind_limits[i][0] + l->limit_hdr,
			    FAKE_MAX_MSG);
		KUNIT_EXPECT_EQ_MSG(test, ch->dreq_cap, cap, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, f->core->ch0->dreq_cap,
				    f->core->ch0->rx_cap, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, ch->rx_cap,
				    kind_limits[i][1] + l->limit_hdr, "row %d",
				    i);
		KUNIT_EXPECT_EQ_MSG(test, ch_buf_bytes(ch),
				    ch->tx_cap + ch->rx_cap +
					    OBMF_DREQ_RESERVE * cap,
				    "row %d", i);
		fn = test_fn_publish(f, ch);

		msg[0] = 1;
		msg[1] = 0;
		msg[OBMF_HDR_LEN] = 0x01;
		put_unaligned_le16(cap, msg + 2);
		fake_rx(f, msg, OBMF_HDR_LEN + cap);
		flush_workqueue(f->core->wq);
		KUNIT_EXPECT_EQ_MSG(test, atomic_read(&fn->calls), 1, "row %d",
				    i);
		KUNIT_EXPECT_EQ_MSG(test, last_answer(f, 1)->msg[1],
				    OBMF_HDR_RQRESP | OBMF_STATUS_SUCCESS,
				    "row %d", i);

		put_unaligned_le16(cap + 1, msg + 2);
		fake_rx(f, msg, OBMF_HDR_LEN + cap + 1);
		flush_workqueue(f->core->wq);
		KUNIT_EXPECT_EQ_MSG(test, atomic_read(&fn->calls), 1, "row %d",
				    i);
		KUNIT_EXPECT_EQ_MSG(test, last_answer(f, 1)->msg[1],
				    OBMF_HDR_RQRESP |
					    OBMF_STATUS_SIZE_UNSUPPORTED,
				    "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test,
				    ev_cnt(f->core, OBMF_EV_DREQ_TOO_LARGE), 1,
				    "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, dreq_out(ch), 0, "row %d", i);
	}
}

/*
 * A response is a Response: the response limit bounds it, whatever the
 * request limit. A payload of the response limit and what the limit
 * counts beyond the payload (the limit itself in Errata 1 (3 Dec 2026), a
 * header more in 1.0.0), echo byte included, reaches the caller whole; one byte
 * more is a protocol error and a bad response, and the request returns
 * -EPROTO. Rows: those of kind_limits, then a transport that receives
 * less than the limit, whose message size, header included, is the cap
 * in either layout.
 */
static void obmf_test_resp_limit_rx(struct kunit *test)
{
	static const struct {
		u16 req, resp, rx;
	} t[] = {
		{ 200, 100, 0 },
		{ 100, 200, 0 },
		{ FAKE_MAX_MSG + 100, 100, 0 },
		{ 200, 200, OBMF_HDR_LEN + 100 },
	};
	const struct lay_lit *l = lay_built();
	struct obmf_channel *ch;
	struct obmf_fake *f;
	size_t cap, rlen, k;
	u8 *resp;
	int i;

	resp = kunit_kzalloc(test, FAKE_MAX_MSG, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, resp);
	for (i = 0; i < ARRAY_SIZE(t); i++) {
		f = kind_setup(test, t[i].req, t[i].resp, 0, t[i].rx);
		ch = chan(f, 1);
		cap = t[i].rx ?: t[i].resp + l->limit_hdr;
		KUNIT_EXPECT_EQ_MSG(test, ch->rx_cap, cap, "row %d", i);

		f->dflt.fill = true;
		f->dflt.plen = cap - 1;
		memset(resp, 0, FAKE_MAX_MSG);
		rlen = 0;
		KUNIT_EXPECT_EQ_MSG(test,
				    obmf_ch_request(ch, 0x01, NULL, 0, resp,
						    FAKE_MAX_MSG, &rlen, 0),
				    0, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, rlen, cap - 1, "row %d", i);
		for (k = 0; k < cap - 1; k++)
			if (resp[k] != (u8)(k ^ 0x5a)) {
				KUNIT_FAIL(test, "row %d: byte %zu is %#x", i,
					   k, resp[k]);
				break;
			}
		KUNIT_EXPECT_EQ_MSG(test, ch_cnt(ch, OBMF_CH_PROTOCOL_ERRORS),
				    0, "row %d", i);

		f->dflt.plen = cap;
		KUNIT_EXPECT_EQ_MSG(test,
				    obmf_ch_request(ch, 0x01, NULL, 0, resp,
						    FAKE_MAX_MSG, &rlen, 0),
				    -EPROTO, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, ch_cnt(ch, OBMF_CH_PROTOCOL_ERRORS),
				    1, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, ev_cnt(f->core, OBMF_EV_BAD_RESPONSE),
				    1, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, ch_cnt(ch, OBMF_CH_RX_RESPONSES), 2,
				    "row %d", i);
	}
}

/*
 * A driver of the consumed memory device and serial channels, no ops,
 * which switches its channel on once published; its probe's result per
 * channel number
 */
static int test_pub_ret[4];

static int test_pub_probe(struct auxiliary_device *adev,
			  const struct auxiliary_device_id *id)
{
	struct obmf_fdev *fdev = to_obmf_fdev(adev);
	int ret;

	ret = devm_obmf_enable(fdev);
	if (!ret)
		ret = devm_obmf_publish(fdev, NULL);
	if (!ret)
		ret = obmf_fdev_switch(fdev, true);
	if (fdev->info->number < ARRAY_SIZE(test_pub_ret))
		WRITE_ONCE(test_pub_ret[fdev->info->number], ret);
	return ret;
}

static const struct auxiliary_device_id test_pub_ids[] = {
	{ .name = "obmf.test-memdev_host" },
	{ .name = "obmf.test-serial" },
	{}
};

static struct auxiliary_driver test_pub_driver = {
	.name = "test-pub",
	.probe = test_pub_probe,
	.id_table = test_pub_ids,
};

/* A consumed channel found off, a produced and a symmetric one found on */
static const struct test_chan pub_chans[] = {
	{ OBMF_TYPE_MEMDEV, OBMF_ROLE_CONSUMER, "md", 516, FAKE_OFF_ENABLE,
	  16 },
	{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "uart-0", 516 },
	{ OBMF_TYPE_SERIAL, OBMF_ROLE_SYMMETRIC, "uart-2", 516 },
};

/* The channel 0 write @k (from 0): its address and its first data byte */
static void ch0_write_at(struct obmf_fake *f, int k, u32 *addr, u8 *val)
{
	int i = -1;

	*addr = U32_MAX;
	*val = 0xff;
	while ((i = fake_find(f, i + 1, FAKE_SEND, 0, 0)) >= 0) {
		if (f->log[i].msg[4] != FAKE_SHORT_WRITE || k--)
			continue;
		*addr = get_unaligned_le32(f->log[i].msg + 6);
		*val = f->log[i].msg[10];
		return;
	}
}

static void test_pub_register(struct kunit *test)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(test_pub_ret); i++)
		WRITE_ONCE(test_pub_ret[i], 1);
	KUNIT_ASSERT_EQ(test, auxiliary_driver_register(&test_pub_driver), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, test_slow_unregister,
						  &test_pub_driver),
			0);
}

/*
 * OBMF-ICP 1.0.0, 4.3 step 2a: the driver of a channel the device
 * consumes switches it on (this one right after it publishes), with one
 * write of CHANNEL_CONTROL after the ops are set; the publish of a
 * channel found off writes nothing; nothing is written for a produced or
 * a symmetric channel, which the device switches on
 */
static void obmf_test_consumer_enable_on_publish(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	u32 addr;
	u8 val;
	int i;

	fake_layout(f, pub_chans, ARRAY_SIZE(pub_chans));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	for (i = 1; i <= ARRAY_SIZE(pub_chans); i++)
		KUNIT_ASSERT_NOT_NULL(test, chan(f, i)->fdev);
	KUNIT_EXPECT_EQ(test, f->mem[fake_ch_off(f, 1) + FAKE_CH_CONTROL], 0);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 0);

	test_pub_register(test);
	for (i = 1; i <= ARRAY_SIZE(pub_chans); i++) {
		KUNIT_EXPECT_EQ_MSG(test, test_pub_ret[i], 0, "channel %d", i);
		KUNIT_EXPECT_TRUE_MSG(test, chan(f, i)->bound, "channel %d", i);
	}
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 1);
	ch0_write_at(f, 0, &addr, &val);
	KUNIT_EXPECT_EQ(test, addr, fake_ch_off(f, 1) + FAKE_CH_CONTROL);
	KUNIT_EXPECT_EQ(test, val, FAKE_SW_ON);
	KUNIT_EXPECT_EQ(test, f->mem[fake_ch_off(f, 1) + FAKE_CH_CONTROL],
			FAKE_CTL_TAKEN);
	KUNIT_EXPECT_PTR_EQ(test, chan(f, 1)->publisher, chan(f, 1)->fdev);
	for (i = 2; i <= 3; i++)
		KUNIT_EXPECT_EQ_MSG(test,
				    f->mem[fake_ch_off(f, i) + FAKE_CH_CONTROL],
				    FAKE_CTL_TAKEN, "channel %d", i);
}

/*
 * The driver's unbind switches the consumed channel off before the ops
 * are cleared: one more write, of 0, sent while the channel is still
 * published; the other channels get none
 */
static void obmf_test_consumer_disable_on_unbind(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	u32 addr;
	u8 val;
	int i;

	fake_layout(f, pub_chans, ARRAY_SIZE(pub_chans));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	f->watch_ch = chan(f, 1);
	test_pub_register(test);
	KUNIT_ASSERT_EQ(test, test_pub_ret[1], 0);
	KUNIT_ASSERT_EQ(test, ch0_writes(f), 1);

	for (i = 1; i <= ARRAY_SIZE(pub_chans); i++)
		device_release_driver(&chan(f, i)->fdev->adev.dev);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 2);
	ch0_write_at(f, 1, &addr, &val);
	KUNIT_EXPECT_EQ(test, addr, fake_ch_off(f, 1) + FAKE_CH_CONTROL);
	KUNIT_EXPECT_EQ(test, val, FAKE_SW_OFF);
	KUNIT_EXPECT_EQ(test, f->mem[fake_ch_off(f, 1) + FAKE_CH_CONTROL], 0);
	for (i = 1; i <= ARRAY_SIZE(pub_chans); i++) {
		KUNIT_EXPECT_NULL_MSG(test, chan(f, i)->ops, "channel %d", i);
		KUNIT_EXPECT_FALSE_MSG(test, chan(f, i)->bound, "channel %d",
				       i);
	}

	/* bound again: on again; the interface unbind switches it off */
	KUNIT_ASSERT_EQ(test, device_attach(&chan(f, 1)->fdev->adev.dev), 1);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 3);
	KUNIT_EXPECT_EQ(test, f->mem[fake_ch_off(f, 1) + FAKE_CH_CONTROL],
			FAKE_CTL_TAKEN);
	fake_unbind(f);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 4);
	KUNIT_EXPECT_EQ(test, f->mem[fake_ch_off(f, 1) + FAKE_CH_CONTROL], 0);
	KUNIT_EXPECT_EQ(test, f->watch_pub, 4);
	KUNIT_EXPECT_EQ(test, f->watch_unpub, 0);
}

/*
 * A device that does not answer the switch-off holds the driver's unbind
 * for the request's own wait, reported as any timeout (nothing else is
 * queued and no late reply is held here, which would add theirs); the
 * unbind goes on and the core stays live. In Errata 1 (3 Dec 2026) the
 * switch-off's first request is its read of the channel's registers: that one
 * times out, and nothing is written.
 */
static void obmf_test_consumer_disable_silent(struct kunit *test)
{
	const bool v100 = IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0);
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct obmf_fdev *fdev;
	ktime_t t0;
	s64 ms;

	fake_layout(f, pub_chans, ARRAY_SIZE(pub_chans));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	test_pub_register(test);
	KUNIT_ASSERT_EQ(test, test_pub_ret[1], 0);
	fdev = chan(f, 1)->fdev;

	f->ch0_delay_ms = 3 * OBMF_DEFAULT_TIMEOUT_MS;
	t0 = ktime_get();
	device_release_driver(&fdev->adev.dev);
	ms = ktime_ms_delta(ktime_get(), t0);
	KUNIT_EXPECT_GE(test, ms, OBMF_DEFAULT_TIMEOUT_MS - 100);
	KUNIT_EXPECT_LT(test, ms, OBMF_DEFAULT_TIMEOUT_MS + 300);
	KUNIT_EXPECT_NULL(test, fdev->adev.dev.driver);
	KUNIT_EXPECT_NULL(test, chan(f, 1)->ops);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), v100 ? 2 : 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(f->core->ch0, OBMF_CH_TIMEOUTS), 1);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);
}

/*
 * A switch-on the device does not answer fails this driver's probe with
 * the request's errno; the device may have taken it, so the unbind tries
 * the switch-off too. Channel 0 is held for the reply the device owes,
 * so the switch-off fails -EBUSY within its wait, nothing sent, reported;
 * the channel stays marked as maybe on. In Errata 1 (3 Dec 2026) the
 * switch-on's first request is its read of the channel's registers: that one
 * gets no answer, nothing is written, the channel is not marked, and the unbind
 * has no switch-off to try.
 */
static void obmf_test_consumer_enable_fails(struct kunit *test)
{
	const bool v100 = IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0);
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct obmf_fdev *fdev;

	fake_layout(f, pub_chans, ARRAY_SIZE(pub_chans));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	fdev = chan(f, 1)->fdev;
	f->ch0_delay_ms = 10 * OBMF_DEFAULT_TIMEOUT_MS;
	test_pub_register(test);
	KUNIT_EXPECT_NULL(test, fdev->adev.dev.driver);
	KUNIT_EXPECT_NULL(test, chan(f, 1)->ops);
	KUNIT_EXPECT_FALSE(test, chan(f, 1)->bound);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), v100 ? 1 : 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(f->core->ch0, OBMF_CH_TIMEOUTS), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(f->core->ch0, OBMF_CH_HELD_REFUSED),
			v100 ? 1 : 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_SWITCH_FAILED),
			v100 ? 1 : 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(chan(f, 1)->may_be_on), v100);
	/* the serial channels bound after it, writing nothing */
	KUNIT_EXPECT_EQ(test, test_pub_ret[1], -ETIMEDOUT);
	KUNIT_EXPECT_NOT_NULL(test, chan(f, 2)->fdev->adev.dev.driver);
	KUNIT_EXPECT_EQ(test, test_pub_ret[2], 0);
}

/* A consumed channel found on, as a failed switch-off leaves it */
static const struct test_chan pub_on_chans[] = {
	{ OBMF_TYPE_MEMDEV, OBMF_ROLE_CONSUMER, "md", 516, 0, 16 },
};

/*
 * A channel the device consumes found on, as an earlier binding's failed
 * switch-off leaves it, with nothing of this binding there yet: the
 * publish switches it off before its driver switches it on, so the
 * device sees an off and an on
 */
static void obmf_test_consumer_left_on(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	u32 addr;
	u8 val;

	fake_layout(f, pub_on_chans, ARRAY_SIZE(pub_on_chans));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(chan(f, 1)->may_be_on));
	test_pub_register(test);
	KUNIT_ASSERT_EQ(test, test_pub_ret[1], 0);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 2);
	ch0_write_at(f, 0, &addr, &val);
	KUNIT_EXPECT_EQ(test, addr, fake_ch_off(f, 1) + FAKE_CH_CONTROL);
	KUNIT_EXPECT_EQ(test, val, FAKE_SW_OFF);
	ch0_write_at(f, 1, &addr, &val);
	KUNIT_EXPECT_EQ(test, val, FAKE_SW_ON);
	fake_unbind(f);
}

/*
 * A fake transport's function devices have the test names, which neither
 * a function driver nor a case's driver matches unless it registers
 */
static void obmf_test_fake_names(struct kunit *test)
{
	static const char *const names[] = {
		[CH_I2C] = "obmf.test-i2c.",
		[CH_GPIO] = "obmf.test-gpio.",
		[CH_SERIAL] = "obmf.test-serial.",
		[CH_SPI] = "obmf.test-spi.",
		[CH_MMIO] = "obmf.test-mmio.",
	};
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch;
	const char *name;
	int nr, n = 0;

	for (nr = 1; nr < OBMF_NR_CHANNELS; nr++) {
		ch = f->core->chans[nr];
		if (!ch || !ch->fdev)
			continue;
		n++;
		KUNIT_ASSERT_LT_MSG(test, nr, ARRAY_SIZE(names), "channel %d",
				    nr);
		KUNIT_ASSERT_NOT_NULL_MSG(test, names[nr], "channel %d", nr);
		name = dev_name(&ch->fdev->adev.dev);
		KUNIT_EXPECT_TRUE_MSG(test, str_has_prefix(name, names[nr]),
				      "%s", name);
		KUNIT_EXPECT_NULL_MSG(test, ch->fdev->adev.dev.driver, "%s",
				      name);
	}
	KUNIT_EXPECT_EQ(test, n, 5);
}

/* disc_chans bound on an interface whose firmware node is set */
static struct obmf_fake *node_bind(struct obmf_fake *f)
{
	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	KUNIT_ASSERT_EQ(f->test, fake_bind(f), 0);
	return f;
}

/* Channel @nr of disc_chans has a device, with @node as its own */
static void ch_node_check(struct obmf_fake *f, int nr,
			  struct fwnode_handle *node)
{
	struct kunit *test = f->test;
	struct obmf_channel *ch = chan(f, nr);

	KUNIT_EXPECT_FALSE_MSG(test, ch->no_device, "channel %d", nr);
	KUNIT_EXPECT_PTR_EQ_MSG(test, ch->fwnode, node, "channel %d", nr);
	KUNIT_ASSERT_NOT_NULL_MSG(test, ch->fdev, "channel %d", nr);
	KUNIT_EXPECT_PTR_EQ_MSG(test, dev_fwnode(&ch->fdev->adev.dev), node,
				"channel %d", nr);
}

/* The I2C and serial channels of disc_chans have @i2c and @serial */
static void node_check(struct obmf_fake *f, struct fwnode_handle *i2c,
		       struct fwnode_handle *serial)
{
	ch_node_check(f, 1, i2c);
	ch_node_check(f, 2, serial);
}

/* A node of obmf-test-nodes.dtso, applied before the fake is created */
static struct device_node *of_test_node(struct kunit *test, const char *path)
{
	struct device_node *np = of_find_node_by_path(path);

	KUNIT_ASSERT_NOT_NULL(test, np);
	of_node_put_kunit(test, np);
	return np;
}

/* The node's references, or 0 where OF nodes are not counted */
static unsigned int of_test_refs(struct device_node *np)
{
#ifdef CONFIG_OF_KOBJ
	return kref_read(&np->kobj.kref);
#else
	return 0;
#endif
}

static struct obmf_fake *of_test_bind(struct kunit *test,
				      struct device_node *np)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);

	device_set_node(f->tp.dev, of_fwnode_handle(np));
	return node_bind(f);
}

/*
 * A channel takes the child of the interface's node whose reg is its
 * number and whose name is its class, and gives it to its function
 * device; all references go at unbind. This holds for the I2C, the
 * serial and the GPIO channel alike. A child with another reg, or no
 * child, leaves the channel without a node.
 */
static void obmf_test_of_nodes(struct kunit *test)
{
	struct device_node *np, *i2c, *serial, *gpio;
	unsigned int refs, serial_refs, gpio_refs;
	struct obmf_fake *f;

	KUNIT_ASSERT_EQ(test, of_overlay_apply_kunit(test, obmf_test_nodes), 0);
	np = of_test_node(test, "/obmf-test-match");
	i2c = of_test_node(test, "/obmf-test-match/i2c@1");
	serial = of_test_node(test, "/obmf-test-match/serial@2");
	gpio = of_test_node(test, "/obmf-test-match/gpio@3");
	refs = of_test_refs(i2c);
	serial_refs = of_test_refs(serial);
	gpio_refs = of_test_refs(gpio);
	f = of_test_bind(test, np);
	node_check(f, of_fwnode_handle(i2c), of_fwnode_handle(serial));
	ch_node_check(f, 3, of_fwnode_handle(gpio));
	fake_unbind(f);
	KUNIT_EXPECT_EQ(test, of_test_refs(i2c), refs);
	KUNIT_EXPECT_EQ(test, of_test_refs(serial), serial_refs);
	KUNIT_EXPECT_EQ(test, of_test_refs(gpio), gpio_refs);

	node_check(of_test_bind(test, of_test_node(test, "/obmf-test-reg")),
		   NULL, NULL);
	node_check(of_test_bind(test, of_test_node(test, "/obmf-test-empty")),
		   NULL, NULL);
}

/*
 * A child with the channel's reg and another class's name is not
 * attached: spi@1 for the I2C channel, i2c@2 for the serial one.
 * Expected: a "channel 1: node spi@1 ignored" and a "channel 2: node
 * i2c@2 ignored" warning.
 */
static void obmf_test_of_misnamed(struct kunit *test)
{
	KUNIT_ASSERT_EQ(test, of_overlay_apply_kunit(test, obmf_test_nodes), 0);
	node_check(of_test_bind(test, of_test_node(test, "/obmf-test-name")),
		   NULL, NULL);
}

/*
 * Bound on @parent, channel @nr's node @off is disabled: the channel has
 * no function device and the node's reference is back at once. Channel
 * @other still gets its device, with @on as its node.
 */
static void of_disabled_check(struct kunit *test, const char *parent, int nr,
			      const char *off, int other, const char *on)
{
	struct device_node *np = of_test_node(test, off);
	unsigned int refs = of_test_refs(np);
	struct obmf_fake *f;

	f = of_test_bind(test, of_test_node(test, parent));
	KUNIT_EXPECT_TRUE(test, chan(f, nr)->no_device);
	KUNIT_EXPECT_NULL(test, chan(f, nr)->fwnode);
	KUNIT_EXPECT_NULL(test, chan(f, nr)->fdev);
	KUNIT_EXPECT_EQ(test, of_test_refs(np), refs);
	ch_node_check(f, other, of_fwnode_handle(of_test_node(test, on)));
}

/*
 * A disabled node gives its channel no function device, and its
 * reference goes at once; the other channel still gets its device and
 * node. Once with the I2C node disabled, once with the serial node.
 */
static void obmf_test_of_disabled(struct kunit *test)
{
	KUNIT_ASSERT_EQ(test, of_overlay_apply_kunit(test, obmf_test_nodes), 0);
	of_disabled_check(test, "/obmf-test-disabled", 1,
			  "/obmf-test-disabled/i2c@1", 2,
			  "/obmf-test-disabled/serial@2");
	of_disabled_check(test, "/obmf-test-disabled-serial", 2,
			  "/obmf-test-disabled-serial/serial@2", 1,
			  "/obmf-test-disabled-serial/i2c@1");
}

static const struct property_entry sw_reg1[] = {
	PROPERTY_ENTRY_U32("reg", 1),
	{},
};

static const struct property_entry sw_reg2[] = {
	PROPERTY_ENTRY_U32("reg", 2),
	{},
};

static const struct property_entry sw_reg3[] = {
	PROPERTY_ENTRY_U32("reg", 3),
	{},
};

static const struct property_entry sw_reg4[] = {
	PROPERTY_ENTRY_U32("reg", 4),
	{},
};

static const struct property_entry sw_reg5[] = {
	PROPERTY_ENTRY_U32("reg", 5),
	{},
};

/* The interfaces of obmf-test-nodes.dtso but the disabled ones */
static const struct software_node sw_match = { .name = "obmf-test-match" };

static const struct software_node sw_match_serial = {
	.name = "serial@2",
	.parent = &sw_match,
	.properties = sw_reg2,
};

static const struct software_node sw_match_i2c = {
	.name = "i2c@1",
	.parent = &sw_match,
	.properties = sw_reg1,
};

static const struct software_node sw_match_gpio = {
	.name = "gpio@3",
	.parent = &sw_match,
	.properties = sw_reg3,
};

static const struct software_node sw_reg = { .name = "obmf-test-reg" };

static const struct software_node sw_reg_i2c = {
	.name = "i2c@5",
	.parent = &sw_reg,
	.properties = sw_reg5,
};

static const struct software_node sw_reg_serial = {
	.name = "serial@4",
	.parent = &sw_reg,
	.properties = sw_reg4,
};

static const struct software_node sw_name = { .name = "obmf-test-name" };

static const struct software_node sw_name_spi = {
	.name = "spi@1",
	.parent = &sw_name,
	.properties = sw_reg1,
};

static const struct software_node sw_name_i2c = {
	.name = "i2c@2",
	.parent = &sw_name,
	.properties = sw_reg2,
};

static const struct software_node sw_empty = { .name = "obmf-test-empty" };

static const struct software_node *const sw_nodes[] = {
	&sw_match,    &sw_match_serial, &sw_match_i2c,	&sw_match_gpio,
	&sw_reg,      &sw_reg_i2c,	&sw_reg_serial, &sw_name,
	&sw_name_spi, &sw_name_i2c,	&sw_empty,	NULL,
};

/* The nodes are registered before the fake is created */
static struct obmf_fake *sw_bind(struct kunit *test,
				 const struct software_node *node)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	int ret;

	ret = kunit_device_add_software_node(test, f->tp.dev, node);
	KUNIT_ASSERT_EQ(test, ret, 0);
	return node_bind(f);
}

/* obmf_test_of_nodes() with software nodes */
static void obmf_test_swnodes(struct kunit *test)
{
	struct obmf_fake *f;

	KUNIT_ASSERT_EQ(test,
			kunit_software_node_register_node_group(test, sw_nodes),
			0);
	f = sw_bind(test, &sw_match);
	node_check(f, software_node_fwnode(&sw_match_i2c),
		   software_node_fwnode(&sw_match_serial));
	ch_node_check(f, 3, software_node_fwnode(&sw_match_gpio));
	node_check(sw_bind(test, &sw_reg), NULL, NULL);
	node_check(sw_bind(test, &sw_empty), NULL, NULL);
}

/*
 * obmf_test_of_misnamed() with software nodes. Expected: a "channel 1:
 * node spi@1 ignored" and a "channel 2: node i2c@2 ignored" warning.
 */
static void obmf_test_swnode_misnamed(struct kunit *test)
{
	KUNIT_ASSERT_EQ(test,
			kunit_software_node_register_node_group(test, sw_nodes),
			0);
	node_check(sw_bind(test, &sw_name), NULL, NULL);
}

/* What sysfs reads from attribute @name of @groups on @dev */
static void sysfs_check(struct kunit *test, struct device *dev,
			const struct attribute_group **groups, const char *name,
			const char *want)
{
	struct device_attribute *da = NULL;
	struct attribute **a;
	char *buf = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, buf);
	KUNIT_ASSERT_NOT_NULL(test, groups);
	for (a = groups[0]->attrs; *a; a++)
		if (!strcmp((*a)->name, name))
			da = container_of(*a, struct device_attribute, attr);
	KUNIT_ASSERT_NOT_NULL_MSG(test, da, "%s", name);
	KUNIT_EXPECT_EQ_MSG(test, da->show(dev, da, buf), strlen(want), "%s",
			    name);
	KUNIT_EXPECT_STREQ_MSG(test, buf, want, "%s", name);
}

/*
 * A function device's name and channel, and the interface's obmf/name,
 * read back the channel name, the channel number and the device name
 */
static void obmf_test_sysfs_names(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct obmf_fdev *fdev;
	struct device *dev;

	fake_layout(f, core_chans, ARRAY_SIZE(core_chans));
	memset(f->mem + 6, 0, 32);
	memcpy(f->mem + 6, "bmc-card", 8);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	fdev = chan(f, CH_SERIAL)->fdev;
	KUNIT_ASSERT_NOT_NULL(test, fdev);
	sysfs_check(test, &fdev->adev.dev, fdev->adev.dev.groups, "name",
		    "uart\n");
	sysfs_check(test, &fdev->adev.dev, fdev->adev.dev.groups, "channel",
		    "5\n");

	dev = kunit_device_register(test, "obmf-intf");
	KUNIT_ASSERT_FALSE(test, IS_ERR(dev));
	dev_set_drvdata(dev, &f->tp);
	KUNIT_EXPECT_STREQ(test, obmf_intf_groups[0]->name, "obmf");
	sysfs_check(test, dev, obmf_intf_groups, "name", "bmc-card\n");
}

/*
 * The interface's obmf/name reads empty while discovery runs, whatever
 * the name field holds, and the device name once the table is set, here
 * after the late answer that follows the first read's timeout
 */
static void obmf_test_sysfs_name_early(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct device *dev;

	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->late_read = 1;
	f->late_ms = OBMF_DEFAULT_TIMEOUT_MS + OBMF_DEFAULT_TIMEOUT_MS / 2;
	dev = kunit_device_register(test, "obmf-intf");
	KUNIT_ASSERT_FALSE(test, IS_ERR(dev));
	dev_set_drvdata(dev, &f->tp);
	KUNIT_ASSERT_EQ(test, fake_probe(f), 0);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, 1));
	/* as a pass that has copied the name and not set the table yet */
	strscpy(f->core->device_name, "half");
	sysfs_check(test, dev, obmf_intf_groups, "name", "\n");

	flush_work(&f->core->bind_work);
	KUNIT_ASSERT_EQ(test, f->core->bind_err, 0);
	sysfs_check(test, dev, obmf_intf_groups, "name", "obmf-test\n");
}

/* The changes of obmf/state one transport's cores sent, as the hook saw */
#define STATE_EVS 8
#define STATE_ENV 40

static DEFINE_SPINLOCK(state_rec_lock);
static struct {
	struct obmf_transport *tp;
	unsigned int n;
	unsigned int no_file;
	char env[STATE_EVS][STATE_ENV];
} state_rec;

/* Set: the next change waits until obmf/state goes, a response wait at most */
static int state_send_held;
static DECLARE_COMPLETION(state_send_reached);

/* Whether obmf/state is in sysfs on @dev now */
static bool state_file(struct device *dev)
{
	struct kernfs_node *dir, *kn;

	dir = kernfs_find_and_get(dev->kobj.sd, "obmf");
	if (!dir)
		return false;
	kn = kernfs_find_and_get(dir, "state");
	kernfs_put(dir);
	if (!kn)
		return false;
	kernfs_put(kn);
	return true;
}

/*
 * Records each change and whether obmf/state was there as it was sent.
 * A held change waits until the file is gone or its time is up, then
 * looks for the file, as a change the work sends late would.
 */
static void state_hook(struct obmf_core *core, const char *env)
{
	bool mine, file;

	scoped_guard(spinlock_irqsave, &state_rec_lock)
		mine = core->tp == state_rec.tp;
	if (!mine)
		return;
	if (xchg(&state_send_held, 0)) {
		complete(&state_send_reached);
		read_poll_timeout(state_file, file, !file, 1000,
				  OBMF_DEFAULT_TIMEOUT_MS * 1000, false,
				  core->dev);
	}
	file = state_file(core->dev);
	guard(spinlock_irqsave)(&state_rec_lock);
	if (core->tp != state_rec.tp)
		return;
	if (state_rec.n < STATE_EVS)
		strscpy(state_rec.env[state_rec.n], env);
	state_rec.n++;
	if (!file)
		state_rec.no_file++;
}

static void state_unhook(void *data)
{
	WRITE_ONCE(obmf_core_kunit_state_hook, NULL);
	WRITE_ONCE(state_send_held, 0);
	guard(spinlock_irqsave)(&state_rec_lock);
	state_rec.tp = NULL;
}

/* Records what the cores of @f send from now on, a new core's too */
static void state_watch(struct kunit *test, struct obmf_fake *f)
{
	reinit_completion(&state_send_reached);
	scoped_guard(spinlock_irqsave, &state_rec_lock) {
		state_rec.tp = &f->tp;
		state_rec.n = 0;
		state_rec.no_file = 0;
	}
	WRITE_ONCE(obmf_core_kunit_state_hook, state_hook);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, state_unhook, NULL), 0);
}

/* The environments sent so far, space-separated, against @want */
static void state_seen(struct kunit *test, const char *want)
{
	char *got = kunit_kzalloc(test, STATE_EVS * STATE_ENV, GFP_KERNEL);
	unsigned int i, n, no_file;

	KUNIT_ASSERT_NOT_NULL(test, got);
	scoped_guard(spinlock_irqsave, &state_rec_lock) {
		n = state_rec.n;
		no_file = state_rec.no_file;
		for (i = 0; i < min(n, STATE_EVS); i++) {
			if (i)
				strcat(got, " ");
			strcat(got, state_rec.env[i]);
		}
	}
	KUNIT_EXPECT_LE(test, n, STATE_EVS);
	KUNIT_EXPECT_STREQ(test, got, want);
	/* Each one while obmf/state was there to read */
	KUNIT_EXPECT_EQ(test, no_file, 0);
}

/* The environments sent so far are @a or @b; used by memory device rows */
static void __maybe_unused state_seen_either(struct kunit *test, const char *a,
					     const char *b)
{
	char *got = kunit_kzalloc(test, STATE_EVS * STATE_ENV, GFP_KERNEL);
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, got);
	scoped_guard(spinlock_irqsave, &state_rec_lock) {
		for (i = 0; i < min(state_rec.n, STATE_EVS); i++) {
			if (i)
				strcat(got, " ");
			strcat(got, state_rec.env[i]);
		}
	}
	KUNIT_EXPECT_TRUE_MSG(test, !strcmp(got, a) || !strcmp(got, b), "%s",
			      got);
}

static unsigned int state_n(void)
{
	guard(spinlock_irqsave)(&state_rec_lock);
	return state_rec.n;
}

/*
 * Waits until @n changes were sent in all: the input the case waits for
 * changes before its work is queued, so a flush alone can come too early
 */
static void state_wait_n(struct kunit *test, unsigned int n)
{
	unsigned int got;

	KUNIT_EXPECT_EQ(test,
			read_poll_timeout(state_n, got, got >= n, 1000,
					  FAKE_WAIT_MS * 1000, false),
			0);
}

/* Once the core's own work ran: a change is sent from it */
static void state_sent(struct kunit *test, struct obmf_core *core,
		       const char *want)
{
	flush_work(&core->state_work);
	state_seen(test, want);
}

/*
 * A device that reads the interface's attributes of @f; a name of its
 * own each, as a case may take two and KUnit registers a driver per name
 */
static struct device *state_dev(struct kunit *test, struct obmf_fake *f)
{
	static atomic_t ids = ATOMIC_INIT(0);
	struct device *dev;
	char name[32];

	snprintf(name, sizeof(name), "obmf-state.%d", atomic_inc_return(&ids));
	dev = kunit_device_register(test, name);

	KUNIT_ASSERT_FALSE(test, IS_ERR(dev));
	dev_set_drvdata(dev, &f->tp);
	return dev;
}

#define state_check(test, dev, want) \
	sysfs_check(test, dev, obmf_intf_groups, "state", want "\n")

/*
 * Holds channel 0 the way the platform sees it: a read gets no answer in
 * its wait (the answer comes @late_ms after it), then the next read waits
 * its own wait for it and is refused
 */
static void state_hold_ch0(struct kunit *test, struct obmf_fake *f,
			   unsigned int late_ms, bool refuse)
{
	u8 buf[1];

	f->late_read = f->reads + 1;
	f->late_ms = late_ms;
	KUNIT_ASSERT_EQ(test, obmf_ctrl_read(f->core, 0, buf, 1), -ETIMEDOUT);
	if (refuse)
		KUNIT_ASSERT_EQ(test, obmf_ctrl_read(f->core, 0, buf, 1),
				-EBUSY);
}

static bool state_held(struct obmf_core *core)
{
	return READ_ONCE(core->ch0->slot.held);
}

/* The two values of obmf/state, in the order of enum obmf_intf_state */
static void obmf_test_state_names(struct kunit *test)
{
	static const char *const want[OBMF_INTF_NR] = { "live", "needs_reset" };
	int i;

	for (i = 0; i < OBMF_INTF_NR; i++)
		KUNIT_EXPECT_STREQ_MSG(test, obmf_intf_state_name(i), want[i],
				       "%d", i);
}

/*
 * obmf/state reads "live" while discovery runs (here past a late answer)
 * and once the function devices are added, and sends nothing
 */
static void obmf_test_state_bind(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct device *dev = state_dev(test, f);

	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->late_read = 1;
	f->late_ms = OBMF_DEFAULT_TIMEOUT_MS + OBMF_DEFAULT_TIMEOUT_MS / 2;
	state_watch(test, f);
	KUNIT_ASSERT_EQ(test, fake_probe(f), 0);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, 1));
	state_check(test, dev, "live");

	flush_work(&f->core->bind_work);
	KUNIT_ASSERT_EQ(test, f->core->bind_err, 0);
	state_check(test, dev, "live");
	state_sent(test, f->core, "");
}

static struct obmf_fake *state_live_f;

/*
 * Between the LIVE edge and added: the transport fails, and the failure's
 * own change runs to its end while the core still reads live
 */
static void state_live_hook(struct obmf_core *core)
{
	struct obmf_fake *f = state_live_f;

	if (!f || core->tp != &f->tp)
		return;
	state_live_f = NULL;
	obmf_core_fatal(core, -EIO);
	flush_work(&core->state_work);
}

static void state_live_off(void *data)
{
	WRITE_ONCE(obmf_core_kunit_live_hook, NULL);
	state_live_f = NULL;
}

/*
 * A failure between the LIVE edge and the function devices' add, whose
 * own change found the core not added, is sent once the core is added
 */
static void obmf_test_state_live_fatal(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct device *dev = state_dev(test, f);
	int ret;

	fake_layout(f, core_chans, ARRAY_SIZE(core_chans));
	state_watch(test, f);
	state_live_f = f;
	ret = kunit_add_action_or_reset(test, state_live_off, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	WRITE_ONCE(obmf_core_kunit_live_hook, state_live_hook);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	WRITE_ONCE(obmf_core_kunit_live_hook, NULL);
	KUNIT_EXPECT_NULL(test, state_live_f);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_FAILED);
	state_check(test, dev, "needs_reset");
	state_sent(test, f->core, "OBMF_STATE=needs_reset");
}

/*
 * A held channel 0 needs a reset from the first request refused for the
 * reply it owes, not from the timeout: a reply that is only late sends
 * nothing. The late reply ends it: one change each way.
 */
static void obmf_test_state_ch0_held(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct device *dev = state_dev(test, f);
	u8 buf[1];

	flush_work(&f->core->state_work);
	state_watch(test, f);
	state_check(test, dev, "live");

	/* The refusal comes a wait before the late answer */
	state_hold_ch0(test, f, 3 * OBMF_DEFAULT_TIMEOUT_MS, false);
	KUNIT_EXPECT_TRUE(test, state_held(f->core));
	state_check(test, dev, "live");
	state_sent(test, f->core, "");

	KUNIT_ASSERT_EQ(test, obmf_ctrl_read(f->core, 0, buf, 1), -EBUSY);
	state_check(test, dev, "needs_reset");
	state_sent(test, f->core, "OBMF_STATE=needs_reset");

	state_wait_n(test, 2);
	state_check(test, dev, "live");
	state_sent(test, f->core, "OBMF_STATE=needs_reset OBMF_STATE=live");
	/* The refusal ends with the hold: no later read pairs it with a new one */
	KUNIT_EXPECT_FALSE(test, READ_ONCE(f->core->ch0->slot.held_told));

	/* A new hold starts unrefused: the last one's refusal is not kept */
	state_hold_ch0(test, f, 10 * OBMF_DEFAULT_TIMEOUT_MS, false);
	state_check(test, dev, "live");
	state_sent(test, f->core, "OBMF_STATE=needs_reset OBMF_STATE=live");
}

/*
 * A signal that leaves the value as it was sends nothing: on a live core,
 * and while channel 0 is held and stays held
 */
static void obmf_test_state_no_change(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);

	flush_work(&f->core->state_work);
	state_watch(test, f);
	obmf_core_signal(f->core);
	state_sent(test, f->core, "");

	state_hold_ch0(test, f, 10 * OBMF_DEFAULT_TIMEOUT_MS, true);
	state_sent(test, f->core, "OBMF_STATE=needs_reset");
	obmf_core_signal(f->core);
	state_sent(test, f->core, "OBMF_STATE=needs_reset");
}

/*
 * A transport failure needs a reset, one change; a second failure sends
 * none. With channel 0 held, the failure ends the hold and the value
 * stays: a new cause sends nothing.
 */
static void obmf_test_state_failed(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct device *dev = state_dev(test, f);

	flush_work(&f->core->state_work);
	state_watch(test, f);
	obmf_core_fatal(f->core, -EIO);
	state_check(test, dev, "needs_reset");
	state_sent(test, f->core, "OBMF_STATE=needs_reset");
	obmf_core_fatal(f->core, -EPROTO);
	state_sent(test, f->core, "OBMF_STATE=needs_reset");

	f = core_setup(test, 0);
	dev = state_dev(test, f);
	flush_work(&f->core->state_work);
	state_watch(test, f);
	state_hold_ch0(test, f, 10 * OBMF_DEFAULT_TIMEOUT_MS, true);
	state_sent(test, f->core, "OBMF_STATE=needs_reset");
	obmf_core_fatal(f->core, -EIO);
	KUNIT_EXPECT_FALSE(test, state_held(f->core));
	state_check(test, dev, "needs_reset");
	state_sent(test, f->core, "OBMF_STATE=needs_reset");
}

/*
 * A failed discovery reads "live" and sends nothing: the interface's
 * unbind, which the release asks for, is its signal
 */
static void obmf_test_state_discovery_failed(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct device *dev = state_dev(test, f);
	bool entered;

	fake_layout(f, disc_chans, ARRAY_SIZE(disc_chans));
	f->read_ret = -ENODEV;
	f->release_hold = true;
	state_watch(test, f);
	KUNIT_ASSERT_EQ(test, fake_probe(f), 0);
	entered = fake_wait_done(&f->release_entered);
	KUNIT_EXPECT_TRUE(test, entered);
	if (entered) {
		state_seen(test, "");
		state_check(test, dev, "live");
	}
	complete(&f->release_go);
	flush_work(&f->core->bind_work);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->releases), 1);
	state_sent(test, f->core, "");
}

/*
 * No change is sent once the unbind starts, though the unbind ends the
 * hold (software unbind, then an unplug); a new bind reads "live" and
 * sends nothing until its own hold
 */
static void obmf_test_state_unbind(struct kunit *test)
{
	static const char *const two =
		"OBMF_STATE=needs_reset OBMF_STATE=needs_reset";
	struct obmf_fake *f = core_setup(test, 0);
	struct device *dev = state_dev(test, f);

	flush_work(&f->core->state_work);
	state_watch(test, f);
	state_hold_ch0(test, f, 10 * OBMF_DEFAULT_TIMEOUT_MS, true);
	state_sent(test, f->core, "OBMF_STATE=needs_reset");
	fake_unbind(f);
	state_seen(test, "OBMF_STATE=needs_reset");

	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	state_check(test, dev, "live");
	state_sent(test, f->core, "OBMF_STATE=needs_reset");

	state_hold_ch0(test, f, 10 * OBMF_DEFAULT_TIMEOUT_MS, true);
	state_sent(test, f->core, two);
	f->attached = false;
	fake_unbind(f);
	state_seen(test, two);
}

static struct obmf_fake *state_unbind_f;
static unsigned int state_unbind_ends;

/*
 * As the unbind starts: the late reply comes now and ends the hold, and a
 * change its signal could queue runs here, not after the unbind's waits
 */
static void state_unbind_hook(struct obmf_core *core)
{
	struct obmf_fake *f = state_unbind_f;
	int i;

	if (!f || core->tp != &f->tp)
		return;
	for (i = 0; i < FAKE_DEFER; i++)
		flush_delayed_work(&f->defer[i].work);
	if (!state_held(core))
		state_unbind_ends++;
	flush_work(&core->state_work);
}

static void state_unbind_off(void *data)
{
	WRITE_ONCE(obmf_core_kunit_unbind_hook, NULL);
	state_unbind_f = NULL;
}

/*
 * A late reply that ends the hold as the unbind starts sends nothing
 * (software unbind, then an unplug): no change is sent once the unbind
 * starts, whatever ends the hold
 */
static void obmf_test_state_unbind_reply(struct kunit *test)
{
	static const char *const two =
		"OBMF_STATE=needs_reset OBMF_STATE=needs_reset";
	struct obmf_fake *f = core_setup(test, 0);
	int ret;

	flush_work(&f->core->state_work);
	state_watch(test, f);
	state_unbind_ends = 0;
	state_unbind_f = f;
	ret = kunit_add_action_or_reset(test, state_unbind_off, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	WRITE_ONCE(obmf_core_kunit_unbind_hook, state_unbind_hook);

	state_hold_ch0(test, f, 10 * OBMF_DEFAULT_TIMEOUT_MS, true);
	state_sent(test, f->core, "OBMF_STATE=needs_reset");
	fake_unbind(f);
	KUNIT_EXPECT_EQ(test, state_unbind_ends, 1);
	state_seen(test, "OBMF_STATE=needs_reset");

	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	state_hold_ch0(test, f, 10 * OBMF_DEFAULT_TIMEOUT_MS, true);
	state_sent(test, f->core, two);
	f->attached = false;
	fake_unbind(f);
	KUNIT_EXPECT_EQ(test, state_unbind_ends, 2);
	state_seen(test, two);
}

/*
 * A suspend and a resume send nothing and keep the value, with and
 * without channel 0 held: the hold is kept across them
 */
static void obmf_test_state_suspend(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct device *dev = state_dev(test, f);

	flush_work(&f->core->state_work);
	state_watch(test, f);
	KUNIT_EXPECT_EQ(test, obmf_core_quiesce(f->core), 0);
	state_check(test, dev, "live");
	KUNIT_ASSERT_EQ(test, obmf_core_resume(f->core), 0);
	state_check(test, dev, "live");
	state_sent(test, f->core, "");

	state_hold_ch0(test, f, 10 * OBMF_DEFAULT_TIMEOUT_MS, true);
	state_sent(test, f->core, "OBMF_STATE=needs_reset");
	KUNIT_EXPECT_EQ(test, obmf_core_quiesce(f->core), 0);
	state_check(test, dev, "needs_reset");
	KUNIT_ASSERT_EQ(test, obmf_core_resume(f->core), 0);
	KUNIT_EXPECT_TRUE(test, state_held(f->core));
	state_check(test, dev, "needs_reset");
	state_sent(test, f->core, "OBMF_STATE=needs_reset");
}

/*
 * A driver of the fake's device on its own bus, which the driver core
 * binds and unbinds with the groups it adds for the USB driver; its
 * probe and remove do what the USB driver's do
 */
static struct obmf_fake *state_drv_f;
static bool state_drv_late;

static int state_drv_probe(struct device *dev)
{
	struct obmf_fake *f = state_drv_f;
	int ret;

	if (!f || dev != f->tp.dev)
		return -ENODEV;
	/* A new probe, as fake_probe(): a failed one stopped the transport */
	WRITE_ONCE(f->stopped, false);
	WRITE_ONCE(f->quiesced, false);
	dev_set_drvdata(dev, &f->tp);
	f->core = obmf_core_create(&f->tp);
	if (!f->core)
		return -ENOMEM;
	ret = obmf_core_bind(f->core);
	if (ret) {
		obmf_core_unbind(f->core, false);
		f->core = NULL;
		return ret;
	}
	/* A probe that returns late: discovery and its change come first */
	if (state_drv_late) {
		flush_work(&f->core->bind_work);
		flush_work(&f->core->state_work);
	}
	return 0;
}

static int state_drv_remove(struct device *dev)
{
	fake_unbind(state_drv_f);
	return 0;
}

static void state_drv_off(void *data)
{
	driver_unregister(data);
	state_drv_f = NULL;
}

/* Registers the driver for @f; the fake's device stays unbound */
static struct device_driver *state_drv(struct kunit *test, struct obmf_fake *f,
				       bool late)
{
	struct device_driver *drv =
		kunit_kzalloc(test, sizeof(*drv), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, drv);
	drv->name = "obmf-state";
	drv->bus = f->tp.dev->bus;
	drv->owner = THIS_MODULE;
	drv->probe = state_drv_probe;
	drv->remove = state_drv_remove;
	drv->dev_groups = obmf_usb_kunit_dev_groups();
	state_drv_f = f;
	state_drv_late = late;
	KUNIT_ASSERT_EQ(test, driver_register(drv), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, state_drv_off, drv), 0);
	/* KUnit binds its devices to a driver of its own */
	device_release_driver(f->tp.dev);
	return drv;
}

/*
 * A probe that returns after discovery and after the change of a failure
 * since the LIVE edge was sent: obmf/state was there to read when it was
 * sent, not only once the driver core bound the driver; the unbind
 * removes it
 */
static void obmf_test_state_file_probe(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct device_driver *drv;
	int ret;

	fake_layout(f, core_chans, ARRAY_SIZE(core_chans));
	state_watch(test, f);
	state_live_f = f;
	ret = kunit_add_action_or_reset(test, state_live_off, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	drv = state_drv(test, f, true);
	WRITE_ONCE(obmf_core_kunit_live_hook, state_live_hook);
	KUNIT_ASSERT_EQ(test, device_driver_attach(drv, f->tp.dev), 0);
	WRITE_ONCE(obmf_core_kunit_live_hook, NULL);
	KUNIT_EXPECT_NULL(test, state_live_f);
	state_seen(test, "OBMF_STATE=needs_reset");
	KUNIT_EXPECT_TRUE(test, state_file(f->tp.dev));
	state_check(test, f->tp.dev, "needs_reset");

	device_release_driver(f->tp.dev);
	KUNIT_EXPECT_NULL(test, f->core);
	KUNIT_EXPECT_FALSE(test, state_file(f->tp.dev));
	state_seen(test, "OBMF_STATE=needs_reset");
}

/*
 * A change pending as the driver core unbinds the driver, sent after the
 * driver core removed the groups it added and before the driver's remove
 * stops the work, if such a gap exists: it is sent with obmf/state there
 */
static void obmf_test_state_file_unbind(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct device_driver *drv;

	fake_layout(f, core_chans, ARRAY_SIZE(core_chans));
	drv = state_drv(test, f, false);
	KUNIT_ASSERT_EQ(test, device_driver_attach(drv, f->tp.dev), 0);
	flush_work(&f->core->bind_work);
	KUNIT_ASSERT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);
	flush_work(&f->core->state_work);
	state_watch(test, f);

	WRITE_ONCE(state_send_held, 1);
	obmf_core_fatal(f->core, -EIO);
	KUNIT_ASSERT_TRUE(test, fake_wait_done(&state_send_reached));
	device_release_driver(f->tp.dev);
	KUNIT_EXPECT_NULL(test, f->core);
	KUNIT_EXPECT_FALSE(test, state_file(f->tp.dev));
	state_seen(test, "OBMF_STATE=needs_reset");
}

/*
 * A probe whose transport does not start leaves no obmf group behind, so
 * the next probe adds it again
 */
static void obmf_test_state_file_probe_fail(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct device_driver *drv;

	fake_layout(f, core_chans, ARRAY_SIZE(core_chans));
	drv = state_drv(test, f, false);
	f->start_ret = -EIO;
	KUNIT_EXPECT_EQ(test, device_driver_attach(drv, f->tp.dev), -EIO);
	KUNIT_EXPECT_NULL(test, f->core);
	KUNIT_EXPECT_FALSE(test, state_file(f->tp.dev));

	f->start_ret = 0;
	KUNIT_ASSERT_EQ(test, device_driver_attach(drv, f->tp.dev), 0);
	KUNIT_EXPECT_TRUE(test, state_file(f->tp.dev));
	flush_work(&f->core->bind_work);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);
	state_check(test, f->tp.dev, "live");
}

/*
 * Only a GPIO, an I2C controller, a serial, an SPI controller or an MMIO
 * channel the device serves gets a function device; every other type,
 * and those with another role, is discovered and left without one
 */
static void obmf_test_no_fdev(struct kunit *test)
{
	static const struct test_chan c[] = {
		{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, "i2c", 516, 0,
		  2 },
		{ OBMF_TYPE_MMIO, OBMF_ROLE_CONSUMER, "mmioc", 516 },
		{ OBMF_TYPE_MMIO, OBMF_ROLE_SYMMETRIC, "mmios", 516 },
		{ OBMF_TYPE_I2C_TARGET, OBMF_ROLE_PRODUCER, "i2ct", 516 },
		{ OBMF_TYPE_I3C, OBMF_ROLE_PRODUCER, "i3c", 516 },
		{ OBMF_TYPE_IPMI, OBMF_ROLE_PRODUCER, "ipmi", 516 },
		{ OBMF_TYPE_SPI, OBMF_ROLE_CONSUMER, "spic", 516 },
		{ OBMF_TYPE_IO, OBMF_ROLE_PRODUCER, "io", 516 },
		{ OBMF_TYPE_MEMDEV, OBMF_ROLE_PRODUCER, "memdev", 516 },
		{ OBMF_TYPE_TPM, OBMF_ROLE_PRODUCER, "tpm", 516 },
		{ OBMF_TYPE_RTC, OBMF_ROLE_PRODUCER, "rtc", 516 },
		{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_CONSUMER, "i2cc", 516, 0,
		  2 },
		{ OBMF_TYPE_GPIO, OBMF_ROLE_CONSUMER, "gpioc", 516 },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_CONSUMER, "uartc", 516 },
	};
	static const struct test_chan mmio[] = {
		{ OBMF_TYPE_MMIO, OBMF_ROLE_PRODUCER, "mmio", 516 },
	};
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct obmf_fdev *fdev;
	int i;

	fake_layout(f, c, ARRAY_SIZE(c));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_EXPECT_NOT_NULL(test, chan(f, 1)->fdev);
	for (i = 1; i < ARRAY_SIZE(c); i++)
		KUNIT_EXPECT_NULL_MSG(test, chan(f, i + 1)->fdev, "%s",
				      c[i].name);

	/* An MMIO channel the device produces gets "mmio" */
	f = fake_create(test, FAKE_MAX_MSG, 0);
	fake_layout(f, mmio, ARRAY_SIZE(mmio));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	fdev = chan(f, 1)->fdev;
	KUNIT_ASSERT_NOT_NULL(test, fdev);
	KUNIT_EXPECT_STREQ(test, fdev->adev.name, "test-mmio");
	KUNIT_EXPECT_PTR_EQ(test, fdev->info, &chan(f, 1)->info);
}

/* Each SPI controller channel gets its own obmf.spi device */
static void obmf_test_spi_fdev(struct kunit *test)
{
	static const struct test_chan c[] = {
		{ OBMF_TYPE_SPI, OBMF_ROLE_PRODUCER, "spi0", 516, 0, 20 },
		{ OBMF_TYPE_SPI, OBMF_ROLE_PRODUCER, "spi1", 516, 0, 20 },
	};
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct obmf_fdev *a, *b;

	fake_layout(f, c, ARRAY_SIZE(c));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	a = chan(f, 1)->fdev;
	b = chan(f, 2)->fdev;
	KUNIT_ASSERT_NOT_NULL(test, a);
	KUNIT_ASSERT_NOT_NULL(test, b);
	KUNIT_EXPECT_STREQ(test, a->adev.name, "test-spi");
	KUNIT_EXPECT_STREQ(test, b->adev.name, "test-spi");
	KUNIT_EXPECT_NE(test, a->adev.id, b->adev.id);
	KUNIT_EXPECT_PTR_EQ(test, a->info, &chan(f, 1)->info);
	KUNIT_EXPECT_PTR_EQ(test, b->info, &chan(f, 2)->info);
}

/*
 * A memory device channel the host produces (role 1) gets a function
 * device, "memdev_host"; one the device produces (role 0) or a symmetric
 * one (role 2) gets none
 */
static void obmf_test_memdev_fdev_roles(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct obmf_fdev *fdev;

	fake_layout(f, memdev_chans, ARRAY_SIZE(memdev_chans));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_EXPECT_NULL(test, chan(f, 1)->fdev);
	KUNIT_EXPECT_NULL(test, chan(f, 3)->fdev);
	fdev = chan(f, 2)->fdev;
	KUNIT_ASSERT_NOT_NULL(test, fdev);
	KUNIT_EXPECT_STREQ(test, fdev->adev.name, "test-memdev_host");
	KUNIT_EXPECT_PTR_EQ(test, fdev->info, &chan(f, 2)->info);
	KUNIT_EXPECT_EQ(test, fdev->info->role, OBMF_ROLE_CONSUMER);
	/* its counters come with the device */
	if (IS_ENABLED(CONFIG_DEBUG_FS)) {
		KUNIT_EXPECT_FALSE(test, dbg_has(f->core->dbg, "ch1"));
		KUNIT_EXPECT_TRUE(test, dbg_has(f->core->dbg, "ch2"));
		KUNIT_EXPECT_FALSE(test, dbg_has(f->core->dbg, "ch3"));
	}
}

static struct kunit_case obmf_bus_cases[] = {
	KUNIT_CASE(obmf_test_debugfs),
	KUNIT_CASE(obmf_test_labels),
	KUNIT_CASE(obmf_test_sysfs_names),
	KUNIT_CASE_SLOW(obmf_test_sysfs_name_early),
	KUNIT_CASE(obmf_test_state_names),
	KUNIT_CASE_SLOW(obmf_test_state_bind),
	KUNIT_CASE(obmf_test_state_live_fatal),
	KUNIT_CASE_SLOW(obmf_test_state_ch0_held),
	KUNIT_CASE_SLOW(obmf_test_state_no_change),
	KUNIT_CASE_SLOW(obmf_test_state_failed),
	KUNIT_CASE(obmf_test_state_discovery_failed),
	KUNIT_CASE_SLOW(obmf_test_state_unbind),
	KUNIT_CASE_SLOW(obmf_test_state_unbind_reply),
	KUNIT_CASE_SLOW(obmf_test_state_suspend),
	KUNIT_CASE(obmf_test_state_file_probe),
	KUNIT_CASE_SLOW(obmf_test_state_file_unbind),
	KUNIT_CASE(obmf_test_state_file_probe_fail),
	KUNIT_CASE(obmf_test_no_fdev),
	KUNIT_CASE(obmf_test_spi_fdev),
	KUNIT_CASE(obmf_test_memdev_fdev_roles),
	KUNIT_CASE(obmf_test_devres_order),
	KUNIT_CASE(obmf_test_lazy_bufs_on_enable),
	KUNIT_CASE(obmf_test_lazy_unbound_dreq),
	KUNIT_CASE(obmf_test_lazy_enable_nomem),
	KUNIT_CASE(obmf_test_lazy_bare_after_enable),
	KUNIT_CASE(obmf_test_lazy_dreq_too_large),
	KUNIT_CASE(obmf_test_answer_resp_limit),
	KUNIT_CASE(obmf_test_dreq_req_limit),
	KUNIT_CASE(obmf_test_resp_limit_rx),
	KUNIT_CASE(obmf_test_consumer_enable_on_publish),
	KUNIT_CASE(obmf_test_consumer_disable_on_unbind),
	KUNIT_CASE(obmf_test_consumer_disable_silent),
	KUNIT_CASE(obmf_test_consumer_enable_fails),
	KUNIT_CASE(obmf_test_consumer_left_on),
	KUNIT_CASE(obmf_test_of_nodes),
	KUNIT_CASE(obmf_test_of_misnamed),
	KUNIT_CASE(obmf_test_of_disabled),
	KUNIT_CASE(obmf_test_swnodes),
	KUNIT_CASE(obmf_test_swnode_misnamed),
	KUNIT_CASE(obmf_test_fake_names),
	{}
};

static struct kunit_suite obmf_bus_suite = {
	.name = "obmf-bus",
	.test_cases = obmf_bus_cases,
};

#define ER_RECS 256

struct er_rec {
	enum obmf_event ev;
	int ch;
	long a;
	long b;
	struct ratelimit_state *rs;
};

/* test->priv of the obmf-report suite */
struct er_ctx {
	struct test_log log; /* first: test_log_start() takes test->priv */
	unsigned int n;
	struct er_rec rec[ER_RECS];
};

/* Records the events raised on the case's own thread, in its interrupts too */
static void er_stub(struct device *dev, enum obmf_event ev, int ch, long a,
		    long b, struct ratelimit_state *rs, const char *func)
{
	struct er_ctx *x = kunit_get_current_test()->priv;

	if (x->n < ER_RECS)
		x->rec[x->n] = (struct er_rec){
			.ev = ev, .ch = ch, .a = a, .b = b, .rs = rs
		};
	x->n++;
}

/* From now on, record the events of the case's thread instead of logging */
static struct er_ctx *er_start(struct kunit *test)
{
	struct er_ctx *x = test->priv;

	x->n = 0;
	kunit_activate_static_stub(test, obmf_report_log, er_stub);
	return x;
}

/* Recorded events @ev */
static int er_seen(struct er_ctx *x, enum obmf_event ev)
{
	unsigned int i;
	int n = 0;

	for (i = 0; i < min(x->n, ER_RECS); i++)
		if (x->rec[i].ev == ev)
			n++;
	return n;
}

static int obmf_report_test_init(struct kunit *test)
{
	struct er_ctx *x;

	x = kunit_kzalloc(test, sizeof(*x), GFP_KERNEL);
	if (!x)
		return -ENOMEM;
	test_log_init(test, &x->log);
	return 0;
}

/* Lines of @log, within 1 s, that contain the text @fmt prints */
static __printf(3, 4) int er_lines(struct kunit *test, struct test_log *log,
				   const char *fmt, ...)
{
	char text[TEST_LOG_LINE];
	va_list args;

	va_start(args, fmt);
	vsnprintf(text, sizeof(text), fmt, args);
	va_end(args);
	return test_log_wait(test, log, text, 1, 1000);
}

/*
 * A fatal stop is one event, with no rate limit as the state
 * machine bounds it; a second fatal error is none, and later requests
 * fail -EIO.
 */
static void obmf_test_report_fatal(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct er_ctx *x = er_start(test);
	size_t rlen;
	u8 resp[8];

	obmf_core_fatal(f->core, -EPROTO);
	obmf_core_fatal(f->core, -EIO);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_FATAL), 1);
	KUNIT_ASSERT_EQ(test, x->n, 1);
	KUNIT_EXPECT_EQ(test, x->rec[0].ev, OBMF_EV_FATAL);
	KUNIT_EXPECT_EQ(test, x->rec[0].a, -EPROTO);
	KUNIT_EXPECT_NULL(test, x->rec[0].rs);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp),
					&rlen, 0),
			-EIO);
	KUNIT_EXPECT_EQ(test, er_seen(x, OBMF_EV_FATAL), 1);
}

/*
 * After a fatal stop a published driver's failed operation
 * runs once, from a work, and the state errno it reads is -EIO; one
 * published later is refused; none runs after unpublishing.
 */
static void obmf_test_report_failed_op(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct obmf_test_fn *fn = test_fn_publish(f, ch);

	KUNIT_EXPECT_EQ(test, obmf_fdev_errno(&fn->fdev), 0);
	KUNIT_EXPECT_EQ(test, obmf_core_quiesce(f->core), 0);
	KUNIT_EXPECT_EQ(test, obmf_fdev_errno(&fn->fdev), -EAGAIN);
	KUNIT_ASSERT_EQ(test, obmf_core_resume(f->core), 0);
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, atomic_read(&fn->failed), 0);

	obmf_core_fatal(f->core, -EPROTO);
	obmf_core_fatal(f->core, -EIO);
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, atomic_read(&fn->failed), 1);
	KUNIT_EXPECT_TRUE(test, fn->failed_in_work);
	KUNIT_EXPECT_EQ(test, fn->failed_errno, -EIO);
	KUNIT_EXPECT_EQ(test, obmf_fdev_errno(&fn->fdev), -EIO);
}

/* No failed operation for a driver no longer published */
static void obmf_test_report_failed_unpublished(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct obmf_test_fn *fn = test_fn_publish(f, ch);

	scoped_guard(mutex, &ch->dispatch_lock) {
		ch->ops = NULL;
		ch->publisher = NULL;
	}
	obmf_core_fatal(f->core, -EPROTO);
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, atomic_read(&fn->failed), 0);
}

/* The end of the line of a read response without the head */
#define ER_NO_HEAD \
	" bytes without the 2-byte head of OBMF-ICP 1.0.0 Table 5, accepted as data only"
/* The end of the line of a write response without the head */
#define ER_NO_HEAD_W \
	" without the 2-byte head of OBMF-ICP 1.0.0 Table 5, accepted"

/*
 * The text each event logs, and its count. The transport's
 * events have no fake here: raised directly, they check the text.
 */
static void obmf_test_report_text(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_core *core = f->core;
	struct test_log *log = test_log_start(test, core->dev);
	int n;

	obmf_report(core, core->dev, OBMF_EV_IN_STALL, -1, 0, 0);
	KUNIT_EXPECT_EQ(test, er_lines(test, log, "bulk in stalled"), 1);
	obmf_report(core, core->dev, OBMF_EV_OUT_STALL, -1, 0, 0);
	KUNIT_EXPECT_EQ(test, er_lines(test, log, "bulk out stalled"), 1);
	obmf_report(core, core->dev, OBMF_EV_IN_CLEAR_HALT, -1, -EPROTO, 0);
	KUNIT_EXPECT_EQ(test,
			er_lines(test, log, "bulk in clear halt failed: %pe",
				 ERR_PTR(-EPROTO)),
			1);
	obmf_report(core, core->dev, OBMF_EV_OUT_CLEAR_HALT, -1, -EPIPE, 0);
	KUNIT_EXPECT_EQ(test,
			er_lines(test, log, "bulk out clear halt failed: %pe",
				 ERR_PTR(-EPIPE)),
			1);
	obmf_report(core, core->dev, OBMF_EV_IN_OVERFLOW, -1, 4104, 0);
	KUNIT_EXPECT_EQ(test,
			er_lines(test, log,
				 "bulk in overflow: more than 4104 bytes"),
			1);
	obmf_report(core, core->dev, OBMF_EV_IN_STALL, -1, 1, 0);
	KUNIT_EXPECT_EQ(test, er_lines(test, log, "interrupt in stalled"), 1);
	obmf_report(core, core->dev, OBMF_EV_IN_CLEAR_HALT, -1, -EPROTO, 1);
	KUNIT_EXPECT_EQ(test,
			er_lines(test, log,
				 "interrupt in clear halt failed: %pe",
				 ERR_PTR(-EPROTO)),
			1);
	obmf_report(core, core->dev, OBMF_EV_IN_OVERFLOW, -1, 64, 1);
	KUNIT_EXPECT_EQ(test,
			er_lines(test, log,
				 "interrupt in overflow: more than 64 bytes"),
			1);
	KUNIT_EXPECT_EQ(test, ev_cnt(core, OBMF_EV_IN_STALL), 2);
	KUNIT_EXPECT_EQ(test, ev_cnt(core, OBMF_EV_OUT_CLEAR_HALT), 1);

	obmf_report(core, core->dev, OBMF_EV_NO_RESPONSE, 2, 1000, 0);
	n = er_lines(test, log, "channel 2: no response in 1000 ms");
	KUNIT_EXPECT_EQ(test, n, 1);
	obmf_report(core, core->dev, OBMF_EV_DEVICE_ERROR, 2, 0x04, 0);
	KUNIT_EXPECT_EQ(test,
			er_lines(test, log, "channel 2: device error 0x4"), 1);
	obmf_report(core, core->dev, OBMF_EV_BAD_RESPONSE, 2, 5, 0);
	KUNIT_EXPECT_EQ(test,
			er_lines(test, log, "channel 2: bad response, 5 bytes"),
			1);
	obmf_report(core, core->dev, OBMF_EV_RX_SHORT, -1, 3, 0);
	n = er_lines(test, log, "malformed message: short, 3 bytes");
	KUNIT_EXPECT_EQ(test, n, 1);
	obmf_report(core, core->dev, OBMF_EV_RX_OVERSIZE, -1, 9, 1);
	n = er_lines(test, log, "malformed message: %s, 9 of 1 bytes",
		     "size over the transfer");
	KUNIT_EXPECT_EQ(test, n, 1);
	obmf_report(core, core->dev, OBMF_EV_RX_TRAILING, -1, 2, 0);
	n = er_lines(test, log, "malformed message: trailing bytes, 2");
	KUNIT_EXPECT_EQ(test, n, 1);
	obmf_report(core, core->dev, OBMF_EV_RX_NO_CHANNEL, 200, 0, 0);
	KUNIT_EXPECT_EQ(test,
			er_lines(test, log, "message for unknown channel 200"),
			1);
	obmf_report(core, core->dev, OBMF_EV_BAD_DREQ, 5, 2, 0);
	KUNIT_EXPECT_EQ(test,
			er_lines(test, log,
				 "channel 5: bad device request, 2 bytes"),
			1);
	obmf_report(core, core->dev, OBMF_EV_ANSWER_NOT_SENT, 2, -EPROTO, 0);
	KUNIT_EXPECT_EQ(test,
			er_lines(test, log, "channel 2: answer not sent: %pe",
				 ERR_PTR(-EPROTO)),
			1);
	obmf_report_bounded(core, core->dev, OBMF_EV_CH_HEALTH, 3, 15, 1);
	KUNIT_EXPECT_EQ(test,
			er_lines(test, log,
				 "channel 3: health 15, error indicator 1"),
			1);
	obmf_report(core, core->dev, OBMF_EV_QUEUE_FULL, 4, 1, 0);
	n = er_lines(test, log,
		     "channel 4: device request queue full, request refused");
	KUNIT_EXPECT_EQ(test, n, 1);
	obmf_report(core, core->dev, OBMF_EV_QUEUE_FULL, 2, 0, 0);
	n = er_lines(test, log,
		     "channel 2: device request queue full, request dropped");
	KUNIT_EXPECT_EQ(test, n, 1);
	obmf_report(core, core->dev, OBMF_EV_DREQ_TOO_LARGE, 3, 4101, 4100);
	n = er_lines(test, log,
		     "channel 3: device request of 4101 bytes, limit 4100");
	KUNIT_EXPECT_EQ(test, n, 1);
	obmf_report(core, core->dev, OBMF_EV_TX_DROPPED, 5, 4, -EIO);
	n = er_lines(test, log, "dropped 4 bytes: %pe", ERR_PTR(-EIO));
	KUNIT_EXPECT_EQ(test, n, 1);
	obmf_report(core, core->dev, OBMF_EV_GPIO_SET, 3, 7, -EBUSY);
	n = er_lines(test, log, "cannot set line 7: %pe", ERR_PTR(-EBUSY));
	KUNIT_EXPECT_EQ(test, n, 1);
	obmf_report(core, core->dev, OBMF_EV_GPIO_SET, 3, -1, -EIO);
	n = er_lines(test, log, "cannot set lines: %pe", ERR_PTR(-EIO));
	KUNIT_EXPECT_EQ(test, n, 1);
	obmf_report(core, core->dev, OBMF_EV_GPIO_IRQ, 3, 9, -EIO);
	n = er_lines(test, log, "cannot configure the interrupt of line 9: %pe",
		     ERR_PTR(-EIO));
	KUNIT_EXPECT_EQ(test, n, 1);
	obmf_report(core, core->dev, OBMF_EV_MEMDEV_REFUSED, 1, 0x43, 0x100);
	n = er_lines(test, log, "request refused: status 0x43, address 0x100");
	KUNIT_EXPECT_EQ(test, n, 1);
	obmf_report_bounded(core, core->dev, OBMF_EV_MMIO_NO_HEAD, 7, 4, 0);
	n = er_lines(test, log, "channel 7: MMIO read response of 4%s",
		     ER_NO_HEAD);
	KUNIT_EXPECT_EQ(test, n, 1);
	obmf_report_bounded(core, core->dev, OBMF_EV_MMIO_NO_HEAD, 7, 0, 1);
	n = er_lines(test, log, "channel 7: MMIO write response%s",
		     ER_NO_HEAD_W);
	KUNIT_EXPECT_EQ(test, n, 1);
	obmf_report_bounded(core, core->dev, OBMF_EV_EARLY_UNANSWERED, -1, 2,
			    0);
	n = er_lines(test, log,
		     "2 device requests not answered: reset the device");
	KUNIT_EXPECT_EQ(test, n, 1);
	obmf_report(core, core->dev, OBMF_EV_NOTIFY_RESPONSE, 2, 0, 0);
	n = er_lines(test, log, "channel 2: response on interrupt in, dropped");
	KUNIT_EXPECT_EQ(test, n, 1);
	obmf_report(core, core->dev, OBMF_EV_NOTIFY_UNEXPECTED, 5, 0, 0);
	n = er_lines(test, log,
		     "channel 5: unexpected request on interrupt in, delivered");
	KUNIT_EXPECT_EQ(test, n, 1);

	obmf_core_fatal(f->core, -EPROTO);
	KUNIT_EXPECT_EQ(test,
			er_lines(test, log,
				 "transport failed: %pe, device stopped",
				 ERR_PTR(-EPROTO)),
			1);
}

/* Events the core counted, of every kind but @but */
static long er_total(struct obmf_core *core, enum obmf_event but)
{
	long n = 0;
	int i;

	for (i = 0; i < OBMF_EV_NR; i++)
		if (i != but)
			n += ev_cnt(core, i);
	return n;
}

static int er_req(struct obmf_channel *ch, unsigned int timeout_ms)
{
	size_t rlen;
	u8 resp[8];

	return obmf_ch_request(ch, 1, NULL, 0, resp, sizeof(resp), &rlen,
			       timeout_ms);
}

/*
 * A request with no response is one event, on its channel,
 * rate limited; obmf_test_unbind_timeout() checks none while unbinding.
 */
static void obmf_test_report_no_response(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct fake_step s = { .how = FAKE_NEVER, .channel = -1 };
	struct er_ctx *x = er_start(test);

	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test, er_req(ch, 50), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TIMEOUTS), 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_NO_RESPONSE), 1);
	KUNIT_EXPECT_EQ(test, er_total(f->core, OBMF_EV_NO_RESPONSE), 0);
	KUNIT_ASSERT_EQ(test, x->n, 1);
	KUNIT_EXPECT_EQ(test, x->rec[0].ev, OBMF_EV_NO_RESPONSE);
	KUNIT_EXPECT_EQ(test, x->rec[0].ch, CH_GPIO);
	KUNIT_EXPECT_EQ(test, x->rec[0].a, 50);
	KUNIT_EXPECT_NOT_NULL(test, x->rec[0].rs);
}

/*
 * Of the Table 4 statuses, the device's own failures are an
 * event (0x01, 0x04, 0x05, a reserved one, a type's unknown one); a
 * timeout, busy, an unsupported size and a type's own code are answers.
 */
static void obmf_test_report_status(struct kunit *test)
{
	static const struct {
		int ch;
		u8 status;
		int err;
		bool ev;
	} vec[] = {
		{ CH_GPIO, OBMF_STATUS_INVALID, -EIO, true },
		{ CH_GPIO, OBMF_STATUS_PERMANENT_ERROR, -EIO, true },
		{ CH_GPIO, OBMF_STATUS_UNKNOWN_CHANNEL, -ECHRNG, true },
		{ CH_GPIO, 0x3f, -EIO, true },
		{ CH_SPI, 0x40, -EIO, true },
		{ CH_GPIO, OBMF_STATUS_TIMEOUT, -ETIME, false },
		{ CH_GPIO, OBMF_STATUS_BUSY, -EBUSY, false },
		{ CH_GPIO, OBMF_STATUS_SIZE_UNSUPPORTED, -EMSGSIZE, false },
		{ CH_I2C, OBMF_STATUS_I2C_NACK, -ENXIO, false },
	};
	struct obmf_fake *f = core_setup(test, 0);
	struct er_ctx *x = er_start(test);
	struct fake_step s;
	long n = 0;
	int i;

	for (i = 0; i < ARRAY_SIZE(vec); i++) {
		s = (struct fake_step){ .channel = -1,
					.echo = true,
					.status = vec[i].status };
		fake_push(f, &s);
		KUNIT_EXPECT_EQ_MSG(test, er_req(chan(f, vec[i].ch), 0),
				    vec[i].err, "status %#x", vec[i].status);
		n += vec[i].ev;
		KUNIT_EXPECT_EQ_MSG(test, ev_cnt(f->core, OBMF_EV_DEVICE_ERROR),
				    n, "status %#x", vec[i].status);
		if (vec[i].ev && x->n == n) {
			KUNIT_EXPECT_EQ(test, x->rec[n - 1].ch, vec[i].ch);
			KUNIT_EXPECT_EQ(test, x->rec[n - 1].a, vec[i].status);
		}
	}
	KUNIT_EXPECT_EQ(test, x->n, n);
	KUNIT_EXPECT_EQ(test, er_total(f->core, OBMF_EV_DEVICE_ERROR), 0);
}

/* A response for @ch with @size bytes of payload, all zero */
static void er_rx_big(struct obmf_fake *f, u8 ch, size_t size)
{
	u8 *msg = kunit_kzalloc(f->test, OBMF_HDR_LEN + size, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(f->test, msg);
	msg[0] = ch;
	msg[1] = OBMF_HDR_RQRESP;
	put_unaligned_le16(size, msg + 2);
	fake_rx(f, msg, OBMF_HDR_LEN + size);
}

/*
 * Each malformed message shape is one event and its counter;
 * a response over the slot is a bad response where the request returns,
 * and so is one that fails the echo check.
 */
static void obmf_test_report_malformed(struct kunit *test)
{
	static const u8 write[] = { 0x00, 0x03, 0x00, 'o', 'k' };
	static const u8 trailing[] = { 0x02, 0x80, 0x01, 0x00, 0x01, 0x00 };
	static const u8 oversize[] = { 0x02, 0x80, 0x09, 0x00, 0x01 };
	static const u8 unknown[] = { 0xc8, 0x80, 0x00, 0x00 };
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct fake_step s = { .how = FAKE_NEVER, .channel = -1 };
	struct er_ctx *x = er_start(test);
	struct obmf_core *core = f->core;
	struct test_call *c;
	unsigned int sends;

	fake_rx(f, write, 3);
	fake_rx(f, oversize, sizeof(oversize));
	fake_rx(f, trailing, sizeof(trailing));
	fake_rx(f, unknown, sizeof(unknown));
	fake_inject(f, CH_SERIAL, 0, write, sizeof(write));
	flush_workqueue(core->wq);
	KUNIT_EXPECT_EQ(test, if_cnt(core, OBMF_IF_RX_MALFORMED), 4);
	KUNIT_EXPECT_EQ(test, if_cnt(core, OBMF_IF_RX_NO_CHANNEL), 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(core, OBMF_EV_RX_SHORT), 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(core, OBMF_EV_RX_OVERSIZE), 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(core, OBMF_EV_RX_TRAILING), 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(core, OBMF_EV_RX_NO_CHANNEL), 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(core, OBMF_EV_BAD_DREQ), 1);
	KUNIT_EXPECT_EQ(test, er_seen(x, OBMF_EV_RX_SHORT), 1);
	KUNIT_EXPECT_EQ(test, er_seen(x, OBMF_EV_RX_OVERSIZE), 1);
	KUNIT_EXPECT_EQ(test, er_seen(x, OBMF_EV_RX_TRAILING), 1);
	KUNIT_EXPECT_EQ(test, er_seen(x, OBMF_EV_RX_NO_CHANNEL), 1);
	KUNIT_EXPECT_EQ(test, er_seen(x, OBMF_EV_BAD_DREQ), 1);
	KUNIT_EXPECT_EQ(test, x->n, 5);

	fake_push(f, &s);
	sends = f->sends;
	c = call_start(f, call_request, ch, 1, 5000);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	er_rx_big(f, CH_GPIO, ch->slot.cap + 1);
	KUNIT_ASSERT_TRUE(test, call_wait(c));
	KUNIT_EXPECT_EQ(test, c->ret, -EPROTO);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_PROTOCOL_ERRORS), 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(core, OBMF_EV_BAD_RESPONSE), 1);

	s = (struct fake_step){ .channel = -1, .echo = false, .plen = 2 };
	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test, er_req(chan(f, CH_IPMI), 0), -EPROTO);
	KUNIT_EXPECT_EQ(test, ev_cnt(core, OBMF_EV_BAD_RESPONSE), 2);
	KUNIT_EXPECT_EQ(test, er_seen(x, OBMF_EV_BAD_RESPONSE), 1);

	/* One a function driver finds, on its own device */
	obmf_fdev_protocol_error(chan(f, CH_I2C)->fdev);
	KUNIT_EXPECT_EQ(test, ev_cnt(core, OBMF_EV_BAD_RESPONSE), 3);
	KUNIT_ASSERT_EQ(test, er_seen(x, OBMF_EV_BAD_RESPONSE), 2);
	KUNIT_EXPECT_EQ(test, x->rec[x->n - 1].ch, CH_I2C);
	KUNIT_EXPECT_EQ(test, x->rec[x->n - 1].a, -1);

	/* A device request a function driver finds malformed */
	obmf_fdev_bad_request(chan(f, CH_I2C)->fdev, 3);
	KUNIT_EXPECT_EQ(test, if_cnt(core, OBMF_IF_RX_MALFORMED), 5);
	KUNIT_EXPECT_EQ(test, ev_cnt(core, OBMF_EV_BAD_DREQ), 2);
	KUNIT_ASSERT_EQ(test, er_seen(x, OBMF_EV_BAD_DREQ), 2);
	KUNIT_EXPECT_EQ(test, x->rec[x->n - 1].ch, CH_I2C);
	KUNIT_EXPECT_EQ(test, x->rec[x->n - 1].a, 3);
}

/*
 * A function driver reports only its own events; one of the
 * core's, or one past the list, warns and is neither counted nor logged.
 * An event it only counts is counted and not logged.
 */
static void obmf_test_report_fdev_core(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_fdev *fdev = chan(f, CH_I2C)->fdev;
	struct er_ctx *x = er_start(test);
	long ev = er_total(f->core, OBMF_EV_NR);

	kunit_warning_suppress(test) {
		obmf_fdev_report(fdev, OBMF_EV_FDEV_FIRST - 1, 1, 0);
		obmf_fdev_report(fdev, OBMF_EV_NR, 1, 0);
		obmf_fdev_count(fdev, OBMF_EV_FDEV_FIRST - 1);
		obmf_fdev_count(fdev, OBMF_EV_NR);
		/* one WARN_ON_ONCE each: twice only on some arches */
		KUNIT_EXPECT_GE(test, KUNIT_SUPPRESSED_WARNING_COUNT(), 2);
	}
	KUNIT_EXPECT_EQ(test, er_total(f->core, OBMF_EV_NR), ev);
	KUNIT_EXPECT_EQ(test, x->n, 0);

	obmf_fdev_count(fdev, OBMF_EV_GPIO_IRQ_UNUSED);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_GPIO_IRQ_UNUSED), 1);
	KUNIT_EXPECT_EQ(test, er_total(f->core, OBMF_EV_NR), ev + 1);
	KUNIT_EXPECT_EQ(test, x->n, 0);
}

/* A response after the timeout is counted late, no event */
static void obmf_test_report_late(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct fake_step s = {
		.how = FAKE_TIMER,
		.delay_ms = 150,
		.channel = -1,
		.echo = true,
		.plen = 1,
	};

	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test, er_req(ch, 50), -ETIMEDOUT);
	KUNIT_ASSERT_TRUE(test, fake_wait_idle(f));
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_LATE), 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_NO_RESPONSE), 1);
	KUNIT_EXPECT_EQ(test, er_total(f->core, OBMF_EV_NO_RESPONSE), 0);
}

/*
 * An answer the transport fails, and one above the channel's
 * answer limit, count as transmit errors and are one event each; one to
 * a device that is gone (-ENODEV), or whose transfer the device's going
 * ends (-ESHUTDOWN), is neither. Nothing else is reported for them.
 */
static void obmf_test_report_answer(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);
	struct obmf_test_fn *fn = test_fn_publish(f, ch);
	struct er_ctx *x = er_start(test);
	size_t big = ch->info.max_answer + 1;
	u8 msg[16], *body;

	body = kunit_kzalloc(test, big, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, body);
	fn->keep = true;
	fake_rx(f, msg, gpio_notify(msg, CH_GPIO));
	flush_workqueue(f->core->wq);
	KUNIT_ASSERT_NOT_NULL(test, fn->kept);
	WRITE_ONCE(f->answer_ret, -EPROTO);
	KUNIT_EXPECT_EQ(test,
			obmf_respond(&fn->fdev, fn->kept, OBMF_STATUS_SUCCESS,
				     NULL, 0),
			-EPROTO);

	fn->kept = NULL;
	fake_rx(f, msg, gpio_notify(msg, CH_GPIO));
	flush_workqueue(f->core->wq);
	KUNIT_ASSERT_NOT_NULL(test, fn->kept);
	KUNIT_EXPECT_EQ(test,
			obmf_respond(&fn->fdev, fn->kept, OBMF_STATUS_SUCCESS,
				     body, big),
			-EMSGSIZE);

	fn->kept = NULL;
	fake_rx(f, msg, gpio_notify(msg, CH_GPIO));
	flush_workqueue(f->core->wq);
	KUNIT_ASSERT_NOT_NULL(test, fn->kept);
	WRITE_ONCE(f->answer_ret, -ENODEV);
	KUNIT_EXPECT_EQ(test,
			obmf_respond(&fn->fdev, fn->kept, OBMF_STATUS_SUCCESS,
				     NULL, 0),
			-ENODEV);

	fn->kept = NULL;
	fake_rx(f, msg, gpio_notify(msg, CH_GPIO));
	flush_workqueue(f->core->wq);
	KUNIT_ASSERT_NOT_NULL(test, fn->kept);
	WRITE_ONCE(f->answer_ret, -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test,
			obmf_respond(&fn->fdev, fn->kept, OBMF_STATUS_SUCCESS,
				     NULL, 0),
			-ESHUTDOWN);

	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TX_ERRORS), 2);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_ANSWER_NOT_SENT), 2);
	KUNIT_ASSERT_EQ(test, x->n, 2);
	KUNIT_EXPECT_EQ(test, x->rec[0].a, -EPROTO);
	KUNIT_EXPECT_EQ(test, x->rec[1].a, -EMSGSIZE);
	KUNIT_EXPECT_EQ(test, x->rec[1].ch, CH_GPIO);
}

/*
 * A device request above the request limit is reported with its length
 * and the request limit, whatever the response limit
 */
static void obmf_test_report_dreq_limit(struct kunit *test)
{
	struct er_ctx *x = er_start(test);
	struct obmf_channel *ch;
	struct obmf_fake *f;
	unsigned int k;
	size_t cap;
	u8 *msg;
	int i;

	msg = kunit_kzalloc(test, OBMF_HDR_LEN + FAKE_MAX_MSG + 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, msg);
	for (i = 0; i < ARRAY_SIZE(kind_limits); i++) {
		f = kind_setup(test, kind_limits[i][0], kind_limits[i][1], 0,
			       0);
		ch = chan(f, 1);
		cap = ch->dreq_cap;
		x->n = 0;
		msg[0] = 1;
		msg[1] = 0;
		msg[OBMF_HDR_LEN] = 0x01;
		put_unaligned_le16(cap + 1, msg + 2);
		fake_rx(f, msg, OBMF_HDR_LEN + cap + 1);
		flush_workqueue(f->core->wq);
		KUNIT_ASSERT_EQ_MSG(test, er_seen(x, OBMF_EV_DREQ_TOO_LARGE), 1,
				    "row %d", i);
		for (k = 0; k < min(x->n, ER_RECS); k++)
			if (x->rec[k].ev == OBMF_EV_DREQ_TOO_LARGE)
				break;
		KUNIT_EXPECT_EQ_MSG(test, x->rec[k].ch, 1, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, x->rec[k].a, cap + 1, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, x->rec[k].b, cap, "row %d", i);
	}
}

/*
 * The rate limit is per call site, not per event: 200 short
 * messages are counted and pass one state, the timeout after them
 * another.
 */
static void obmf_test_report_sites(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct fake_step s = { .how = FAKE_NEVER, .channel = -1 };
	struct er_ctx *x = er_start(test);
	u8 msg[2] = {};
	int i, same = 0;

	for (i = 0; i < 200; i++)
		fake_rx(f, msg, sizeof(msg));
	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test, er_req(chan(f, CH_GPIO), 20), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_RX_SHORT), 200);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_NO_RESPONSE), 1);
	KUNIT_ASSERT_EQ(test, x->n, 201);
	for (i = 0; i < 200; i++)
		same += x->rec[i].rs == x->rec[0].rs;
	KUNIT_EXPECT_EQ(test, same, 200);
	KUNIT_EXPECT_NOT_NULL(test, x->rec[0].rs);
	KUNIT_EXPECT_EQ(test, x->rec[200].ev, OBMF_EV_NO_RESPONSE);
	KUNIT_EXPECT_NOT_NULL(test, x->rec[200].rs);
	KUNIT_EXPECT_PTR_NE(test, x->rec[200].rs, x->rec[0].rs);
}

/* A bind of obmf_test_report_rebind(), channel 0 read in the form @head */
static void er_rebind(struct kunit *test, bool head)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct test_log *log = test_log_start(test, f->tp.dev);
	int n;

	fake_layout(f, core_chans, ARRAY_SIZE(core_chans));
	f->head = head;
	f->stale_first = true;
	KUNIT_EXPECT_EQ_MSG(test, fake_bind(f), 0, "head %d", head);
	n = ch_cnt(f->core->ch0, OBMF_CH_PROTOCOL_ERRORS);
	KUNIT_EXPECT_EQ_MSG(test, n, 1, "head %d", head);
	n = ch_cnt(f->core->ch0, OBMF_CH_RX_LATE);
	KUNIT_EXPECT_EQ_MSG(test, n, 1, "head %d", head);
	n = er_total(f->core, OBMF_EV_MMIO_NO_HEAD);
	KUNIT_EXPECT_EQ_MSG(test, n, 0, "head %d", head);
	n = ev_cnt(f->core, OBMF_EV_MMIO_NO_HEAD);
	KUNIT_EXPECT_EQ_MSG(test, n, !head, "head %d", head);
	/*
	 * Discovery runs in the bind work: the bound line, and without the
	 * head the line of a read without it
	 */
	n = test_log_lines(test, log, ": ");
	KUNIT_EXPECT_EQ_MSG(test, n, 2 - head, "head %d", head);
	n = test_log_lines(test, log, "device 'obmf-test'");
	KUNIT_EXPECT_EQ_MSG(test, n, 1, "head %d", head);
}

/*
 * A bind whose first discovery pass meets a stale reply binds and
 * reports nothing but a read without the head: discovery takes the reply
 * as a leftover. Channel 0 reads in both forms.
 */
static void obmf_test_report_rebind(struct kunit *test)
{
	er_rebind(test, false);
	er_rebind(test, true);
}

/*
 * A Notify Datagram on a channel no driver serves is counted
 * dropped; it is owed no answer.
 */
static void obmf_test_report_datagram(struct kunit *test)
{
	static const u8 dgram[] = { FAKE_GPIO_DATAGRAM, 0x01 };
	struct obmf_fake *f = core_setup(test, 0);
	struct obmf_channel *ch = chan(f, CH_GPIO);

	fake_inject(f, CH_GPIO, 0, dgram, sizeof(dgram));
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_DROPPED), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS), 0);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_GPIO, 1), 0);
	KUNIT_EXPECT_EQ(test, er_total(f->core, OBMF_EV_NR), 0);
}

static void er_set_health(struct obmf_fake *f, int nr, u8 health)
{
	u8 *h = f->mem + fake_ch_off(f, nr);

	h[FAKE_CH_STATUS] = (h[FAKE_CH_STATUS] & ~OBMF_CH_STATUS_HEALTH) |
			    health;
}

/*
 * A channel whose HEALTH_STATUS is 15 (channel error) or 3
 * (not ready), and one with CHANNEL_ERROR_INDICATOR set, still bind;
 * each is one event, from the pass that is kept, with no rate limit.
 * The values next to them (0, 2, 4, 14) stay quiet.
 */
static void obmf_test_report_health(struct kunit *test)
{
	static const char *const lines[] = {
		"channel 2: health 15, error indicator 0",
		"channel 3: health 1, error indicator 1",
		"channel 4: health 3, error indicator 0",
	};
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct test_log *log = test_log_start(test, f->tp.dev);
	unsigned int i;
	u8 *h;

	fake_layout(f, core_chans, ARRAY_SIZE(core_chans));
	er_set_health(f, CH_GPIO, 15);
	h = f->mem + fake_ch_off(f, CH_IPMI);
	h[FAKE_CH_STATUS] |= OBMF_CH_STATUS_ERROR;
	er_set_health(f, CH_SPI, 3);
	er_set_health(f, CH_SERIAL, 2);
	er_set_health(f, CH_TPM, 4);
	er_set_health(f, CH_MMIO, 14);
	er_set_health(f, CH_I3C, 0);
	/* A first pass that times out, then the late answer and the retry */
	f->late_read = 2;
	f->late_ms = OBMF_DEFAULT_TIMEOUT_MS + OBMF_DEFAULT_TIMEOUT_MS / 2;
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(f->core->ch0, OBMF_CH_TIMEOUTS), 1);
	KUNIT_EXPECT_NOT_NULL(test, f->core->chans[CH_GPIO]);
	KUNIT_EXPECT_NOT_NULL(test, f->core->chans[CH_IPMI]);
	KUNIT_EXPECT_NOT_NULL(test, f->core->chans[CH_SPI]);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_HEALTH), 3);
	KUNIT_EXPECT_EQ(test, er_total(f->core, OBMF_EV_CH_HEALTH), 0);
	/* Discovery runs in the bind work: its lines, not the case's stub */
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, ": health "), 3);
	for (i = 0; i < ARRAY_SIZE(lines); i++)
		KUNIT_EXPECT_EQ_MSG(test, test_log_lines(test, log, lines[i]),
				    1, "%s", lines[i]);
}

/* A 4-byte Short Read on the MMIO channel, answered with or without the head */
static int er_mmio_read(struct obmf_fake *f, bool head)
{
	static const u8 rreq[7] = { 0, 0x10, 0, 0, 0, 4, 0 };
	struct fake_step s = { .how = FAKE_INLINE, .channel = -1, .plen = 4 };
	u8 resp[4];

	memcpy(s.payload, "\xd1\xd2\xd3\xd4", 4);
	if (head) {
		s.payload[0] = FAKE_SHORT_READ;
		s.payload[1] = 0;
		memcpy(s.payload + 2, "\xd1\xd2\xd3\xd4", 4);
		s.plen = 6;
	}
	fake_push(f, &s);
	return obmf_ch_request(chan(f, CH_MMIO), FAKE_SHORT_READ, rreq,
			       sizeof(rreq), resp, sizeof(resp), NULL, 0);
}

/* A Short Write on the MMIO channel, answered with or without the head */
static int er_mmio_write(struct obmf_fake *f, bool head)
{
	static const u8 wreq[6] = { 0, 0x10, 0, 0, 0, 0x55 };
	struct fake_step s = {
		.how = FAKE_INLINE,
		.channel = -1,
		.plen = head ? 2 : 0,
		.payload = { FAKE_SHORT_WRITE },
	};

	fake_push(f, &s);
	return obmf_ch_request(chan(f, CH_MMIO), FAKE_SHORT_WRITE, wreq,
			       sizeof(wreq), NULL, 0, NULL, 0);
}

/* A 1-byte Short Write of channel 0, to the fake's last byte */
static int er_ch0_write(struct obmf_fake *f)
{
	u8 v = 0;

	return obmf_ctrl_write(f->core, f->mem_len - 1, &v, 1);
}

/*
 * A read response without the 2-byte head is taken; the first one of a
 * binding is one event, on its channel, with no rate limit, and later
 * ones, with or without the head, are none
 */
static void obmf_test_report_mmio_no_head(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct er_ctx *x = er_start(test);

	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_MMIO_NO_HEAD), 0);
	KUNIT_EXPECT_EQ(test, er_mmio_read(f, false), 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_MMIO_NO_HEAD), 1);
	KUNIT_ASSERT_EQ(test, x->n, 1);
	KUNIT_EXPECT_EQ(test, x->rec[0].ev, OBMF_EV_MMIO_NO_HEAD);
	KUNIT_EXPECT_EQ(test, x->rec[0].ch, CH_MMIO);
	KUNIT_EXPECT_EQ(test, x->rec[0].a, 4);
	KUNIT_EXPECT_EQ(test, x->rec[0].b, 0);
	KUNIT_EXPECT_NULL(test, x->rec[0].rs);

	KUNIT_EXPECT_EQ(test, er_mmio_read(f, false), 0);
	KUNIT_EXPECT_EQ(test, er_mmio_read(f, true), 0);
	KUNIT_EXPECT_EQ(test, er_mmio_read(f, false), 0);
	KUNIT_EXPECT_EQ(test, x->n, 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_MMIO_NO_HEAD), 1);
	KUNIT_EXPECT_EQ(test, er_total(f->core, OBMF_EV_MMIO_NO_HEAD), 0);
}

/*
 * A device that answers with the head is never reported: not at bind,
 * not on channel 0 or MMIO channel reads and writes
 */
static void obmf_test_report_mmio_head(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct er_ctx *x = er_start(test);

	KUNIT_EXPECT_GT(test, f->hdr_reads, 0);
	KUNIT_EXPECT_EQ(test, f->core->mmio_form, OBMF_MMIO_FORM_HEAD);
	KUNIT_EXPECT_EQ(test, er_ch0_write(f), 0);
	KUNIT_EXPECT_EQ(test, er_mmio_read(f, true), 0);
	KUNIT_EXPECT_EQ(test, er_mmio_write(f, true), 0);
	KUNIT_EXPECT_EQ(test, er_mmio_read(f, true), 0);
	KUNIT_EXPECT_EQ(test, x->n, 0);
	KUNIT_EXPECT_EQ(test, er_total(f->core, OBMF_EV_NR), 0);
}

/*
 * A write response without the head (Table 11's empty payload) is taken
 * and reported once per binding, as a read's is, on channel 0 and on an
 * MMIO channel alike, and says it was a write; a read without the head
 * after it adds no event
 */
static void obmf_test_report_mmio_write(struct kunit *test)
{
	struct obmf_fake *f = core_setup(test, 0);
	struct er_ctx *x = er_start(test);

	f->head = false;
	KUNIT_EXPECT_EQ(test, er_ch0_write(f), 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_MMIO_NO_HEAD), 1);
	KUNIT_ASSERT_EQ(test, x->n, 1);
	KUNIT_EXPECT_EQ(test, x->rec[0].ev, OBMF_EV_MMIO_NO_HEAD);
	KUNIT_EXPECT_EQ(test, x->rec[0].ch, 0);
	KUNIT_EXPECT_EQ(test, x->rec[0].a, 0);
	KUNIT_EXPECT_EQ(test, x->rec[0].b, 1);
	KUNIT_EXPECT_NULL(test, x->rec[0].rs);
	KUNIT_EXPECT_EQ(test, f->core->mmio_form, OBMF_MMIO_FORM_HEAD);

	KUNIT_EXPECT_EQ(test, er_mmio_write(f, false), 0);
	KUNIT_EXPECT_EQ(test, er_mmio_read(f, false), 0);
	KUNIT_EXPECT_EQ(test, x->n, 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_MMIO_NO_HEAD), 1);

	f = core_setup(test, 0);
	x->n = 0;
	KUNIT_EXPECT_EQ(test, er_mmio_write(f, false), 0);
	KUNIT_ASSERT_EQ(test, x->n, 1);
	KUNIT_EXPECT_EQ(test, x->rec[0].ev, OBMF_EV_MMIO_NO_HEAD);
	KUNIT_EXPECT_EQ(test, x->rec[0].ch, CH_MMIO);
	KUNIT_EXPECT_EQ(test, x->rec[0].a, 0);
	KUNIT_EXPECT_EQ(test, x->rec[0].b, 1);
	KUNIT_EXPECT_NULL(test, x->rec[0].rs);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_MMIO_NO_HEAD), 1);
	KUNIT_EXPECT_EQ(test, er_total(f->core, OBMF_EV_MMIO_NO_HEAD), 0);
}

/*
 * A device that answers channel 0 reads without the head: each binding
 * logs one line, from discovery's first read, however many reads
 * discovery makes; unbound and bound again, it logs one line again, and
 * a read without the head on another channel adds none
 */
static void obmf_test_report_mmio_rebind(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct test_log *log;
	unsigned int reads;
	int i, n;

	fake_layout(f, core_chans, ARRAY_SIZE(core_chans));
	f->head = false;
	for (i = 0; i < 2; i++) {
		if (i)
			fake_unbind(f);
		log = test_log_start(test, f->tp.dev);
		reads = f->reads;
		KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
		KUNIT_EXPECT_GT(test, f->reads - reads, 1);
		KUNIT_EXPECT_EQ(test, f->core->mmio_form, OBMF_MMIO_FORM_DATA);
		KUNIT_EXPECT_EQ_MSG(test, ev_cnt(f->core, OBMF_EV_MMIO_NO_HEAD),
				    1, "binding %d", i);
		/* The bound line is logged last, after discovery's reads */
		n = test_log_lines(test, log, "device 'obmf-test'");
		KUNIT_EXPECT_EQ_MSG(test, n, 1, "binding %d", i);
		n = test_log_lines(test, log,
				   ": channel 0: MMIO read response");
		KUNIT_EXPECT_EQ_MSG(test, n, 1, "binding %d", i);
		n = test_log_lines(test, log, ER_NO_HEAD);
		KUNIT_EXPECT_EQ_MSG(test, n, 1, "binding %d", i);
		n = test_log_lines(test, log, ": ");
		KUNIT_EXPECT_EQ_MSG(test, n, 2, "binding %d", i);
	}
	KUNIT_EXPECT_EQ(test, er_mmio_read(f, false), 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_MMIO_NO_HEAD), 1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, ER_NO_HEAD), 1);
}

static struct kunit_case obmf_report_cases[] = {
	KUNIT_CASE(obmf_test_report_no_response),
	KUNIT_CASE(obmf_test_report_status),
	KUNIT_CASE(obmf_test_report_malformed),
	KUNIT_CASE(obmf_test_report_fdev_core),
	KUNIT_CASE(obmf_test_report_late),
	KUNIT_CASE(obmf_test_report_answer),
	KUNIT_CASE(obmf_test_report_dreq_limit),
	KUNIT_CASE(obmf_test_report_sites),
	KUNIT_CASE(obmf_test_report_rebind),
	KUNIT_CASE(obmf_test_report_datagram),
	KUNIT_CASE_SLOW(obmf_test_report_health),
	KUNIT_CASE(obmf_test_discover_unusable_many),
	KUNIT_CASE(obmf_test_report_failed_op),
	KUNIT_CASE(obmf_test_report_failed_unpublished),
	KUNIT_CASE(obmf_test_report_fatal),
	KUNIT_CASE(obmf_test_report_text),
	KUNIT_CASE(obmf_test_report_mmio_no_head),
	KUNIT_CASE(obmf_test_report_mmio_head),
	KUNIT_CASE(obmf_test_report_mmio_rebind),
	KUNIT_CASE(obmf_test_report_mmio_write),
	{}
};

static struct kunit_suite obmf_report_suite = {
	.name = "obmf-report",
	.init = obmf_report_test_init,
	.exit = test_log_exit,
	.test_cases = obmf_report_cases,
};

kunit_test_suites(&obmf_core_suite, &obmf_ctrl_suite, &obmf_bus_suite,
		  &obmf_report_suite);

/* The I2C controller driver on the fake transport; only when built in */
#if IS_BUILTIN(CONFIG_I2C_OBMF)

#define I2C_ADDR 0x50
#define I2C_CMD 0x10
/* The retries the I2C driver gives a device that does not retry itself */
#define OBMF_I2C_TEST_RETRIES 3

/* OBMF-ICP 1.0.0, 5.15.1, Table 69 */
#define I2C_ST_SDA_LOW BIT(0)
#define I2C_ST_SCL_LOW BIT(1)
#define I2C_ST_FAILED BIT(2)
#define I2C_ST_SUCCESS BIT(3)
#define I2C_ST_STICKY GENMASK(3, 0)
#define I2C_CTL_TRIGGER BIT(2)
#define I2C_CTL_CLEAR BIT(3)
#define I2C_CTL_AUTO BIT(4)
/* SDA_STATE, SCL_STATE, SDA_OVERRIDE_ENABLE, SCL_OVERRIDE_ENABLE */
#define I2C_CTL_LINES 0x63

/* Channel 1: I2C at 100 kHz, bus recovery offered (Table 79: 0x00, 0x01) */
static const struct test_chan i2c_chans[] = {
	{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, "i2c", 516, 0, 2 },
};

static struct obmf_fake *i2c_setup(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);

	fake_layout(f, i2c_chans, ARRAY_SIZE(i2c_chans));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	return f;
}

KUNIT_DEFINE_ACTION_WRAPPER(test_put_device, put_device, struct device *);

/* The adapter the I2C driver registered on channel @nr */
static struct i2c_adapter *i2c_adapter_nr(struct obmf_fake *f, int nr)
{
	struct kunit *test = f->test;
	struct obmf_channel *ch = chan(f, nr);
	struct i2c_adapter *adap;
	struct device *dev;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, ch->fdev);
	dev = device_find_any_child(&ch->fdev->adev.dev);
	KUNIT_ASSERT_NOT_NULL(test, dev);
	ret = kunit_add_action_or_reset(test, test_put_device, dev);
	KUNIT_ASSERT_EQ(test, ret, 0);
	adap = i2c_verify_adapter(dev);
	KUNIT_ASSERT_NOT_NULL(test, adap);
	return adap;
}

static struct i2c_adapter *i2c_adapter(struct obmf_fake *f)
{
	return i2c_adapter_nr(f, CH_I2C);
}

/* The PEC of a byte read of I2C_CMD at I2C_ADDR returning @val */
static u8 i2c_read_pec(u8 val)
{
	u8 b[] = { I2C_ADDR << 1, I2C_CMD, I2C_ADDR << 1 | 1, val };

	return i2c_smbus_pec(0, b, sizeof(b));
}

/* The last request on the I2C channel, after the header */
static const u8 *i2c_sent(struct obmf_fake *f, size_t *len)
{
	struct fake_rec *r;
	int i = send_index(f, CH_I2C);

	KUNIT_ASSERT_GE(f->test, i, 0);
	r = &f->log[i];
	*len = r->len - OBMF_HDR_LEN;
	return r->msg + OBMF_HDR_LEN;
}

/*
 * An SMBus byte read and write of a client with PEC: one Write Read with
 * the PEC byte read last, one Write with it written last; a wrong PEC
 * from the device is -EBADMSG from the I2C core
 */
static void obmf_test_i2c_pec(struct kunit *test)
{
	struct obmf_fake *f = i2c_setup(test);
	struct i2c_adapter *adap = i2c_adapter(f);
	struct fake_step s = {
		.how = FAKE_INLINE,
		.channel = -1,
		.echo = true,
		.plen = 5,
		.payload = { 2, 0, 0, 0x5a, i2c_read_pec(0x5a) },
	};
	const u8 rd[] = { 0x03, I2C_ADDR, 2, 0, I2C_CMD };
	u8 wr[] = { 0x01, I2C_ADDR, 0, 0, I2C_CMD, 0x77, 0 };
	u8 pw[] = { I2C_ADDR << 1, I2C_CMD, 0x77 };
	union i2c_smbus_data data;
	const u8 *p;
	size_t len;

	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test,
			i2c_smbus_xfer(adap, I2C_ADDR, I2C_CLIENT_PEC,
				       I2C_SMBUS_READ, I2C_CMD,
				       I2C_SMBUS_BYTE_DATA, &data),
			0);
	KUNIT_EXPECT_EQ(test, data.byte, 0x5a);
	p = i2c_sent(f, &len);
	KUNIT_ASSERT_EQ(test, len, sizeof(rd));
	KUNIT_EXPECT_MEMEQ(test, p, rd, sizeof(rd));

	s.payload[4] ^= 0x01;
	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test,
			i2c_smbus_xfer(adap, I2C_ADDR, I2C_CLIENT_PEC,
				       I2C_SMBUS_READ, I2C_CMD,
				       I2C_SMBUS_BYTE_DATA, &data),
			-EBADMSG);

	/* the device answers the write with the echo alone */
	s.plen = 0;
	fake_push(f, &s);
	data.byte = 0x77;
	KUNIT_EXPECT_EQ(test,
			i2c_smbus_xfer(adap, I2C_ADDR, I2C_CLIENT_PEC,
				       I2C_SMBUS_WRITE, I2C_CMD,
				       I2C_SMBUS_BYTE_DATA, &data),
			0);
	wr[6] = i2c_smbus_pec(0, pw, sizeof(pw));
	p = i2c_sent(f, &len);
	KUNIT_ASSERT_EQ(test, len, sizeof(wr));
	KUNIT_EXPECT_MEMEQ(test, p, wr, sizeof(wr));
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_I2C, 0), 3);
}

/*
 * Message flags the controller does not implement are refused unsent,
 * alone or with the PEC flag, and so is an SCCB client's transfer
 */
static void obmf_test_i2c_flags(struct kunit *test)
{
	static const u16 flags[] = {
		I2C_M_NOSTART,
		I2C_M_REV_DIR_ADDR,
		I2C_M_IGNORE_NAK,
		I2C_M_NO_RD_ACK | I2C_M_RD,
		I2C_M_RECV_LEN | I2C_M_RD,
		I2C_M_STOP,
		I2C_M_STOP | I2C_CLIENT_PEC,
	};
	struct obmf_fake *f = i2c_setup(test);
	struct i2c_adapter *adap = i2c_adapter(f);
	u8 buf[1] = { I2C_CMD };
	struct i2c_msg msg = { .addr = I2C_ADDR, .len = 1, .buf = buf };
	union i2c_smbus_data data;
	int i;

	for (i = 0; i < ARRAY_SIZE(flags); i++) {
		msg.flags = flags[i];
		KUNIT_EXPECT_EQ_MSG(test, i2c_transfer(adap, &msg, 1),
				    -EOPNOTSUPP, "flags %#x", flags[i]);
	}
	KUNIT_EXPECT_EQ(test,
			i2c_smbus_xfer(adap, I2C_ADDR, I2C_CLIENT_SCCB,
				       I2C_SMBUS_READ, I2C_CMD,
				       I2C_SMBUS_BYTE_DATA, &data),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_I2C, 0), 0);
}

/* An SMBus byte read of I2C_CMD at I2C_ADDR, without PEC */
static int i2c_read_byte(struct i2c_adapter *adap, union i2c_smbus_data *data)
{
	return i2c_smbus_xfer(adap, I2C_ADDR, 0, I2C_SMBUS_READ, I2C_CMD,
			      I2C_SMBUS_BYTE_DATA, data);
}

/* A recovery under the bus lock, which the transfer path holds */
static int i2c_recover(struct i2c_adapter *adap)
{
	int ret;

	i2c_lock_bus(adap, I2C_LOCK_SEGMENT);
	ret = i2c_recover_bus(adap);
	i2c_unlock_bus(adap, I2C_LOCK_SEGMENT);
	return ret;
}

/*
 * The channel offers bus recovery and the adapter has it, with SDA
 * reported held low, but a transfer the device did not fail with the I2C
 * table's timeout or busy bus reads and starts nothing: a generic busy or
 * timeout status, no response, and the next request's refusal on the
 * channel held for that response fail the transfer, and nothing else is
 * sent.
 */
static void obmf_test_i2c_no_recovery(struct kunit *test)
{
	static const struct {
		u8 status;
		int err;
	} st[] = {
		{ OBMF_STATUS_BUSY, -EBUSY },
		{ OBMF_STATUS_TIMEOUT, -ETIMEDOUT },
	};
	struct obmf_fake *f = i2c_setup(test);
	struct i2c_adapter *adap = i2c_adapter(f);
	struct fake_step s = {
		.how = FAKE_INLINE,
		.channel = -1,
		.echo = true,
	};
	u32 opts = fake_ch_off(f, CH_I2C) + FAKE_CH_HDR_LEN + 1;
	union i2c_smbus_data data;
	unsigned int sends = READ_ONCE(f->sends);
	int i;

	/* Table 79 options: BUS_RECOVERY_SUPPORTED */
	KUNIT_ASSERT_NE(test, f->mem[opts] & BIT(0), 0);
	KUNIT_EXPECT_NOT_NULL(test, adap->bus_recovery_info);
	f->mem[fake_ch_off(f, CH_I2C) + FAKE_CH_SPEC_STATUS] = I2C_ST_SDA_LOW;
	for (i = 0; i < ARRAY_SIZE(st); i++) {
		s.status = st[i].status;
		fake_push(f, &s);
		KUNIT_EXPECT_EQ_MSG(test, i2c_read_byte(adap, &data), st[i].err,
				    "status %#x", st[i].status);
		KUNIT_EXPECT_EQ_MSG(test, READ_ONCE(f->sends), sends + i + 1,
				    "status %#x", st[i].status);
	}

	s.how = FAKE_NEVER;
	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test, i2c_read_byte(adap, &data), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends + ARRAY_SIZE(st) + 1);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_I2C, 0),
			ARRAY_SIZE(st) + 1);

	KUNIT_EXPECT_EQ(test, i2c_read_byte(adap, &data), -EBUSY);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, CH_I2C), OBMF_CH_HELD_REFUSED), 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends + ARRAY_SIZE(st) + 1);
}

/*
 * No response, and the reply comes late, while the next transfer waits:
 * the next transfer is sent after the late reply, which is dropped, and
 * gets its own reply
 */
static void obmf_test_i2c_late_reply(struct kunit *test)
{
	struct obmf_fake *f = i2c_setup(test);
	struct i2c_adapter *adap = i2c_adapter(f);
	struct fake_step s = {
		.how = FAKE_WORK,
		.delay_ms = OBMF_DEFAULT_TIMEOUT_MS + 500,
		.channel = -1,
		.echo = true,
		.plen = 4,
		.payload = { 1, 0, 0, 0x5a },
	};
	union i2c_smbus_data data = {};
	int a, b, late;

	fake_push(f, &s);
	s.how = FAKE_INLINE;
	s.payload[3] = 0xa5;
	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test, i2c_read_byte(adap, &data), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, i2c_read_byte(adap, &data), 0);
	KUNIT_EXPECT_EQ(test, data.byte, 0xa5);

	a = fake_find(f, 0, FAKE_SEND, CH_I2C, 0);
	KUNIT_ASSERT_GE(test, a, 0);
	late = fake_find(f, a + 1, FAKE_RX, CH_I2C, -1);
	b = fake_find(f, a + 1, FAKE_SEND, -1, -1);
	KUNIT_ASSERT_GE(test, late, 0);
	KUNIT_EXPECT_GT(test, b, late);
	KUNIT_EXPECT_EQ(test, b, fake_find(f, a + 1, FAKE_SEND, CH_I2C, 0));
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_I2C, 0), 2);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, CH_I2C), OBMF_CH_TIMEOUTS), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, CH_I2C), OBMF_CH_RX_LATE), 1);
}

/*
 * Table 79: with BUS_RECOVERY_SUPPORTED 0 the adapter has no recovery, and
 * i2c_recover_bus() gives -EBUSY without a request; a transfer failed on
 * a busy bus with SDA reported held reads nothing on channel 0
 */
static void obmf_test_i2c_recover_none(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct fake_step s = {
		.how = FAKE_INLINE,
		.channel = -1,
		.echo = true,
		.status = OBMF_STATUS_I2C_BUS_BUSY,
	};
	union i2c_smbus_data data;
	struct i2c_adapter *adap;
	unsigned int n;

	fake_layout(f, i2c_chans, ARRAY_SIZE(i2c_chans));
	f->mem[fake_ch_off(f, CH_I2C) + FAKE_CH_HDR_LEN + 1] = 0;
	f->mem[fake_ch_off(f, CH_I2C) + FAKE_CH_SPEC_STATUS] = I2C_ST_SDA_LOW;
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	adap = i2c_adapter(f);
	KUNIT_EXPECT_NULL(test, adap->bus_recovery_info);
	n = fake_nlog(f);
	KUNIT_EXPECT_EQ(test, i2c_recover(adap), -EBUSY);
	KUNIT_EXPECT_EQ(test, fake_nlog(f), n);

	n = fake_count(f, FAKE_SEND, 0, 0);
	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test, i2c_read_byte(adap, &data), -EBUSY);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 0, 0), n);
}

/*
 * The I2C channel's recovery as a device may carry it out: the control
 * byte keeps what was written, action bits included (Table 69 does not
 * say they clear themselves); CLEAR_STATUS clears the four sticky bits,
 * and TRIGGER_BUS_RECOVERY sets @result at the status read after @polls
 * more (none with @result 0). Counts the writes of the control byte, the
 * first values written, the other channel 0 writes and the status reads;
 * with @fail_at set, fails the device 1 ms after that status read. Also
 * counts the reads of the type-specific bytes, the transfer path's, and
 * the status reads of the I2C channel whose header is at @other, if set.
 * The channel is @nr.
 */
static struct {
	int nr;
	u32 other;
	unsigned int spec_reads;
	unsigned int other_reads;
	u8 result;
	unsigned int polls;
	unsigned int left;
	bool pending;
	unsigned int triggers;
	unsigned int ctl_writes;
	u8 ctl[4];
	unsigned int other_writes;
	unsigned int st_reads;
	unsigned int fail_at;
} i2c_dev;

static void i2c_dev_reset(u8 result, unsigned int polls)
{
	memset(&i2c_dev, 0, sizeof(i2c_dev));
	i2c_dev.nr = CH_I2C;
	i2c_dev.result = result;
	i2c_dev.polls = polls;
}

static void i2c_dev_ch0(struct obmf_fake *f, bool write, u32 addr, u8 val)
{
	u32 off = fake_ch_off(f, i2c_dev.nr);
	u8 *st = &f->mem[off + FAKE_CH_SPEC_STATUS];
	bool fail = false;

	if (!write) {
		scoped_guard(spinlock_irqsave, &f->lock) {
			if (addr == off + FAKE_CH_SPEC_STATUS)
				i2c_dev.spec_reads++;
			else if (i2c_dev.other &&
				 (addr == i2c_dev.other + FAKE_CH_STATUS ||
				  addr == i2c_dev.other + FAKE_CH_SPEC_STATUS))
				i2c_dev.other_reads++;
		}
		/* obmf_ch_status_read() reads from CHANNEL_STATUS */
		if (addr != off + FAKE_CH_STATUS)
			return;
		scoped_guard(spinlock_irqsave, &f->lock) {
			i2c_dev.st_reads++;
			fail = i2c_dev.st_reads == i2c_dev.fail_at;
			if (i2c_dev.pending && !i2c_dev.left--) {
				*st |= i2c_dev.result;
				i2c_dev.pending = false;
			}
		}
		if (fail)
			fake_fatal_in(f, -EPROTO, 1);
		return;
	}
	guard(spinlock_irqsave)(&f->lock);
	if (addr != off + FAKE_CH_SPEC_CONTROL) {
		i2c_dev.other_writes++;
		return;
	}
	if (i2c_dev.ctl_writes < ARRAY_SIZE(i2c_dev.ctl))
		i2c_dev.ctl[i2c_dev.ctl_writes] = val;
	i2c_dev.ctl_writes++;
	if (val & I2C_CTL_CLEAR)
		*st &= ~I2C_ST_STICKY;
	if (val & I2C_CTL_TRIGGER) {
		i2c_dev.triggers++;
		i2c_dev.pending = i2c_dev.result;
		i2c_dev.left = i2c_dev.polls;
	}
}

/*
 * i2c_recover_bus() on a channel that offers recovery: CLEAR_STATUS, then
 * TRIGGER_BUS_RECOVERY, each a read-modify-write of the channel's own
 * CHANNEL_SPECIFIC_CONTROL that keeps the other bits as read and writes
 * 0 to the action it does not mean, then status reads until a result.
 * BUS_RECOVERY_SUCCESS gives 0 and BUS_RECOVERY_FAILED -EBUSY, also when
 * set two reads later; a result left from before is cleared, not taken.
 */
static void obmf_test_i2c_recover(struct kunit *test)
{
	static const struct {
		u8 before;
		u8 result;
		unsigned int polls;
		int ret;
	} rows[] = {
		{ 0, I2C_ST_SUCCESS, 0, 0 },
		{ 0, I2C_ST_FAILED, 0, -EBUSY },
		{ 0, I2C_ST_SUCCESS, 2, 0 },
		{ 0, I2C_ST_FAILED, 2, -EBUSY },
		{ I2C_ST_SUCCESS | I2C_ST_SDA_LOW, I2C_ST_FAILED, 1, -EBUSY },
		{ I2C_ST_FAILED, I2C_ST_SUCCESS, 1, 0 },
	};
	const u8 keep = I2C_CTL_LINES | I2C_CTL_AUTO;
	struct obmf_fake *f = i2c_setup(test);
	struct i2c_adapter *adap = i2c_adapter(f);
	u32 off = fake_ch_off(f, CH_I2C);
	int i;

	KUNIT_ASSERT_NOT_NULL(test, adap->bus_recovery_info);
	f->ch0_hook = i2c_dev_ch0;
	for (i = 0; i < ARRAY_SIZE(rows); i++) {
		i2c_dev_reset(rows[i].result, rows[i].polls);
		/* both action bits as an earlier write left them */
		f->mem[off + FAKE_CH_SPEC_CONTROL] = keep | I2C_CTL_TRIGGER |
						     I2C_CTL_CLEAR;
		f->mem[off + FAKE_CH_SPEC_STATUS] = rows[i].before;
		KUNIT_EXPECT_EQ_MSG(test, i2c_recover(adap), rows[i].ret,
				    "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, i2c_dev.ctl_writes, 2, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, i2c_dev.ctl[0], keep | I2C_CTL_CLEAR,
				    "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, i2c_dev.ctl[1],
				    keep | I2C_CTL_TRIGGER, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, i2c_dev.triggers, 1, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, i2c_dev.other_writes, 0, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, i2c_dev.st_reads, rows[i].polls + 1,
				    "row %d", i);
	}
	f->ch0_hook = NULL;
}

/*
 * A refused CLEAR_STATUS write ends the recovery with its error, nothing
 * triggered; a status read the device answers with its timeout status
 * ends it at once with -ETIMEDOUT, the result set meanwhile not read; and
 * with no result the reads, at most one each 2.5 ms, end after 100 ms
 * (well before 500 ms) with -ETIMEDOUT.
 */
static void obmf_test_i2c_recover_errors(struct kunit *test)
{
	struct obmf_fake *f = i2c_setup(test);
	struct i2c_adapter *adap = i2c_adapter(f);
	ktime_t t;
	s64 ms;
	int w;

	KUNIT_ASSERT_NOT_NULL(test, adap->bus_recovery_info);
	f->ch0_hook = i2c_dev_ch0;

	i2c_dev_reset(I2C_ST_SUCCESS, 0);
	w = ch0_writes(f);
	WRITE_ONCE(f->ch0_write_status, OBMF_STATUS_INVALID);
	KUNIT_EXPECT_EQ(test, i2c_recover(adap), -EIO);
	WRITE_ONCE(f->ch0_write_status, 0);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 1);
	KUNIT_EXPECT_EQ(test, i2c_dev.st_reads, 0);

	/* two reads of the control byte, then the status read */
	i2c_dev_reset(I2C_ST_SUCCESS, 0);
	f->status_read = READ_ONCE(f->reads) + 3;
	KUNIT_EXPECT_EQ(test, i2c_recover(adap), -ETIMEDOUT);
	f->status_read = 0;
	KUNIT_EXPECT_EQ(test, i2c_dev.triggers, 1);
	KUNIT_EXPECT_EQ(test, i2c_dev.st_reads, 1);

	i2c_dev_reset(0, 0);
	t = ktime_get();
	KUNIT_EXPECT_EQ(test, i2c_recover(adap), -ETIMEDOUT);
	ms = ktime_ms_delta(ktime_get(), t);
	KUNIT_EXPECT_GE(test, ms, 100);
	KUNIT_EXPECT_LT(test, ms, 500);
	KUNIT_EXPECT_EQ(test, i2c_dev.triggers, 1);
	KUNIT_EXPECT_GE(test, i2c_dev.st_reads, 2);
	KUNIT_EXPECT_LE(test, i2c_dev.st_reads, 41);
	f->ch0_hook = NULL;
}

/*
 * The device fails after the second status read, while the reads wait for
 * a result: the next read ends the recovery with the failed device's
 * -EIO, before the 100 ms bound
 */
static void obmf_test_i2c_recover_gone(struct kunit *test)
{
	struct obmf_fake *f = i2c_setup(test);
	struct i2c_adapter *adap = i2c_adapter(f);
	ktime_t t;

	KUNIT_ASSERT_NOT_NULL(test, adap->bus_recovery_info);
	i2c_dev_reset(0, 0);
	i2c_dev.fail_at = 2;
	f->ch0_hook = i2c_dev_ch0;
	t = ktime_get();
	KUNIT_EXPECT_EQ(test, i2c_recover(adap), -EIO);
	KUNIT_EXPECT_LT(test, ktime_ms_delta(ktime_get(), t), 100);
	KUNIT_EXPECT_EQ(test, i2c_dev.triggers, 1);
	/* 2, or more when the 1 ms timer fires late */
	KUNIT_EXPECT_GE(test, i2c_dev.st_reads, 2);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_FAILED);
	f->ch0_hook = NULL;
}

/*
 * AUTO_BUS_RECOVERY_ENABLE stays as the device has it, @on or off: the
 * probe and a transfer write no CHANNEL_SPECIFIC_CONTROL, and the
 * recovery's two writes carry the bit as read
 */
static void i2c_auto_kept(struct kunit *test, bool on)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct fake_step s = {
		.how = FAKE_INLINE,
		.channel = -1,
		.echo = true,
		.plen = 4,
		.payload = { 1, 0, 0, 0x5a },
	};
	const u8 a = on ? I2C_CTL_AUTO : 0;
	union i2c_smbus_data data;
	struct i2c_adapter *adap;
	u32 ctl;

	fake_layout(f, i2c_chans, ARRAY_SIZE(i2c_chans));
	ctl = fake_ch_off(f, CH_I2C) + FAKE_CH_SPEC_CONTROL;
	f->mem[ctl] = I2C_CTL_LINES | a;
	i2c_dev_reset(I2C_ST_SUCCESS, 0);
	f->ch0_hook = i2c_dev_ch0;
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	adap = i2c_adapter(f);
	KUNIT_EXPECT_EQ(test, i2c_dev.ctl_writes, 0);

	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test, i2c_read_byte(adap, &data), 0);
	s.plen = 0;
	s.status = OBMF_STATUS_I2C_BUS_BUSY;
	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test, i2c_read_byte(adap, &data), -EBUSY);
	KUNIT_EXPECT_EQ(test, i2c_dev.ctl_writes, 0);

	KUNIT_EXPECT_EQ(test, i2c_recover(adap), 0);
	KUNIT_EXPECT_EQ(test, i2c_dev.ctl_writes, 2);
	KUNIT_EXPECT_EQ(test, i2c_dev.ctl[0] & I2C_CTL_AUTO, a);
	KUNIT_EXPECT_EQ(test, i2c_dev.ctl[1] & I2C_CTL_AUTO, a);
	KUNIT_EXPECT_EQ(test, f->mem[ctl] & I2C_CTL_AUTO, a);
	f->ch0_hook = NULL;
}

static void obmf_test_i2c_auto_on(struct kunit *test)
{
	i2c_auto_kept(test, true);
}

static void obmf_test_i2c_auto_off(struct kunit *test)
{
	i2c_auto_kept(test, false);
}

/* The events the case's thread logs, each count and last first value */
static struct {
	unsigned int n[OBMF_EV_NR];
	long a[OBMF_EV_NR];
} i2c_ev;

static void i2c_ev_stub(struct device *dev, enum obmf_event ev, int ch, long a,
			long b, struct ratelimit_state *rs, const char *func)
{
	if (ev >= OBMF_EV_NR)
		return;
	i2c_ev.n[ev]++;
	i2c_ev.a[ev] = a;
}

/* From now on, record the logged events instead of logging them */
static void i2c_ev_start(struct kunit *test)
{
	memset(&i2c_ev, 0, sizeof(i2c_ev));
	kunit_activate_static_stub(test, obmf_report_log, i2c_ev_stub);
}

/* Each of the five recovery events logged and counted @n[] times */
static void i2c_ev_expect(struct kunit *test, struct obmf_fake *f,
			  const long *before, const unsigned int *n, int row)
{
	int i;

	for (i = 0; i < 5; i++) {
		KUNIT_EXPECT_EQ_MSG(test, i2c_ev.n[OBMF_EV_I2C_SCL_HELD + i],
				    n[i], "row %d event %d", row, i);
		KUNIT_EXPECT_EQ_MSG(test,
				    ev_cnt(f->core, OBMF_EV_I2C_SCL_HELD + i),
				    before[i] + n[i], "row %d event %d", row,
				    i);
	}
}

static void i2c_ev_mark(struct obmf_fake *f, long *before)
{
	int i;

	memset(i2c_ev.n, 0, sizeof(i2c_ev.n));
	for (i = 0; i < 5; i++)
		before[i] = ev_cnt(f->core, OBMF_EV_I2C_SCL_HELD + i);
}

/*
 * A byte read the device fails with @answer while the channel's
 * CHANNEL_SPECIFIC_STATUS is @st and CHANNEL_SPECIFIC_CONTROL @ctl
 */
static int i2c_held(struct obmf_fake *f, struct i2c_adapter *adap, u8 answer,
		    u8 st, u8 ctl)
{
	u32 off = fake_ch_off(f, i2c_dev.nr);
	struct fake_step s = {
		.how = FAKE_INLINE,
		.channel = -1,
		.echo = true,
		.status = answer,
	};
	union i2c_smbus_data data;

	scoped_guard(spinlock_irqsave, &f->lock) {
		f->mem[off + FAKE_CH_SPEC_STATUS] = st;
		f->mem[off + FAKE_CH_SPEC_CONTROL] = ctl;
	}
	fake_push(f, &s);
	return i2c_read_byte(adap, &data);
}

/*
 * A transfer the device fails with Timeout (0x40) or Bus Busy (0x42) while
 * it reports SDA held low (SDA_LOW_TIMEOUT) and AUTO_BUS_RECOVERY_ENABLE
 * is clear: one read of the type-specific bytes, then the recovery of
 * i2c_recover_bus() (CLEAR_STATUS, TRIGGER_BUS_RECOVERY, polls); the
 * transfer keeps its own errno, whatever the recovery's result: success,
 * failure, none within 100 ms, both bits set (success taken). Each result
 * is counted and logged; SCL also held changes nothing.
 */
static void obmf_test_i2c_held_recover(struct kunit *test)
{
	static const struct {
		u8 answer;
		u8 st;
		u8 result;
		int err;
		/* SCL held, device recovers, recovered, failed, no result */
		unsigned int ev[5];
	} rows[] = {
		{ OBMF_STATUS_I2C_BUS_BUSY,
		  I2C_ST_SDA_LOW,
		  I2C_ST_SUCCESS,
		  -EBUSY,
		  { 0, 0, 1, 0, 0 } },
		{ OBMF_STATUS_I2C_TIMEOUT,
		  I2C_ST_SDA_LOW,
		  I2C_ST_SUCCESS,
		  -ETIMEDOUT,
		  { 0, 0, 1, 0, 0 } },
		{ OBMF_STATUS_I2C_TIMEOUT,
		  I2C_ST_SDA_LOW,
		  I2C_ST_FAILED,
		  -ETIMEDOUT,
		  { 0, 0, 0, 1, 0 } },
		{ OBMF_STATUS_I2C_BUS_BUSY,
		  I2C_ST_SDA_LOW,
		  0,
		  -EBUSY,
		  { 0, 0, 0, 0, 1 } },
		{ OBMF_STATUS_I2C_BUS_BUSY,
		  I2C_ST_SDA_LOW,
		  I2C_ST_SUCCESS | I2C_ST_FAILED,
		  -EBUSY,
		  { 0, 0, 1, 0, 0 } },
		{ OBMF_STATUS_I2C_TIMEOUT,
		  I2C_ST_SDA_LOW | I2C_ST_SCL_LOW,
		  I2C_ST_SUCCESS,
		  -ETIMEDOUT,
		  { 0, 0, 1, 0, 0 } },
	};
	const u8 keep = I2C_CTL_LINES;
	struct obmf_fake *f = i2c_setup(test);
	struct i2c_adapter *adap = i2c_adapter(f);
	long before[5];
	int i;

	KUNIT_ASSERT_NOT_NULL(test, adap->bus_recovery_info);
	f->ch0_hook = i2c_dev_ch0;
	i2c_ev_start(test);
	for (i = 0; i < ARRAY_SIZE(rows); i++) {
		i2c_dev_reset(rows[i].result, 1);
		i2c_ev_mark(f, before);
		KUNIT_EXPECT_EQ_MSG(test,
				    i2c_held(f, adap, rows[i].answer,
					     rows[i].st, keep),
				    rows[i].err, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, i2c_dev.spec_reads, 1, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, i2c_dev.triggers, 1, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, i2c_dev.ctl_writes, 2, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, i2c_dev.ctl[0], keep | I2C_CTL_CLEAR,
				    "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, i2c_dev.ctl[1],
				    keep | I2C_CTL_TRIGGER, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, i2c_dev.other_writes, 0, "row %d", i);
		i2c_ev_expect(test, f, before, rows[i].ev, i);
	}
	KUNIT_EXPECT_EQ(test, i2c_ev.a[OBMF_EV_I2C_RECOVERY_NO_RESULT], 100);
	/* The device's failure is reported without an errno */
	KUNIT_EXPECT_EQ(test, i2c_ev.a[OBMF_EV_I2C_RECOVERY_FAILED], 0);
	f->ch0_hook = NULL;
}

/*
 * A transfer failed with 0x40 or 0x42 and no recovery: SDA not reported
 * held (nothing written), SCL held alone (reported: a recovery clocks
 * SCL, which cannot free it), SDA held with AUTO_BUS_RECOVERY_ENABLE set
 * (the device recovers; reported). One read of the type-specific bytes
 * each, the transfer's own errno.
 */
static void obmf_test_i2c_held_no_recover(struct kunit *test)
{
	static const struct {
		u8 answer;
		u8 st;
		u8 ctl;
		int err;
		unsigned int ev[5];
	} rows[] = {
		{ OBMF_STATUS_I2C_BUS_BUSY, 0, 0, -EBUSY, { 0, 0, 0, 0, 0 } },
		{ OBMF_STATUS_I2C_TIMEOUT,
		  I2C_ST_SUCCESS | I2C_ST_FAILED,
		  0,
		  -ETIMEDOUT,
		  { 0, 0, 0, 0, 0 } },
		{ OBMF_STATUS_I2C_BUS_BUSY,
		  I2C_ST_SCL_LOW,
		  0,
		  -EBUSY,
		  { 1, 0, 0, 0, 0 } },
		{ OBMF_STATUS_I2C_TIMEOUT,
		  I2C_ST_SCL_LOW,
		  I2C_CTL_AUTO,
		  -ETIMEDOUT,
		  { 1, 0, 0, 0, 0 } },
		{ OBMF_STATUS_I2C_BUS_BUSY,
		  I2C_ST_SDA_LOW,
		  I2C_CTL_AUTO,
		  -EBUSY,
		  { 0, 1, 0, 0, 0 } },
		{ OBMF_STATUS_I2C_TIMEOUT,
		  I2C_ST_SDA_LOW | I2C_ST_SCL_LOW,
		  I2C_CTL_AUTO | I2C_CTL_LINES,
		  -ETIMEDOUT,
		  { 0, 1, 0, 0, 0 } },
	};
	struct obmf_fake *f = i2c_setup(test);
	struct i2c_adapter *adap = i2c_adapter(f);
	long before[5];
	int i, w;

	KUNIT_ASSERT_NOT_NULL(test, adap->bus_recovery_info);
	f->ch0_hook = i2c_dev_ch0;
	i2c_ev_start(test);
	for (i = 0; i < ARRAY_SIZE(rows); i++) {
		i2c_dev_reset(I2C_ST_SUCCESS, 0);
		i2c_ev_mark(f, before);
		w = ch0_writes(f);
		KUNIT_EXPECT_EQ_MSG(test,
				    i2c_held(f, adap, rows[i].answer,
					     rows[i].st, rows[i].ctl),
				    rows[i].err, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, i2c_dev.spec_reads, 1, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, i2c_dev.st_reads, 0, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, ch0_writes(f), w, "row %d", i);
		i2c_ev_expect(test, f, before, rows[i].ev, i);
	}
	f->ch0_hook = NULL;
}

/*
 * Arbitration lost (0x41) and NACK (0x43) read nothing on channel 0: the
 * core tries a lost arbitration again, as many times as before, and a
 * NACK is the answer of an absent target
 */
static void obmf_test_i2c_held_other(struct kunit *test)
{
	struct obmf_fake *f = i2c_setup(test);
	struct i2c_adapter *adap = i2c_adapter(f);
	struct fake_step s = {
		.how = FAKE_INLINE,
		.channel = -1,
		.echo = true,
		.status = OBMF_STATUS_I2C_ARB_LOST,
	};
	union i2c_smbus_data data;
	int i, n0, n;

	KUNIT_ASSERT_EQ(test, adap->retries, OBMF_I2C_TEST_RETRIES);
	f->mem[fake_ch_off(f, CH_I2C) + FAKE_CH_SPEC_STATUS] = I2C_ST_SDA_LOW;
	n0 = fake_count(f, FAKE_SEND, 0, 0);
	n = fake_count(f, FAKE_SEND, CH_I2C, 0);
	for (i = 0; i <= OBMF_I2C_TEST_RETRIES; i++)
		fake_push(f, &s);
	KUNIT_EXPECT_EQ(test, i2c_read_byte(adap, &data), -EAGAIN);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_I2C, 0),
			n + OBMF_I2C_TEST_RETRIES + 1);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 0, 0), n0);

	s.status = OBMF_STATUS_I2C_NACK;
	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test, i2c_read_byte(adap, &data), -ENXIO);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 0, 0), n0);
}

/*
 * The read of the type-specific bytes fails (the device answers it with
 * its timeout status): nothing is triggered, and the transfer keeps its
 * errno
 */
static void obmf_test_i2c_held_read_fails(struct kunit *test)
{
	struct obmf_fake *f = i2c_setup(test);
	struct i2c_adapter *adap = i2c_adapter(f);
	int w;

	f->ch0_hook = i2c_dev_ch0;
	i2c_dev_reset(I2C_ST_SUCCESS, 0);
	w = ch0_writes(f);
	f->status_read = READ_ONCE(f->reads) + 1;
	KUNIT_EXPECT_EQ(test,
			i2c_held(f, adap, OBMF_STATUS_I2C_BUS_BUSY,
				 I2C_ST_SDA_LOW, 0),
			-EBUSY);
	f->status_read = 0;
	KUNIT_EXPECT_EQ(test, i2c_dev.spec_reads, 1);
	KUNIT_EXPECT_EQ(test, i2c_dev.triggers, 0);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w);

	/*
	 * CLEAR_STATUS refused busy: the recovery fails on the request, which
	 * is reported with its errno, not as the device's failure
	 */
	i2c_ev_start(test);
	i2c_dev_reset(I2C_ST_SUCCESS, 0);
	WRITE_ONCE(f->ch0_write_status, OBMF_STATUS_BUSY);
	KUNIT_EXPECT_EQ(test,
			i2c_held(f, adap, OBMF_STATUS_I2C_BUS_BUSY,
				 I2C_ST_SDA_LOW, 0),
			-EBUSY);
	WRITE_ONCE(f->ch0_write_status, 0);
	KUNIT_EXPECT_EQ(test, i2c_dev.triggers, 0);
	KUNIT_EXPECT_EQ(test, i2c_ev.n[OBMF_EV_I2C_RECOVERY_FAILED], 1);
	KUNIT_EXPECT_EQ(test, i2c_ev.a[OBMF_EV_I2C_RECOVERY_FAILED], -EBUSY);
	f->ch0_hook = NULL;
}

/*
 * Five transfers failed on a held SDA in a row: one recovery each, as the
 * transfer path starts it once per failed transfer and never between
 */
static void obmf_test_i2c_held_each(struct kunit *test)
{
	struct obmf_fake *f = i2c_setup(test);
	struct i2c_adapter *adap = i2c_adapter(f);
	long rec = ev_cnt(f->core, OBMF_EV_I2C_RECOVERED);
	unsigned int triggers = 0, reads = 0;
	int i;

	f->ch0_hook = i2c_dev_ch0;
	for (i = 0; i < 5; i++) {
		i2c_dev_reset(I2C_ST_SUCCESS, 0);
		KUNIT_EXPECT_EQ_MSG(test,
				    i2c_held(f, adap, OBMF_STATUS_I2C_BUS_BUSY,
					     I2C_ST_SDA_LOW, 0),
				    -EBUSY, "transfer %d", i);
		triggers += i2c_dev.triggers;
		reads += i2c_dev.spec_reads;
	}
	KUNIT_EXPECT_EQ(test, triggers, 5);
	KUNIT_EXPECT_EQ(test, reads, 5);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_I2C_RECOVERED), rec + 5);
	f->ch0_hook = NULL;
}

/*
 * Two I2C channels: a held bus on the second reads and recovers the
 * second's registers only
 */
static void obmf_test_i2c_held_two(struct kunit *test)
{
	static const struct test_chan two[] = {
		{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, "i2c", 516, 0,
		  2 },
		{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, "i2c-b", 516, 0,
		  2 },
	};
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct i2c_adapter *adap;

	fake_layout(f, two, ARRAY_SIZE(two));
	memcpy(f->mem + fake_ch_off(f, 2) + FAKE_CH_HDR_LEN,
	       f->mem + fake_ch_off(f, 1) + FAKE_CH_HDR_LEN, 2);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	adap = i2c_adapter_nr(f, 2);
	KUNIT_ASSERT_NOT_NULL(test, adap->bus_recovery_info);
	i2c_dev_reset(I2C_ST_SUCCESS, 0);
	i2c_dev.nr = 2;
	i2c_dev.other = fake_ch_off(f, 1);
	f->mem[fake_ch_off(f, 1) + FAKE_CH_SPEC_STATUS] = I2C_ST_SDA_LOW;
	f->ch0_hook = i2c_dev_ch0;
	KUNIT_EXPECT_EQ(test,
			i2c_held(f, adap, OBMF_STATUS_I2C_TIMEOUT,
				 I2C_ST_SDA_LOW, 0),
			-ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, i2c_dev.spec_reads, 1);
	KUNIT_EXPECT_EQ(test, i2c_dev.triggers, 1);
	KUNIT_EXPECT_EQ(test, i2c_dev.ctl_writes, 2);
	KUNIT_EXPECT_EQ(test, i2c_dev.other_writes, 0);
	KUNIT_EXPECT_EQ(test, i2c_dev.other_reads, 0);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 1, 0), 0);
	f->ch0_hook = NULL;
}

/*
 * The device fails while the recovery waits for its result: the next
 * status read ends it, before the 100 ms bound, nothing is written after,
 * the recovery reports nothing (the core reports its failure), and the
 * transfer keeps its errno
 */
static void obmf_test_i2c_held_gone(struct kunit *test)
{
	struct obmf_fake *f = i2c_setup(test);
	struct i2c_adapter *adap = i2c_adapter(f);
	long failed = ev_cnt(f->core, OBMF_EV_I2C_RECOVERY_FAILED);
	ktime_t t;

	i2c_dev_reset(0, 0);
	i2c_dev.fail_at = 2;
	f->ch0_hook = i2c_dev_ch0;
	t = ktime_get();
	KUNIT_EXPECT_EQ(test,
			i2c_held(f, adap, OBMF_STATUS_I2C_BUS_BUSY,
				 I2C_ST_SDA_LOW, 0),
			-EBUSY);
	KUNIT_EXPECT_LT(test, ktime_ms_delta(ktime_get(), t), 100);
	KUNIT_EXPECT_EQ(test, i2c_dev.triggers, 1);
	KUNIT_EXPECT_EQ(test, i2c_dev.ctl_writes, 2);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_FAILED);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_I2C_RECOVERY_FAILED),
			failed);
	f->ch0_hook = NULL;
}

/* Whether a driver is bound to channel @nr's function device */
static bool i2c_bound(struct obmf_fake *f, int nr)
{
	struct obmf_fdev *fdev = chan(f, nr)->fdev;

	KUNIT_ASSERT_NOT_NULL(f->test, fdev);
	return fdev->adev.dev.driver;
}

/*
 * A configuration shorter than Table 79's 2 bytes gets no adapter; one of
 * 2 bytes does. Expected: "configuration data too short" and a failed
 * probe, for channels 1 and 2.
 */
static void obmf_test_i2c_short_config(struct kunit *test)
{
	static const struct test_chan c[] = {
		{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, "i2c-0", 516 },
		{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, "i2c-1", 516, 0,
		  1 },
		{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, "i2c-2", 516, 0,
		  2 },
	};
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);

	fake_layout(f, c, ARRAY_SIZE(c));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_EXPECT_FALSE(test, i2c_bound(f, 1));
	KUNIT_EXPECT_FALSE(test, i2c_bound(f, 2));
	KUNIT_EXPECT_TRUE(test, i2c_bound(f, 3));
}

static const struct property_entry sw_speed_props1[] = {
	PROPERTY_ENTRY_U32("reg", 1),
	PROPERTY_ENTRY_U32("clock-frequency", 400000),
	{},
};

static const struct property_entry sw_speed_props2[] = {
	PROPERTY_ENTRY_U32("reg", 2),
	PROPERTY_ENTRY_U32("clock-frequency", 400000),
	{},
};

static const struct software_node sw_speed = { .name = "obmf-test-speed" };

static const struct software_node sw_speed_i2c1 = {
	.name = "i2c@1",
	.parent = &sw_speed,
	.properties = sw_speed_props1,
};

static const struct software_node sw_speed_i2c2 = {
	.name = "i2c@2",
	.parent = &sw_speed,
	.properties = sw_speed_props2,
};

static const struct software_node *const sw_speed_nodes[] = {
	&sw_speed,
	&sw_speed_i2c1,
	&sw_speed_i2c2,
	NULL,
};

/* Channel @nr's Table 79 I2C_CONTROLLER_SPEED */
static void i2c_speed_set(struct obmf_fake *f, int nr, u8 speed)
{
	f->mem[fake_ch_off(f, nr) + FAKE_CH_HDR_LEN] = speed;
}

/*
 * Speed codes 0 to 3 get an adapter, the reserved 4 and 0x7f
 * none. A clock-frequency in the channel's node other than the channel's
 * speed gets none, an equal one an adapter. Expected: "unknown bus speed
 * 4" and "unknown bus speed 127", then "clock-frequency 400000, channel
 * runs at 100000".
 */
static void obmf_test_i2c_speed(struct kunit *test)
{
	static const struct test_chan c[] = {
		{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, "i2c-1", 516, 0,
		  2 },
		{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, "i2c-2", 516, 0,
		  2 },
		{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, "i2c-3", 516, 0,
		  2 },
		{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, "i2c-4", 516, 0,
		  2 },
		{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, "i2c-5", 516, 0,
		  2 },
		{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, "i2c-6", 516, 0,
		  2 },
	};
	static const u8 speed[] = { 0, 1, 2, 3, 4, 0x7f };
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	int i, ret;

	fake_layout(f, c, ARRAY_SIZE(c));
	for (i = 0; i < ARRAY_SIZE(speed); i++)
		i2c_speed_set(f, i + 1, speed[i]);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	for (i = 0; i < ARRAY_SIZE(speed); i++)
		KUNIT_EXPECT_EQ_MSG(test, i2c_bound(f, i + 1), speed[i] < 4,
				    "speed %u", speed[i]);

	ret = kunit_software_node_register_node_group(test, sw_speed_nodes);
	KUNIT_ASSERT_EQ(test, ret, 0);
	f = fake_create(test, FAKE_MAX_MSG, 0);
	ret = kunit_device_add_software_node(test, f->tp.dev, &sw_speed);
	KUNIT_ASSERT_EQ(test, ret, 0);
	fake_layout(f, c, 2);
	i2c_speed_set(f, 1, 0);
	i2c_speed_set(f, 2, 1);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_EXPECT_FALSE(test, i2c_bound(f, 1));
	KUNIT_EXPECT_TRUE(test, i2c_bound(f, 2));
}

/* The next request on the I2C channel after log entry @i is @want */
static int i2c_next(struct obmf_fake *f, int i, const u8 *want, size_t len)
{
	struct kunit *test = f->test;
	struct fake_rec *r;

	i = fake_find(f, i + 1, FAKE_SEND, CH_I2C, 0);
	KUNIT_ASSERT_GE(test, i, 0);
	r = &f->log[i];
	KUNIT_ASSERT_EQ(test, r->len, OBMF_HDR_LEN + len);
	KUNIT_EXPECT_MEMEQ(test, r->msg + OBMF_HDR_LEN, want, len);
	return i;
}

#define I2C_ADDR2 0x51
#define I2C_ADDR3 0x52

/*
 * A write then a read of one address is
 * one Write Read; any other message is one Read or Write; each carries
 * the address and the Read Length, and all but the last of a transfer
 * "do not send STOP" (bit 7); no other command goes out. A 10-bit or an
 * above 7-bit address is refused before anything is sent, also as the
 * second message, and the adapter offers no SMBus Quick.
 */
static void obmf_test_i2c_xfer(struct kunit *test)
{
	static const u8 wr_rd[] = { 0x03, I2C_ADDR, 2, 0, I2C_CMD };
	static const u8 chain[][5] = {
		{ 0x81, I2C_ADDR, 0, 0, 1 },
		{ 0x81, I2C_ADDR2, 0, 0, 3 },
		{ 0x00, I2C_ADDR3, 1, 0 },
	};
	static const u8 rd_wr[][5] = {
		{ 0x80, I2C_ADDR, 1, 0 },
		{ 0x01, I2C_ADDR, 0, 0, 5 },
	};
	struct obmf_fake *f = i2c_setup(test);
	struct i2c_adapter *adap = i2c_adapter(f);
	struct fake_step rd = {
		.how = FAKE_INLINE,
		.channel = -1,
		.echo = true,
		.plen = 5,
		.payload = { 2, 0, 0, 0xaa, 0xbb },
	};
	struct fake_step wr = {
		.how = FAKE_INLINE,
		.channel = -1,
		.echo = true,
	};
	u8 cmd[1] = { I2C_CMD }, w1[1] = { 1 }, w3[1] = { 3 }, w5[1] = { 5 };
	u8 r2[2] = {}, r1[1] = {};
	struct i2c_msg m[3] = {
		{ .addr = I2C_ADDR, .len = 1, .buf = cmd },
		{ .addr = I2C_ADDR, .flags = I2C_M_RD, .len = 2, .buf = r2 },
	};
	int i = fake_nlog(f) - 1;

	fake_push(f, &rd);
	KUNIT_EXPECT_EQ(test, i2c_transfer(adap, m, 2), 2);
	KUNIT_EXPECT_EQ(test, r2[0], 0xaa);
	KUNIT_EXPECT_EQ(test, r2[1], 0xbb);
	i = i2c_next(f, i, wr_rd, sizeof(wr_rd));

	m[0] = (struct i2c_msg){ .addr = I2C_ADDR, .len = 1, .buf = w1 };
	m[1] = (struct i2c_msg){ .addr = I2C_ADDR2, .len = 1, .buf = w3 };
	m[2] = (struct i2c_msg){
		.addr = I2C_ADDR3, .flags = I2C_M_RD, .len = 1, .buf = r1
	};
	fake_push(f, &wr);
	fake_push(f, &wr);
	rd.plen = 4;
	rd.payload[0] = 1;
	fake_push(f, &rd);
	KUNIT_EXPECT_EQ(test, i2c_transfer(adap, m, 3), 3);
	KUNIT_EXPECT_EQ(test, r1[0], 0xaa);
	i = i2c_next(f, i, chain[0], 5);
	i = i2c_next(f, i, chain[1], 5);
	i = i2c_next(f, i, chain[2], 4);

	m[0] = (struct i2c_msg){
		.addr = I2C_ADDR, .flags = I2C_M_RD, .len = 1, .buf = r1
	};
	m[1] = (struct i2c_msg){ .addr = I2C_ADDR, .len = 1, .buf = w5 };
	fake_push(f, &rd);
	fake_push(f, &wr);
	KUNIT_EXPECT_EQ(test, i2c_transfer(adap, m, 2), 2);
	i = i2c_next(f, i, rd_wr[0], 4);
	i = i2c_next(f, i, rd_wr[1], 5);
	KUNIT_EXPECT_LT(test, fake_find(f, i + 1, FAKE_SEND, CH_I2C, 0), 0);

	m[1].flags = I2C_M_TEN;
	KUNIT_EXPECT_EQ(test, i2c_transfer(adap, m, 2), -EAFNOSUPPORT);
	m[1].flags = 0;
	m[1].addr = 0x80;
	KUNIT_EXPECT_EQ(test, i2c_transfer(adap, m, 2), -EINVAL);
	KUNIT_EXPECT_LT(test, fake_find(f, i + 1, FAKE_SEND, CH_I2C, 0), 0);

	KUNIT_EXPECT_TRUE(test, i2c_check_functionality(adap, I2C_FUNC_I2C));
	KUNIT_EXPECT_FALSE(test,
			   i2c_check_functionality(adap, I2C_FUNC_SMBUS_QUICK));
}

/*
 * A response whose Read Length is not the one asked, or that
 * is shorter than it, is -EPROTO and a protocol error; the Reserved byte
 * is not checked, a write's Read Length neither, and bytes after the
 * data are not read. The statuses that have no I2C fault code, Unknown
 * Channel and Size Not Supported, and a stalled send are -EIO,
 * -EOPNOTSUPP and -EIO. A transfer the unplug ends (-ESHUTDOWN, which
 * the I2C core uses for a suspended adapter) is -ENODEV, as one that
 * finds the device gone.
 */
static void obmf_test_i2c_response(struct kunit *test)
{
	static const struct {
		u8 status;
		int send_ret;
		int err;
	} st[] = {
		{ OBMF_STATUS_UNKNOWN_CHANNEL, 0, -EIO },
		{ OBMF_STATUS_SIZE_UNSUPPORTED, 0, -EOPNOTSUPP },
		{ 0, -EPIPE, -EIO },
		{ 0, -ESHUTDOWN, -ENODEV },
		{ 0, -ENODEV, -ENODEV },
	};
	struct obmf_fake *f = i2c_setup(test);
	struct i2c_adapter *adap = i2c_adapter(f);
	struct obmf_channel *ch = chan(f, CH_I2C);
	struct fake_step s = {
		.how = FAKE_INLINE,
		.channel = -1,
		.echo = true,
		.plen = 4,
		.payload = { 2, 0, 0, 0x5a },
	};
	union i2c_smbus_data data = {};
	long errs = ch_cnt(ch, OBMF_CH_PROTOCOL_ERRORS);
	int i;

	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test, i2c_read_byte(adap, &data), -EPROTO);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_PROTOCOL_ERRORS), errs + 1);
	s.plen = 3;
	s.payload[0] = 1;
	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test, i2c_read_byte(adap, &data), -EPROTO);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_PROTOCOL_ERRORS), errs + 2);

	s.plen = 4;
	s.payload[2] = 0xff;
	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test, i2c_read_byte(adap, &data), 0);
	KUNIT_EXPECT_EQ(test, data.byte, 0x5a);
	s.plen = 3;
	s.payload[0] = 0;
	s.payload[2] = 0;
	fake_push(f, &s);
	data.byte = 0x77;
	KUNIT_EXPECT_EQ(test,
			i2c_smbus_xfer(adap, I2C_ADDR, 0, I2C_SMBUS_WRITE,
				       I2C_CMD, I2C_SMBUS_BYTE_DATA, &data),
			0);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_PROTOCOL_ERRORS), errs + 2);

	/* a write answered with a Read Length, reserved; then a short head */
	s.payload[0] = 5;
	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test,
			i2c_smbus_xfer(adap, I2C_ADDR, 0, I2C_SMBUS_WRITE,
				       I2C_CMD, I2C_SMBUS_BYTE_DATA, &data),
			0);
	s.plen = 2;
	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test,
			i2c_smbus_xfer(adap, I2C_ADDR, 0, I2C_SMBUS_WRITE,
				       I2C_CMD, I2C_SMBUS_BYTE_DATA, &data),
			-EPROTO);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_PROTOCOL_ERRORS), errs + 3);

	/* a read answered with two bytes after its data */
	s.plen = 6;
	memcpy(s.payload, "\x01\x00\x00\x5b\xee\xef", 6);
	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test, i2c_read_byte(adap, &data), 0);
	KUNIT_EXPECT_EQ(test, data.byte, 0x5b);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_PROTOCOL_ERRORS), errs + 3);

	s.plen = 0;
	for (i = 0; i < ARRAY_SIZE(st); i++) {
		s.status = st[i].status;
		s.send_ret = st[i].send_ret;
		fake_push(f, &s);
		KUNIT_EXPECT_EQ_MSG(test, i2c_read_byte(adap, &data), st[i].err,
				    "status %#x send %d", st[i].status,
				    st[i].send_ret);
	}
}

/* The adapter name keeps a 32-byte device name and the channel name whole */
static void obmf_test_i2c_name(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);

	fake_layout(f, i2c_chans, ARRAY_SIZE(i2c_chans));
	memcpy(f->mem + 6, "0123456789abcdef0123456789abcdef", 32);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_EXPECT_STREQ(test, i2c_adapter(f)->name,
			   "0123456789abcdef0123456789abcdef_i2c");
}

/*
 * The adapter's retries and timeout; a lost arbitration (status 0x41,
 * -EAGAIN) is sent once and then once per retry
 */
static void i2c_tries_check(struct obmf_fake *f, int retries)
{
	struct kunit *test = f->test;
	struct i2c_adapter *adap = i2c_adapter(f);
	struct fake_step s = {
		.how = FAKE_INLINE,
		.channel = -1,
		.echo = true,
		.status = OBMF_STATUS_I2C_ARB_LOST,
	};
	union i2c_smbus_data data;
	int i, sends = fake_count(f, FAKE_SEND, CH_I2C, 0);
	int ch0 = fake_count(f, FAKE_SEND, 0, 0);

	/* With SDA reported held, a lost arbitration still reads nothing */
	f->mem[fake_ch_off(f, CH_I2C) + FAKE_CH_SPEC_STATUS] = I2C_ST_SDA_LOW;
	KUNIT_EXPECT_EQ(test, adap->retries, retries);
	KUNIT_EXPECT_EQ(test, adap->timeout, (retries + 1) * HZ);
	for (i = 0; i <= retries; i++)
		fake_push(f, &s);
	KUNIT_EXPECT_EQ(test, i2c_read_byte(adap, &data), -EAGAIN);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_I2C, 0),
			sends + retries + 1);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 0, 0), ch0);
	/* i2c_del_adapter() waits for this reference */
	kunit_release_action(test, test_put_device, &adap->dev);
}

/*
 * The I2C core tries a transfer three more times after a lost
 * arbitration, unless the device retries it itself: then once
 */
static void obmf_test_i2c_retries(struct kunit *test)
{
	struct obmf_fake *f = i2c_setup(test);
	struct obmf_channel *ch = chan(f, CH_I2C);
	struct device *dev = &ch->fdev->adev.dev;

	i2c_tries_check(f, 3);
	device_release_driver(dev);
	KUNIT_ASSERT_NULL(test, dev->driver);
	ch->info.quirks.i2c_dev_retries = true;
	KUNIT_ASSERT_EQ(test, device_attach(dev), 1);
	i2c_tries_check(f, 0);
}

/* A client's transfers from another thread while the adapter goes */
struct i2c_ub {
	struct work_struct work;
	struct kunit *test;
	struct i2c_adapter *adap;
	int ret[2];
	s64 ms[2];
	struct completion done;
};

static void i2c_ub_work(struct work_struct *w)
{
	struct i2c_ub *x = container_of(w, struct i2c_ub, work);
	union i2c_smbus_data data;
	ktime_t start;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(x->ret); i++) {
		start = ktime_get();
		x->ret[i] = i2c_read_byte(x->adap, &data);
		x->ms[i] = ktime_ms_delta(ktime_get(), start);
	}
	/* i2c_del_adapter() waits for this reference */
	kunit_release_action(x->test, test_put_device, &x->adap->dev);
	complete(&x->done);
}

/*
 * The driver unbound while the device has stopped answering, a client's
 * transfer waiting: it times out, and the client's next transfer, the
 * channel held for the late reply, fails -EBUSY within its own wait,
 * nothing sent, so the adapter goes after two bounded waits. Once the
 * late reply came, the next binding's transfers are answered.
 */
static void obmf_test_i2c_unbind_silent(struct kunit *test)
{
	struct obmf_fake *f = i2c_setup(test);
	struct obmf_channel *ch = chan(f, CH_I2C);
	struct device *dev = &ch->fdev->adev.dev;
	struct fake_step s = {
		.how = FAKE_INLINE,
		.channel = -1,
		.echo = true,
		.plen = 4,
		.payload = { 1, 0, 0, 0xa5 },
	};
	union i2c_smbus_data data = {};
	struct i2c_ub *x;
	unsigned int sends;

	x = kunit_kzalloc(test, sizeof(*x), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, x);
	x->test = test;
	x->adap = i2c_adapter(f);
	init_completion(&x->done);
	INIT_WORK(&x->work, i2c_ub_work);
	WRITE_ONCE(f->silent_ch, CH_I2C);
	sends = f->sends;
	queue_work(f->callwq, &x->work);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	device_release_driver(dev);
	KUNIT_ASSERT_TRUE(test, test_wait(&x->done));
	KUNIT_EXPECT_NULL(test, dev->driver);
	KUNIT_EXPECT_EQ(test, x->ret[0], -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, x->ret[1], -EBUSY);
	KUNIT_EXPECT_GE(test, x->ms[1],
			OBMF_DEFAULT_TIMEOUT_MS - jiffies_to_msecs(1));
	KUNIT_EXPECT_LT(test, x->ms[1], OBMF_DEFAULT_TIMEOUT_MS + 300);
	KUNIT_EXPECT_EQ(test, f->sends, sends + 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_HELD_REFUSED), 1);

	WRITE_ONCE(f->silent_ch, 0);
	fake_inject(f, CH_I2C, OBMF_HDR_RQRESP, (u8[]){ 0x01, 0x00 }, 2);
	KUNIT_EXPECT_FALSE(test, ch->slot.held);
	KUNIT_ASSERT_EQ(test, device_attach(dev), 1);
	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test, i2c_read_byte(i2c_adapter(f), &data), 0);
	KUNIT_EXPECT_EQ(test, data.byte, 0xa5);
}

/* Unplugs the fake from a work item at the recovery's first status read */
static struct {
	struct work_struct work;
	struct obmf_fake *f;
} i2c_unplug;

static void i2c_unplug_work(struct work_struct *w)
{
	i2c_unplug.f->attached = false;
	fake_unbind(i2c_unplug.f);
}

static void i2c_unplug_hook(struct obmf_fake *f, bool write, u32 addr, u8 val)
{
	i2c_dev_ch0(f, write, addr, val);
	if (!write && READ_ONCE(i2c_dev.st_reads) == 1)
		queue_work(f->callwq, &i2c_unplug.work);
}

/*
 * The device unplugged while the recovery of a held bus waits for its
 * result: the next status read ends it at once, nothing is written after,
 * the recovery reports nothing, and the transfer keeps its errno
 */
static void obmf_test_i2c_held_unplug(struct kunit *test)
{
	struct obmf_fake *f = i2c_setup(test);
	struct i2c_adapter *adap = i2c_adapter(f);
	ktime_t t;
	s64 ms;

	i2c_unplug.f = f;
	INIT_WORK(&i2c_unplug.work, i2c_unplug_work);
	i2c_ev_start(test);
	i2c_dev_reset(0, 0);
	f->ch0_hook = i2c_unplug_hook;
	t = ktime_get();
	KUNIT_EXPECT_EQ(test,
			i2c_held(f, adap, OBMF_STATUS_I2C_BUS_BUSY,
				 I2C_ST_SDA_LOW, 0),
			-EBUSY);
	ms = ktime_ms_delta(ktime_get(), t);
	/* i2c_del_adapter() in the unplug waits for this reference */
	kunit_release_action(test, test_put_device, &adap->dev);
	flush_work(&i2c_unplug.work);
	KUNIT_EXPECT_LT(test, ms, 100);
	KUNIT_EXPECT_EQ(test, i2c_dev.triggers, 1);
	KUNIT_EXPECT_EQ(test, i2c_dev.ctl_writes, 2);
	/* the unplug came while the polls waited, after the first */
	KUNIT_EXPECT_GE(test, i2c_dev.st_reads, 1);
	KUNIT_EXPECT_EQ(test, i2c_ev.n[OBMF_EV_I2C_RECOVERY_FAILED], 0);
	KUNIT_EXPECT_EQ(test, i2c_ev.n[OBMF_EV_I2C_RECOVERY_NO_RESULT], 0);
	KUNIT_EXPECT_NULL(test, f->core);
	f->ch0_hook = NULL;
}

/*
 * The recovery's failure line: the device's own result has no errno, a
 * failed request names its errno
 */
static void obmf_test_i2c_recovery_lines(struct kunit *test)
{
	struct obmf_fake *f = i2c_setup(test);
	struct device *dev = &chan(f, CH_I2C)->fdev->adev.dev;
	struct test_log *log = test_log_case(test, dev);
	const char *own = "bus recovery failed on the device";
	const char *req = "bus recovery failed: -EBUSY";

	obmf_report_log(dev, OBMF_EV_I2C_RECOVERY_FAILED, CH_I2C, 0, 0, NULL,
			NULL);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, own), 1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "failed: -"), 0);
	obmf_report_log(dev, OBMF_EV_I2C_RECOVERY_FAILED, CH_I2C, -EBUSY, 0,
			NULL, NULL);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, req), 1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, own), 1);
}

/*
 * A transfer while the adapter is suspended is -ESHUTDOWN from the I2C
 * core with nothing sent; after resume it goes out
 */
static void obmf_test_i2c_suspended(struct kunit *test)
{
	struct obmf_fake *f = i2c_setup(test);
	struct i2c_adapter *adap = i2c_adapter(f);
	struct device *dev = &chan(f, CH_I2C)->fdev->adev.dev;
	const struct dev_pm_ops *pm = dev->driver->pm;
	struct fake_step s = {
		.how = FAKE_INLINE,
		.channel = -1,
		.echo = true,
		.plen = 4,
		.payload = { 1, 0, 0, 0x5a },
	};
	union i2c_smbus_data data;

	if (!pm || !pm->suspend)
		kunit_skip(test, "no system sleep");
	KUNIT_ASSERT_EQ(test, pm->suspend(dev), 0);
	kunit_warning_suppress(test) {
		KUNIT_EXPECT_EQ(test, i2c_read_byte(adap, &data), -ESHUTDOWN);
		KUNIT_EXPECT_EQ(test, i2c_read_byte(adap, &data), -ESHUTDOWN);
	}
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_I2C, 0), 0);
	KUNIT_ASSERT_EQ(test, pm->resume(dev), 0);
	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test, i2c_read_byte(adap, &data), 0);
	KUNIT_EXPECT_EQ(test, data.byte, 0x5a);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_I2C, 0), 1);
}

/*
 * A zero-length message, a write alone, a write before a read or a read,
 * is refused by the I2C core (I2C_AQ_NO_ZERO_LEN) with nothing sent
 */
static void obmf_test_i2c_zero_len(struct kunit *test)
{
	struct obmf_fake *f = i2c_setup(test);
	struct i2c_adapter *adap = i2c_adapter(f);
	u8 r1[1] = {};
	struct i2c_msg m[2] = {
		{ .addr = I2C_ADDR, .len = 0, .buf = r1 },
		{ .addr = I2C_ADDR, .flags = I2C_M_RD, .len = 1, .buf = r1 },
	};

	KUNIT_EXPECT_EQ(test, i2c_transfer(adap, m, 1), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, i2c_transfer(adap, m, 2), -EOPNOTSUPP);
	m[1].len = 0;
	KUNIT_EXPECT_EQ(test, i2c_transfer(adap, &m[1], 1), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, CH_I2C, 0), 0);
}

static struct kunit_case obmf_i2c_cases[] = {
	KUNIT_CASE(obmf_test_i2c_pec),
	KUNIT_CASE(obmf_test_i2c_flags),
	KUNIT_CASE_SLOW(obmf_test_i2c_no_recovery),
	KUNIT_CASE_SLOW(obmf_test_i2c_late_reply),
	KUNIT_CASE(obmf_test_i2c_recover_none),
	KUNIT_CASE(obmf_test_i2c_recover),
	KUNIT_CASE_SLOW(obmf_test_i2c_recover_errors),
	KUNIT_CASE(obmf_test_i2c_recover_gone),
	KUNIT_CASE(obmf_test_i2c_auto_on),
	KUNIT_CASE(obmf_test_i2c_auto_off),
	KUNIT_CASE_SLOW(obmf_test_i2c_held_recover),
	KUNIT_CASE(obmf_test_i2c_held_no_recover),
	KUNIT_CASE(obmf_test_i2c_held_other),
	KUNIT_CASE(obmf_test_i2c_held_read_fails),
	KUNIT_CASE(obmf_test_i2c_held_each),
	KUNIT_CASE(obmf_test_i2c_held_two),
	KUNIT_CASE(obmf_test_i2c_held_gone),
	KUNIT_CASE(obmf_test_i2c_held_unplug),
	KUNIT_CASE(obmf_test_i2c_recovery_lines),
	KUNIT_CASE(obmf_test_i2c_short_config),
	KUNIT_CASE(obmf_test_i2c_speed),
	KUNIT_CASE(obmf_test_i2c_xfer),
	KUNIT_CASE(obmf_test_i2c_response),
	KUNIT_CASE(obmf_test_i2c_name),
	KUNIT_CASE(obmf_test_i2c_retries),
	KUNIT_CASE_SLOW(obmf_test_i2c_unbind_silent),
	KUNIT_CASE(obmf_test_i2c_suspended),
	KUNIT_CASE(obmf_test_i2c_zero_len),
	{}
};

static struct kunit_suite obmf_i2c_suite = {
	.name = "obmf-i2c",
	.suite_init = obmf_test_fn_suite_init,
	.suite_exit = obmf_test_fn_suite_exit,
	.test_cases = obmf_i2c_cases,
};

kunit_test_suite(obmf_i2c_suite);

#endif /* IS_BUILTIN(CONFIG_I2C_OBMF) */

/* The SPI controller driver; only when built in */
#if IS_BUILTIN(CONFIG_SPI_OBMF)

#define SPI_CH 1

/* Table 84 flags: read and write words of 16 bits */
#define SPI_CFG_BPW16 (16 << 18 | 16 << 24)

/* The channels at most after the SPI one, of a type no driver takes */
#define SPI_EXTRA 6

/*
 * Channel 1: an SPI controller channel with request limit @limit and
 * response limit @rlimit, @devices chip selects and @flags, at @rd and
 * @wr Hz, then @extra IPMI channels. Bound; the driver's probe result is
 * the case's to check.
 */
static struct obmf_fake *spi_fake_n(struct kunit *test,
				    const struct software_node *node, u16 limit,
				    u16 rlimit, u32 flags, u8 devices, u32 rd,
				    u32 wr, int extra)
{
	struct test_chan c[1 + SPI_EXTRA] = {
		{ OBMF_TYPE_SPI, OBMF_ROLE_PRODUCER, "spi", limit, 0, 20 },
	};
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct fake_step s = {
		.how = FAKE_INLINE,
		.channel = -1,
		.echo = true,
		.spi_read = true,
	};
	u8 *h;
	int i;

	KUNIT_ASSERT_LE(test, extra, SPI_EXTRA);
	for (i = 1; i <= extra; i++)
		c[i] = (struct test_chan){ OBMF_TYPE_IPMI, OBMF_ROLE_PRODUCER,
					   "ipmi", 516 };
	if (node)
		KUNIT_ASSERT_EQ(test,
				kunit_device_add_software_node(test, f->tp.dev,
							       node),
				0);
	fake_layout(f, c, 1 + extra);
	h = f->mem + fake_ch_off(f, SPI_CH);
	fake_spi_cfg(h + FAKE_CH_HDR_LEN, flags, devices, rd);
	put_unaligned_le32(wr, h + FAKE_CH_HDR_LEN + 16);
	put_unaligned_le16(rlimit, h + FAKE_CH_MAX_RESP);
	f->dflt = s;
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	return f;
}

static struct obmf_fake *spi_fake_lim(struct kunit *test,
				      const struct software_node *node,
				      u16 limit, u16 rlimit, u32 flags,
				      u8 devices, u32 rd, u32 wr)
{
	return spi_fake_n(test, node, limit, rlimit, flags, devices, rd, wr, 0);
}

static struct obmf_fake *spi_fake(struct kunit *test, u16 limit, u32 flags,
				  u8 devices, u32 rd, u32 wr)
{
	return spi_fake_lim(test, NULL, limit, limit, flags, devices, rd, wr);
}

/* The controller spi-obmf registered on channel 1, or NULL */
static struct spi_controller *spi_ctlr(struct obmf_fake *f)
{
	struct kunit *test = f->test;
	struct obmf_channel *ch = chan(f, SPI_CH);
	struct device *dev;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, ch->fdev);
	dev = device_find_any_child(&ch->fdev->adev.dev);
	if (!dev)
		return NULL;
	ret = kunit_add_action_or_reset(test, test_put_device, dev);
	KUNIT_ASSERT_EQ(test, ret, 0);
	return container_of(dev, struct spi_controller, dev);
}

static void spi_dev_remove(void *data)
{
	struct spi_device *spi = data;

	if (device_is_registered(&spi->dev))
		spi_unregister_device(spi);
	spi_dev_put(spi);
}

/*
 * A client on @cs, added as a board's description adds it; NULL if
 * refused. spi_new_device() marks the other chip select slots unused,
 * which some kernels need to add a client at all.
 */
static struct spi_device *spi_client(struct obmf_fake *f, u8 cs, u32 mode,
				     u32 hz)
{
	struct spi_board_info info = {
		.modalias = "obmf-kunit-spi",
		.max_speed_hz = hz,
		.chip_select = cs,
		.mode = mode,
	};
	struct kunit *test = f->test;
	struct spi_controller *ctlr = spi_ctlr(f);
	struct spi_device *spi;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, ctlr);
	spi = spi_new_device(ctlr, &info);
	if (!spi)
		return NULL;
	spi_dev_get(spi);
	ret = kunit_add_action_or_reset(test, spi_dev_remove, spi);
	KUNIT_ASSERT_EQ(test, ret, 0);
	return spi;
}

/* Request @n on channel 1 since @from: command byte, sizes, data */
static const u8 *spi_sent(struct obmf_fake *f, unsigned int from, int n,
			  size_t *len)
{
	int i = from - 1;

	while (n-- >= 0) {
		i = fake_find(f, i + 1, FAKE_SEND, SPI_CH, 0);
		KUNIT_ASSERT_GE(f->test, i, 0);
	}
	*len = f->log[i].len - OBMF_HDR_LEN;
	return f->log[i].msg + OBMF_HDR_LEN;
}

/*
 * Configurations the driver cannot serve leave the channel without a
 * controller, and nothing registered; 4 devices at 20 Hz (one byte a
 * transfer) and limits one byte above the heads are served
 */
static void obmf_test_spi_probe(struct kunit *test)
{
	static const struct {
		const char *what;
		u16 limit;
		u32 flags;
		u8 devices;
		u32 rd;
		u32 wr;
		bool ok;
	} c[] = {
		{ "0 devices", 516, 0, 0, 1000000, 1000000 },
		{ "5 devices", 516, 0, 5, 1000000, 1000000 },
		{ "no read clock", 516, 0, 1, 0, 1000000 },
		{ "no write clock", 516, 0, 1, 1000000, 0 },
		{ "19 Hz", 516, 0, 1, 19, 1000000 },
		{ "NO_CS", 516, SPI_NO_CS, 1, 1000000, 1000000 },
		{ "READY", 516, SPI_READY, 1, 1000000, 1000000 },
		{ "CS_WORD", 516, SPI_CS_WORD, 1, 1000000, 1000000 },
		{ "TX_QUAD", 516, SPI_TX_QUAD, 1, 1000000, 1000000 },
		{ "RX_OCTAL", 516, SPI_RX_OCTAL, 1, 1000000, 1000000 },
		{ "16-bit words", 516, SPI_CFG_BPW16, 1, 1000000, 1000000 },
		{ "limits 5", FAKE_LIMIT_HDR + 5, 0, 1, 1000000, 1000000 },
		{ "4 devices, 20 Hz", 516, 0, 4, 20, 20, true },
		{ "limits 6, mode 3", FAKE_LIMIT_HDR + 6, SPI_MODE_3, 1,
		  1000000, 1000000, true },
		{ "8-bit words", 516, 8 << 18 | 8 << 24, 1, 1000000, 1000000,
		  true },
	};
	struct spi_controller *ctlr;
	struct device_driver *drv;
	struct obmf_fake *f;
	int i;

	for (i = 0; i < ARRAY_SIZE(c); i++) {
		f = spi_fake(test, c[i].limit, c[i].flags, c[i].devices,
			     c[i].rd, c[i].wr);
		ctlr = spi_ctlr(f);
		KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, SPI_CH, -1), 0);
		if (!c[i].ok) {
			KUNIT_EXPECT_NULL_MSG(test, ctlr, "%s", c[i].what);
			drv = chan(f, SPI_CH)->fdev->adev.dev.driver;
			KUNIT_EXPECT_NULL_MSG(test, drv, "%s", c[i].what);
			continue;
		}
		KUNIT_ASSERT_NOT_NULL_MSG(test, ctlr, "%s", c[i].what);
		KUNIT_EXPECT_EQ(test, ctlr->num_chipselect, c[i].devices);
		KUNIT_EXPECT_EQ(test, ctlr->max_speed_hz, c[i].rd);
		KUNIT_EXPECT_EQ(test, ctlr->min_speed_hz, c[i].rd);
		KUNIT_EXPECT_EQ(test, ctlr->mode_bits, c[i].flags & SPI_MODE_3);
		KUNIT_EXPECT_EQ(test, ctlr->bits_per_word_mask,
				SPI_BPW_MASK(8));
	}
}

/*
 * A client must use the channel's mode on the wire and its clock; the
 * SPI core passes CS_WORD, NO_TX and NO_RX and drops a quad mode. The
 * same refusals reach a bound client that calls spi_setup() again,
 * which returns their errno, and so do chip select setup and hold times.
 * User space can ask for another mode or clock at will, so the driver
 * logs those two at debug level only.
 */
static void obmf_test_spi_setup(struct kunit *test)
{
	struct obmf_fake *f =
		spi_fake(test, 516, SPI_MODE_3, 2, 2000000, 1000000);
	struct test_log *log;
	struct spi_device *spi;
	u32 mode;

	/* skips without printk before the case acts; the client's comes later */
	log = test_log_start(test, &chan(f, SPI_CH)->fdev->adev.dev);
	KUNIT_EXPECT_NULL(test, spi_client(f, 0, SPI_MODE_0, 0));
	KUNIT_EXPECT_NULL(test, spi_client(f, 0, SPI_MODE_3 | SPI_CS_HIGH, 0));
	KUNIT_EXPECT_NULL(test, spi_client(f, 0, SPI_MODE_3 | SPI_NO_CS, 0));
	/* rated below the higher of the two clocks */
	KUNIT_EXPECT_NULL(test, spi_client(f, 0, SPI_MODE_3, 1999999));

	spi = spi_client(f, 0, SPI_MODE_3 | SPI_CS_WORD | SPI_NO_TX, 0);
	KUNIT_EXPECT_NOT_NULL(test, spi);
	if (spi)
		KUNIT_EXPECT_EQ(test, spi->max_speed_hz, 2000000);
	spi = spi_client(f, 1, SPI_MODE_3 | SPI_TX_QUAD | SPI_NO_RX, 4000000);
	KUNIT_ASSERT_NOT_NULL(test, spi);
	KUNIT_EXPECT_EQ(test, spi->mode & SPI_TX_QUAD, 0);
	KUNIT_EXPECT_EQ(test, spi->max_speed_hz, 2000000);

	mode = spi->mode;
	log = test_log_start(test, &spi->dev);
	spi->mode = SPI_MODE_0;
	KUNIT_EXPECT_EQ(test, spi_setup(spi), -EINVAL);
	spi->mode = mode | SPI_CS_HIGH;
	KUNIT_EXPECT_EQ(test, spi_setup(spi), -EINVAL);
	spi->mode = mode | SPI_NO_CS;
	KUNIT_EXPECT_EQ(test, spi_setup(spi), -EINVAL);
	spi->mode = mode;
	spi->max_speed_hz = 1999999;
	KUNIT_EXPECT_EQ(test, spi_setup(spi), -EINVAL);
	spi->max_speed_hz = 2000000;
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "channel runs"), 0);
	/* the device times its chip select; a client cannot ask for more */
	spi->cs_setup.value = 10;
	spi->cs_setup.unit = SPI_DELAY_UNIT_NSECS;
	KUNIT_EXPECT_EQ(test, spi_setup(spi), -EINVAL);
	spi->cs_setup.value = 0;
	spi->cs_hold.value = 1;
	spi->cs_hold.unit = SPI_DELAY_UNIT_USECS;
	KUNIT_EXPECT_EQ(test, spi_setup(spi), -EINVAL);
	spi->cs_hold.value = 0;
	KUNIT_EXPECT_EQ(test, spi_setup(spi), 0);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "hold times"), 2);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, SPI_CH, -1), 0);
}

/* Request @n since log index @mark is @want */
#define SPI_EXPECT_SENT(f, mark, n, ...)                                 \
	do {                                                             \
		static const u8 _w[] = { __VA_ARGS__ };                  \
		struct obmf_fake *_f = (f);                              \
		int _n = (n);                                            \
		size_t _len;                                             \
		const u8 *_p = spi_sent(_f, mark, _n, &_len);            \
		KUNIT_EXPECT_EQ_MSG(_f->test, _len, sizeof(_w),          \
				    "request %d", _n);                   \
		KUNIT_EXPECT_MEMEQ_MSG(_f->test, _p, _w,                 \
				       min(_len, sizeof(_w)),            \
				       "request %d", _n);                \
	} while (0)

static int spi_sends(struct obmf_fake *f)
{
	return fake_count(f, FAKE_SEND, SPI_CH, -1);
}

/*
 * Each transfer is one request with its bytes; a message is one chip
 * select window on the client's chip select: the first request asserts,
 * the last releases, a cs_change in between releases and the next
 * asserts again, and the last transfer's cs_change is ignored
 */
static void obmf_test_spi_xfer(struct kunit *test)
{
	struct obmf_fake *f = spi_fake(test, 516, 0, 2, 1000000, 1000000);
	struct spi_device *spi = spi_client(f, 1, 0, 0);
	u8 tx[4] = { 0x9f, 1, 2, 3 }, rx[4], want[4];
	struct spi_transfer t[3] = {};
	unsigned int mark;
	int i, n;

	KUNIT_ASSERT_NOT_NULL(test, spi);
	for (i = 0; i < ARRAY_SIZE(want); i++)
		want[i] = i ^ 0x5a;

	t[0].tx_buf = tx;
	t[0].rx_buf = rx;
	t[0].len = 4;
	mark = f->nlog;
	KUNIT_EXPECT_EQ(test, spi_sync_transfer(spi, t, 1), 0);
	SPI_EXPECT_SENT(f, mark, 0, 0x73, 4, 0, 4, 0, 0x9f, 1, 2, 3);
	KUNIT_EXPECT_MEMEQ(test, rx, want, 4);

	memset(t, 0, sizeof(t));
	t[0].tx_buf = tx;
	t[0].len = 1;
	t[1].rx_buf = rx;
	t[1].len = 3;
	t[2].tx_buf = tx + 1;
	t[2].len = 2;
	memset(rx, 0, sizeof(rx));
	mark = f->nlog;
	n = spi_sends(f);
	KUNIT_EXPECT_EQ(test, spi_sync_transfer(spi, t, 3), 0);
	KUNIT_EXPECT_EQ(test, spi_sends(f), n + 3);
	SPI_EXPECT_SENT(f, mark, 0, 0x62, 1, 0, 0, 0, 0x9f);
	SPI_EXPECT_SENT(f, mark, 1, 0x41, 0, 0, 3, 0);
	SPI_EXPECT_SENT(f, mark, 2, 0x52, 2, 0, 0, 0, 1, 2);
	KUNIT_EXPECT_MEMEQ(test, rx, want, 3);

	t[1].cs_change = 1;
	t[2].cs_change = 1;
	mark = f->nlog;
	n = spi_sends(f);
	KUNIT_EXPECT_EQ(test, spi_sync_transfer(spi, t, 3), 0);
	KUNIT_EXPECT_EQ(test, spi_sends(f), n + 3);
	SPI_EXPECT_SENT(f, mark, 0, 0x62, 1, 0, 0, 0, 0x9f);
	SPI_EXPECT_SENT(f, mark, 1, 0x51, 0, 0, 3, 0);
	SPI_EXPECT_SENT(f, mark, 2, 0x72, 2, 0, 0, 0, 1, 2);

	/* the next message asserts afresh */
	mark = f->nlog;
	KUNIT_EXPECT_EQ(test, spi_sync_transfer(spi, t, 1), 0);
	SPI_EXPECT_SENT(f, mark, 0, 0x72, 1, 0, 0, 0, 0x9f);
}

/*
 * Messages whose chip select moves or delays the channel cannot follow
 * are -EINVAL with nothing sent, and no line logged (user space can send
 * them at will); a transfer without data in the middle, with only a
 * delay, is kept
 */
static void obmf_test_spi_refused(struct kunit *test)
{
	static const char *const what[] = {
		"cs_off",
		"word delay",
		"delay on the last",
		"delay on cs_change",
		"first without data",
		"last without data",
		"cs_change without data",
		"delay after cs_change",
	};
	struct obmf_fake *f = spi_fake(test, 516, 0, 1, 1000000, 1000000);
	struct spi_device *spi = spi_client(f, 0, 0, 0);
	struct spi_transfer t[3];
	struct test_log *log;
	u8 buf[1] = { 0x05 };
	int i, n;

	KUNIT_ASSERT_NOT_NULL(test, spi);
	log = test_log_start(test, &spi->dev);
	for (i = 0; i <= ARRAY_SIZE(what); i++) {
		memset(t, 0, sizeof(t));
		for (n = 0; n < 3; n++) {
			t[n].tx_buf = buf;
			t[n].len = 1;
		}
		switch (i) {
		case 0:
			t[1].cs_off = 1;
			break;
		case 1:
			t[0].word_delay.value = 1;
			break;
		case 2:
			t[2].delay.value = 1;
			break;
		case 3:
			t[1].cs_change = 1;
			t[1].delay.value = 1;
			break;
		case 4:
			t[0].tx_buf = NULL;
			t[0].len = 0;
			break;
		case 5:
			t[2].tx_buf = NULL;
			break;
		case 6:
			t[1].tx_buf = NULL;
			t[1].len = 0;
			t[1].cs_change = 1;
			break;
		case 7:
			t[0].cs_change = 1;
			t[1].tx_buf = NULL;
			t[1].len = 0;
			t[1].delay.value = 1;
			break;
		default:
			t[1].tx_buf = NULL;
			t[1].len = 0;
			t[1].delay.value = 1;
		}
		n = spi_sends(f);
		if (i < ARRAY_SIZE(what)) {
			KUNIT_EXPECT_EQ_MSG(test, spi_sync_transfer(spi, t, 3),
					    -EINVAL, "%s", what[i]);
			KUNIT_EXPECT_EQ_MSG(test, spi_sends(f), n, "%s",
					    what[i]);
		} else {
			KUNIT_EXPECT_EQ(test, spi_sync_transfer(spi, t, 3), 0);
			KUNIT_EXPECT_EQ(test, spi_sends(f), n + 2);
		}
	}
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "refused"), 0);
}

/*
 * A transfer is at most the request payload limit less 5, the response
 * payload limit less 3 (here 37, the lower, from payload limits of 60
 * and 40: limits of 64 and 44 in the 1.0.0 layout, which count the
 * 4-byte header, 60 and 40 in Errata 1) and 1/20 of the clock in bytes;
 * the SPI core cuts a longer one with the chip select held
 */
static void obmf_test_spi_limits(struct kunit *test)
{
	struct obmf_fake *f = spi_fake_lim(test, NULL, FAKE_LIMIT_HDR + 60,
					   FAKE_LIMIT_HDR + 40, 0, 1, 1000000,
					   1000000);
	struct spi_device *spi = spi_client(f, 0, 0, 0);
	struct spi_transfer t = {};
	unsigned int mark;
	size_t len;
	u8 *buf;
	int n;

	KUNIT_ASSERT_NOT_NULL(test, spi);
	buf = kunit_kzalloc(test, 64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	KUNIT_EXPECT_EQ(test, spi_max_transfer_size(spi), 37);

	t.tx_buf = buf;
	t.len = 37;
	n = spi_sends(f);
	KUNIT_EXPECT_EQ(test, spi_sync_transfer(spi, &t, 1), 0);
	KUNIT_EXPECT_EQ(test, spi_sends(f), n + 1);
	t.len = 38;
	mark = f->nlog;
	KUNIT_EXPECT_EQ(test, spi_sync_transfer(spi, &t, 1), 0);
	KUNIT_EXPECT_EQ(test, spi_sends(f), n + 3);
	KUNIT_EXPECT_EQ(test, spi_sent(f, mark, 0, &len)[0], 0x22);
	KUNIT_EXPECT_EQ(test, spi_sent(f, mark, 1, &len)[0], 0x12);

	t.tx_buf = NULL;
	t.rx_buf = buf;
	t.len = 38;
	mark = f->nlog;
	KUNIT_EXPECT_EQ(test, spi_sync_transfer(spi, &t, 1), 0);
	KUNIT_EXPECT_EQ(test, spi_sends(f), n + 5);
	SPI_EXPECT_SENT(f, mark, 0, 0x21, 0, 0, 37, 0);
	SPI_EXPECT_SENT(f, mark, 1, 0x11, 0, 0, 1, 0);
	KUNIT_EXPECT_EQ(test, buf[36], 36 ^ 0x5a);
	KUNIT_EXPECT_EQ(test, buf[37], 0x5a);

	/* 200 Hz: 10 bytes a transfer */
	f = spi_fake(test, 516, 0, 1, 200, 400);
	spi = spi_client(f, 0, 0, 0);
	KUNIT_ASSERT_NOT_NULL(test, spi);
	KUNIT_EXPECT_EQ(test, spi_max_transfer_size(spi), 10);
	t.tx_buf = buf;
	t.rx_buf = NULL;
	t.len = 25;
	t.speed_hz = 0;
	mark = f->nlog;
	KUNIT_EXPECT_EQ(test, spi_sync_transfer(spi, &t, 1), 0);
	KUNIT_EXPECT_EQ(test, spi_sends(f), 3);
	KUNIT_EXPECT_EQ(test, spi_sent(f, mark, 2, &len)[1], 5);
}

/*
 * A failed transfer ends the message with its errno; then one write
 * without data releases the chip select, and the failed command is not
 * sent again. A reply of the wrong size is -EPROTO, counted.
 */
static void obmf_test_spi_errors(struct kunit *test)
{
	static const struct {
		u8 status;
		int err;
	} st[] = {
		{ OBMF_STATUS_INVALID, -EIO },
		{ OBMF_STATUS_TIMEOUT, -ETIMEDOUT },
		{ OBMF_STATUS_BUSY, -EBUSY },
		{ OBMF_STATUS_PERMANENT_ERROR, -EIO },
		{ OBMF_STATUS_UNKNOWN_CHANNEL, -EIO },
		{ OBMF_STATUS_SIZE_UNSUPPORTED, -EMSGSIZE },
		{ 0x40, -EIO },
		{ 0x7f, -EIO },
	};
	struct obmf_fake *f = spi_fake(test, 516, 0, 2, 1000000, 1000000);
	struct spi_device *spi = spi_client(f, 1, 0, 0);
	struct fake_step s = { .how = FAKE_INLINE,
			       .channel = -1,
			       .echo = true };
	u8 buf[2] = { 0x03, 0x00 };
	struct spi_transfer t[2] = {
		{ .tx_buf = buf, .len = 2 },
		{ .rx_buf = buf, .len = 2 },
	};
	unsigned int mark;
	int i, n;

	KUNIT_ASSERT_NOT_NULL(test, spi);
	for (i = 0; i < ARRAY_SIZE(st); i++) {
		s.status = st[i].status;
		fake_push(f, &s);
		mark = f->nlog;
		n = spi_sends(f);
		KUNIT_EXPECT_EQ_MSG(test, spi_sync_transfer(spi, t, 2),
				    st[i].err, "status %#x", st[i].status);
		KUNIT_EXPECT_EQ_MSG(test, spi_sends(f), n + 2, "status %#x",
				    st[i].status);
		SPI_EXPECT_SENT(f, mark, 1, 0x52, 0, 0, 0, 0);
	}

	/* a write answered with a read size */
	s.status = 0;
	s.plen = 2;
	s.payload[0] = 2;
	fake_push(f, &s);
	mark = f->nlog;
	n = spi_sends(f);
	KUNIT_EXPECT_EQ(test, spi_sync_transfer(spi, t, 2), -EPROTO);
	KUNIT_EXPECT_EQ(test, spi_sends(f), n + 2);
	SPI_EXPECT_SENT(f, mark, 1, 0x52, 0, 0, 0, 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, SPI_CH), OBMF_CH_PROTOCOL_ERRORS),
			1);

	/* a read answered short, and one whose size is not the read's */
	s.plen = 3;
	s.payload[0] = 2;
	fake_push(f, &s);
	n = spi_sends(f);
	KUNIT_EXPECT_EQ(test, spi_sync_transfer(spi, &t[1], 1), -EPROTO);
	KUNIT_EXPECT_EQ(test, spi_sends(f), n + 2);
	s.plen = 4;
	s.payload[0] = 1;
	fake_push(f, &s);
	n = spi_sends(f);
	KUNIT_EXPECT_EQ(test, spi_sync_transfer(spi, &t[1], 1), -EPROTO);
	KUNIT_EXPECT_EQ(test, spi_sends(f), n + 2);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, SPI_CH), OBMF_CH_PROTOCOL_ERRORS),
			3);

	/* a failed release is logged; the next message asserts again */
	s.status = OBMF_STATUS_INVALID;
	s.plen = 0;
	fake_push(f, &s);
	fake_push(f, &s);
	n = spi_sends(f);
	KUNIT_EXPECT_EQ(test, spi_sync_transfer(spi, t, 2), -EIO);
	KUNIT_EXPECT_EQ(test, spi_sends(f), n + 2);
	mark = f->nlog;
	KUNIT_EXPECT_EQ(test, spi_sync_transfer(spi, t, 2), 0);
	SPI_EXPECT_SENT(f, mark, 0, 0x62, 2, 0, 0, 0, 0x03, 0x00);

	/* a read answered with two bytes after its data */
	s.status = 0;
	s.plen = 6;
	memcpy(s.payload, "\x02\x00\x5a\xa5\xee\xef", 6);
	fake_push(f, &s);
	memset(buf, 0, sizeof(buf));
	KUNIT_EXPECT_EQ(test, spi_sync_transfer(spi, &t[1], 1), 0);
	KUNIT_EXPECT_EQ(test, buf[0], 0x5a);
	KUNIT_EXPECT_EQ(test, buf[1], 0xa5);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, SPI_CH), OBMF_CH_PROTOCOL_ERRORS),
			3);
}

/*
 * No answer in time: -ETIMEDOUT, and the release goes out once the late
 * answer ends the core's hold
 */
static void obmf_test_spi_timeout(struct kunit *test)
{
	struct obmf_fake *f = spi_fake(test, 516, 0, 1, 1000000, 1000000);
	struct spi_device *spi = spi_client(f, 0, 0, 0);
	struct fake_step s = {
		.how = FAKE_WORK,
		.delay_ms = OBMF_DEFAULT_TIMEOUT_MS + 300,
		.channel = -1,
	};
	u8 buf[1] = { 0x05 };
	struct spi_transfer t = { .tx_buf = buf, .rx_buf = buf, .len = 1 };
	unsigned int mark;
	int n;

	KUNIT_ASSERT_NOT_NULL(test, spi);
	fake_push(f, &s);
	mark = f->nlog;
	n = spi_sends(f);
	KUNIT_EXPECT_EQ(test, spi_sync_transfer(spi, &t, 1), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, spi_sends(f), n + 2);
	SPI_EXPECT_SENT(f, mark, 0, 0x33, 1, 0, 1, 0, 0x05);
	SPI_EXPECT_SENT(f, mark, 1, 0x12, 0, 0, 0, 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, SPI_CH), OBMF_CH_TIMEOUTS), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, SPI_CH), OBMF_CH_RX_LATE), 1);
}

static int spi_one(struct spi_device *spi)
{
	u8 buf[1] = { 0x05 };
	struct spi_transfer t = { .tx_buf = buf, .len = 1 };

	return spi_sync_transfer(spi, &t, 1);
}

/*
 * Unbinding the driver from the channel, with a client and the device
 * answering, removes the client and sends nothing; bound again, the
 * channel serves a new client
 */
static void obmf_test_spi_unbind(struct kunit *test)
{
	struct obmf_fake *f = spi_fake(test, 516, 0, 1, 1000000, 1000000);
	struct spi_device *spi = spi_client(f, 0, 0, 0);
	struct device *dev = &chan(f, SPI_CH)->fdev->adev.dev;
	int n;

	KUNIT_ASSERT_NOT_NULL(test, spi);
	KUNIT_EXPECT_EQ(test, spi_one(spi), 0);
	n = spi_sends(f);
	device_release_driver(dev);
	KUNIT_EXPECT_FALSE(test, device_is_registered(&spi->dev));
	KUNIT_EXPECT_EQ(test, spi_sends(f), n);
	KUNIT_ASSERT_EQ(test, device_attach(dev), 1);
	spi = spi_client(f, 0, 0, 0);
	KUNIT_ASSERT_NOT_NULL(test, spi);
	KUNIT_EXPECT_EQ(test, spi_one(spi), 0);
	KUNIT_EXPECT_EQ(test, spi_sends(f), n + 1);
}

struct spi_queued {
	struct spi_message m;
	struct spi_transfer t;
	u8 buf[1];
	struct completion done;
};

static void spi_queued_done(void *data)
{
	complete(data);
}

/*
 * Unbinding the driver while the device has stopped answering, with two
 * messages an in-kernel client queued: the one waiting for its answer
 * ends -ETIMEDOUT at its timeout, the release after it fails within its
 * own wait, with one line: -EBUSY, not sent, as the channel is held for
 * the answer the device owes, or, where the send itself timed out and
 * left no hold, sent and failed on that send. The next message, whose
 * client has gone, ends -ESHUTDOWN at once; the unbind ends inside the
 * SPI core's 5 s wait for an idle queue.
 */
static void spi_unbind_silent(struct kunit *test, struct obmf_fake *f)
{
	static const int want[2] = { -ETIMEDOUT, -ESHUTDOWN };
	bool held = !READ_ONCE(f->send_sleep_ret);
	struct spi_device *spi = spi_client(f, 0, 0, 0);
	struct spi_controller *ctlr = spi_ctlr(f);
	struct device *dev = &chan(f, SPI_CH)->fdev->adev.dev;
	struct fake_step s = { .how = FAKE_NEVER, .channel = -1 };
	unsigned int mark = f->nlog;
	struct test_log *log;
	struct spi_queued *q;
	ktime_t start;
	s64 ms;
	int i, n;

	KUNIT_ASSERT_NOT_NULL(test, spi);
	log = test_log_start(test, &spi->dev);
	test_log_also(log, &ctlr->dev);
	/*
	 * Not freed by KUnit: a case that stops while the SPI core still
	 * holds a message leaks it rather than freeing it under the core
	 */
	q = kzalloc_objs(*q, 2, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, q);
	for (i = 0; i < 4; i++)
		fake_push(f, &s);
	n = spi_sends(f);
	for (i = 0; i < 2; i++) {
		q[i].t.tx_buf = q[i].buf;
		q[i].t.len = 1;
		init_completion(&q[i].done);
		spi_message_init_with_transfers(&q[i].m, &q[i].t, 1);
		q[i].m.complete = spi_queued_done;
		q[i].m.context = &q[i].done;
		KUNIT_ASSERT_EQ(test, spi_async(spi, &q[i].m), 0);
	}
	/* the first request is out, waiting for its answer */
	for (i = 0; i < 50 && spi_sends(f) == n; i++)
		msleep(20);
	KUNIT_ASSERT_EQ(test, spi_sends(f), n + 1);

	start = ktime_get();
	device_release_driver(dev);
	ms = ktime_ms_delta(ktime_get(), start);
	KUNIT_EXPECT_LT(test, ms, 4500);
	for (i = 0; i < 2; i++) {
		KUNIT_EXPECT_TRUE(test, completion_done(&q[i].done));
		/* the messages' memory must outlive a failed check */
		if (!wait_for_completion_timeout(&q[i].done, 10 * HZ))
			KUNIT_FAIL_AND_ABORT(test, "message %d never ended", i);
		KUNIT_EXPECT_EQ(test, q[i].m.status, want[i]);
	}
	kfree(q);
	KUNIT_EXPECT_EQ(test, spi_sends(f), n + (held ? 1 : 2));
	if (!held)
		SPI_EXPECT_SENT(f, mark, 1, 0x12, 0, 0, 0, 0);
	KUNIT_EXPECT_FALSE(test, device_is_registered(&spi->dev));
	KUNIT_EXPECT_EQ(test, test_log_wait(test, log, "not released", 1, 1000),
			1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "destroying queue"), 0);
}

static void obmf_test_spi_unbind_silent(struct kunit *test)
{
	spi_unbind_silent(test, spi_fake(test, 516, 0, 1, 1000000, 1000000));
}

/*
 * The same with a device that takes no data: every send takes its whole
 * timeout and fails, the SPI channel's too, while @n other channels send
 * requests that wait @wait_ms in a loop. The two messages end as above,
 * within the same bound, however long the other channels' sends take.
 */
static void spi_unbind_busy(struct kunit *test, int n, unsigned int wait_ms)
{
	static const int chs[SPI_EXTRA] = { 2, 3, 4, 5, 6, 7 };
	struct obmf_fake *f;
	struct test_busy *b;

	f = spi_fake_n(test, NULL, 516, 516, 0, 1, 1000000, 1000000, n);
	WRITE_ONCE(f->send_sleep_ret, -ETIMEDOUT);
	WRITE_ONCE(f->send_sleep_ms, OBMF_MAX_TIMEOUT_MS);
	b = test_busy_start(f, chs, n, wait_ms);
	spi_unbind_silent(test, f);
	test_busy_end(f, b, n);
	WRITE_ONCE(f->send_sleep_ms, 0);
	WRITE_ONCE(f->send_sleep_ret, 0);
}

/* Five other channels at the default wait */
static void obmf_test_spi_unbind_busy(struct kunit *test)
{
	spi_unbind_busy(test, 5, 0);
}

/* One other channel at the longest wait, as a serial port after timeouts */
static void obmf_test_spi_unbind_long_send(struct kunit *test)
{
	spi_unbind_busy(test, 1, OBMF_MAX_TIMEOUT_MS);
}

#define SPI_SLOW_N 8

/* A message of up to SPI_SLOW_N one-byte writes */
struct spi_slow_msg {
	struct spi_message m;
	struct spi_transfer t[SPI_SLOW_N];
	u8 buf[SPI_SLOW_N];
	struct completion done;
};

/* Every answer from an hrtimer, 100 ms inside the request's wait */
static void spi_slow(struct obmf_fake *f, bool slow)
{
	guard(spinlock_irqsave)
		(&f->lock);
	f->dflt.how = slow ? FAKE_TIMER : FAKE_INLINE;
	f->dflt.delay_ms = slow ? OBMF_DEFAULT_TIMEOUT_MS - 100 : 0;
}

/*
 * @nmsg messages of @nxfer transfers queued on @spi. Not freed by KUnit:
 * a case that stops while the SPI core still holds a message leaks it
 * rather than freeing it under the core.
 */
static struct spi_slow_msg *
spi_slow_queue(struct kunit *test, struct spi_device *spi, int nmsg, int nxfer)
{
	struct spi_slow_msg *q = kzalloc_objs(*q, nmsg, GFP_KERNEL);
	int i, j;

	KUNIT_ASSERT_NOT_NULL(test, q);
	for (i = 0; i < nmsg; i++) {
		for (j = 0; j < nxfer; j++) {
			q[i].buf[j] = j;
			q[i].t[j].tx_buf = &q[i].buf[j];
			q[i].t[j].len = 1;
		}
		init_completion(&q[i].done);
		spi_message_init_with_transfers(&q[i].m, q[i].t, nxfer);
		q[i].m.complete = spi_queued_done;
		q[i].m.context = &q[i].done;
		KUNIT_ASSERT_EQ(test, spi_async(spi, &q[i].m), 0);
	}
	return q;
}

/* Every message ended; a case aborts, leaking them, if one never does */
static void spi_slow_wait(struct kunit *test, struct spi_slow_msg *q, int nmsg)
{
	int i;

	for (i = 0; i < nmsg; i++)
		if (!wait_for_completion_timeout(&q[i].done, 10 * HZ))
			KUNIT_FAIL_AND_ABORT(test, "message %d never ended", i);
}

/* Waits for the first request of the channel after @n */
static void spi_wait_out(struct obmf_fake *f, int n)
{
	int i;

	for (i = 0; i < 50 && spi_sends(f) == n; i++)
		msleep(20);
	KUNIT_ASSERT_EQ(f->test, spi_sends(f), n + 1);
}

/*
 * Unbinding with a device that answers each request just inside its
 * wait and @nmsg messages of @nxfer transfers an in-kernel client queued,
 * the first request out: once the SPI core has removed the client, what
 * is left fails at once without being sent, so the queue drains well
 * inside the core's wait, with no timeout and no core line. @iface
 * unbinds the interface with the device present instead of the driver.
 * The messages are checked by the caller.
 */
static struct spi_slow_msg *spi_unbind_slow(struct kunit *test,
					    struct obmf_fake *f, bool iface,
					    int nmsg, int nxfer, int *sends)
{
	struct spi_device *spi = spi_client(f, 0, 0, 0);
	struct spi_controller *ctlr = spi_ctlr(f);
	struct obmf_channel *ch = chan(f, SPI_CH);
	struct device *dev = &ch->fdev->adev.dev;
	long timeouts = ch_cnt(ch, OBMF_CH_TIMEOUTS);
	struct spi_slow_msg *q;
	struct test_log *log;
	ktime_t start;
	int n, failed;
	s64 ms;

	KUNIT_ASSERT_NOT_NULL(test, spi);
	log = test_log_start(test, iface ? f->tp.dev : &spi->dev);
	test_log_also(log, &ctlr->dev);
	n = spi_sends(f);
	spi_slow(f, true);
	q = spi_slow_queue(test, spi, nmsg, nxfer);
	spi_wait_out(f, n);

	start = ktime_get();
	if (iface)
		fake_unbind(f);
	else
		device_release_driver(dev);
	ms = ktime_ms_delta(ktime_get(), start);
	KUNIT_EXPECT_LT(test, ms, 2500);
	KUNIT_EXPECT_TRUE(test, completion_done(&q[nmsg - 1].done));
	spi_slow_wait(test, q, nmsg);
	KUNIT_EXPECT_FALSE(test, device_is_registered(&spi->dev));
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "destroying queue"), 0);
	if (iface) {
		KUNIT_EXPECT_EQ(test,
				test_log_lines(test, log, "device stopped"), 0);
	} else {
		KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TIMEOUTS), timeouts);
		KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "not released"),
				0);
		/* the SPI core's line for each message that failed */
		failed = test_log_lines(test, log, "SPI transfer failed");
		KUNIT_EXPECT_EQ(test, failed, nmsg == 1 ? 1 : nmsg - 1);
	}
	*sends = spi_sends(f) - n;
	return q;
}

/* Eight messages of one transfer: the first answered, seven -ESHUTDOWN */
static void spi_unbind_slow_msgs(struct kunit *test, bool iface)
{
	struct obmf_fake *f = spi_fake(test, 516, 0, 1, 1000000, 1000000);
	struct spi_slow_msg *q;
	int i, sends;

	q = spi_unbind_slow(test, f, iface, SPI_SLOW_N, 1, &sends);
	KUNIT_EXPECT_EQ(test, sends, 1);
	KUNIT_EXPECT_EQ(test, q[0].m.status, 0);
	for (i = 1; i < SPI_SLOW_N; i++)
		KUNIT_EXPECT_EQ_MSG(test, q[i].m.status, -ESHUTDOWN,
				    "message %d", i);
	kfree(q);
}

static void obmf_test_spi_unbind_slow(struct kunit *test)
{
	spi_unbind_slow_msgs(test, false);
}

/* The same through the interface's unbind, which stops no timeout here */
static void obmf_test_spi_iface_unbind_slow(struct kunit *test)
{
	spi_unbind_slow_msgs(test, true);
}

/*
 * One message of eight transfers, one chip select window: the first is
 * answered and keeps the chip select, so the next sends only the release
 * that de-asserts it; the message ends -ESHUTDOWN after one transfer
 */
static void obmf_test_spi_unbind_slow_long(struct kunit *test)
{
	struct obmf_fake *f = spi_fake(test, 516, 0, 1, 1000000, 1000000);
	unsigned int mark = f->nlog;
	struct spi_slow_msg *q;
	int sends;

	q = spi_unbind_slow(test, f, false, 1, SPI_SLOW_N, &sends);
	KUNIT_EXPECT_EQ(test, sends, 2);
	KUNIT_EXPECT_EQ(test, q[0].m.status, -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, q[0].m.actual_length, 1);
	kfree(q);
	SPI_EXPECT_SENT(f, mark, 0, 0x22, 1, 0, 0, 0, 0);
	SPI_EXPECT_SENT(f, mark, 1, 0x12, 0, 0, 0, 0);
}

/*
 * One of two clients removed while its messages wait behind one in
 * flight, the device answering slowly: its leftovers fail -ESHUTDOWN
 * with nothing sent, the other client's message goes out, and a new
 * client on the removed one's chip select is served
 */
static void obmf_test_spi_client_removed(struct kunit *test)
{
	struct obmf_fake *f = spi_fake(test, 516, 0, 2, 1000000, 1000000);
	struct spi_device *spi0 = spi_client(f, 0, 0, 0);
	struct spi_device *spi1 = spi_client(f, 1, 0, 0);
	unsigned int mark = f->nlog;
	struct spi_slow_msg *q0, *q1;
	int n;

	KUNIT_ASSERT_NOT_NULL(test, spi0);
	KUNIT_ASSERT_NOT_NULL(test, spi1);
	n = spi_sends(f);
	spi_slow(f, true);
	q0 = spi_slow_queue(test, spi0, 3, 1);
	q1 = spi_slow_queue(test, spi1, 1, 1);
	spi_wait_out(f, n);
	spi_unregister_device(spi0);
	spi_slow_wait(test, q0, 3);
	spi_slow_wait(test, q1, 1);
	KUNIT_EXPECT_EQ(test, q0[0].m.status, 0);
	KUNIT_EXPECT_EQ(test, q0[1].m.status, -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, q0[2].m.status, -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, q1[0].m.status, 0);
	kfree(q0);
	kfree(q1);
	KUNIT_EXPECT_EQ(test, spi_sends(f), n + 2);
	/* chip select 0, then 1 */
	SPI_EXPECT_SENT(f, mark, 0, 0x32, 1, 0, 0, 0, 0);
	SPI_EXPECT_SENT(f, mark, 1, 0x72, 1, 0, 0, 0, 0);

	spi_slow(f, false);
	spi0 = spi_client(f, 0, 0, 0);
	KUNIT_ASSERT_NOT_NULL(test, spi0);
	KUNIT_EXPECT_EQ(test, spi_one(spi0), 0);
	KUNIT_EXPECT_EQ(test, spi_sends(f), n + 3);
}

struct spi_call {
	struct work_struct work;
	struct spi_device *spi;
	int ret;
	struct completion done;
};

static void spi_call_work(struct work_struct *w)
{
	struct spi_call *c = container_of(w, struct spi_call, work);

	c->ret = spi_one(c->spi);
	complete(&c->done);
}

/*
 * Unplug with a client bound and its transfer waiting: the transfer ends
 * -ESHUTDOWN at once, no release is sent, and the client is removed
 */
static void obmf_test_spi_unplug(struct kunit *test)
{
	struct obmf_fake *f = spi_fake(test, 516, 0, 1, 1000000, 1000000);
	struct spi_device *spi = spi_client(f, 0, 0, 0);
	struct fake_step s = { .how = FAKE_NEVER, .channel = -1 };
	struct spi_call *c;
	unsigned int sends;
	int n;

	KUNIT_ASSERT_NOT_NULL(test, spi);
	c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, c);
	c->spi = spi;
	init_completion(&c->done);
	INIT_WORK(&c->work, spi_call_work);
	fake_push(f, &s);
	n = spi_sends(f);
	sends = f->sends;
	queue_work(f->callwq, &c->work);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	f->attached = false;
	fake_unbind(f);
	KUNIT_ASSERT_TRUE(test, test_wait(&c->done));
	flush_work(&c->work);
	KUNIT_EXPECT_EQ(test, c->ret, -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, spi_sends(f), n + 1);
	KUNIT_EXPECT_FALSE(test, device_is_registered(&spi->dev));
}

/*
 * A transfer that finds the device gone (-ENODEV) or that the unplug ends
 * (-ESHUTDOWN) sends no release; a release that gets either is not
 * logged, and one the device refuses is
 */
static void obmf_test_spi_gone(struct kunit *test)
{
	static const int gone[] = { -ENODEV, -ESHUTDOWN };
	struct obmf_fake *f = spi_fake(test, 516, 0, 2, 1000000, 1000000);
	struct spi_device *spi = spi_client(f, 1, 0, 0);
	struct fake_step busy = { .how = FAKE_INLINE,
				  .channel = -1,
				  .echo = true,
				  .status = OBMF_STATUS_BUSY };
	struct fake_step s = {};
	struct test_log *log;
	int i, n;

	KUNIT_ASSERT_NOT_NULL(test, spi);
	log = test_log_start(test, &spi->dev);
	for (i = 0; i < ARRAY_SIZE(gone); i++) {
		s.send_ret = gone[i];
		fake_push(f, &s);
		n = spi_sends(f);
		KUNIT_EXPECT_EQ_MSG(test, spi_one(spi), gone[i], "errno %d",
				    gone[i]);
		KUNIT_EXPECT_EQ_MSG(test, spi_sends(f), n + 1, "errno %d",
				    gone[i]);
		fake_push(f, &busy);
		fake_push(f, &s);
		n = spi_sends(f);
		KUNIT_EXPECT_EQ_MSG(test, spi_one(spi), -EBUSY, "errno %d",
				    gone[i]);
		KUNIT_EXPECT_EQ_MSG(test, spi_sends(f), n + 2, "errno %d",
				    gone[i]);
	}
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "not released"), 0);
	fake_push(f, &busy);
	fake_push(f, &busy);
	KUNIT_EXPECT_EQ(test, spi_one(spi), -EBUSY);
	KUNIT_EXPECT_EQ(test, test_log_wait(test, log, "not released", 1, 1000),
			1);
}

/*
 * While suspended a message is -ESHUTDOWN from the SPI core with nothing
 * sent; after resume it goes out
 */
static void obmf_test_spi_suspend(struct kunit *test)
{
	struct obmf_fake *f = spi_fake(test, 516, 0, 1, 1000000, 1000000);
	struct spi_device *spi = spi_client(f, 0, 0, 0);
	struct device *dev = &chan(f, SPI_CH)->fdev->adev.dev;
	const struct dev_pm_ops *pm = dev->driver->pm;
	int n;

	KUNIT_ASSERT_NOT_NULL(test, spi);
	if (!pm || !pm->suspend)
		kunit_skip(test, "no system sleep");
	n = spi_sends(f);
	KUNIT_ASSERT_EQ(test, pm->suspend(dev), 0);
	KUNIT_EXPECT_EQ(test, spi_one(spi), -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, spi_sends(f), n);
	KUNIT_ASSERT_EQ(test, pm->resume(dev), 0);
	KUNIT_EXPECT_EQ(test, spi_one(spi), 0);
	KUNIT_EXPECT_EQ(test, spi_sends(f), n + 1);
}

/*
 * Calls the suspend callback with messages queued that keep the SPI core's
 * queue busy past its 5 s wait: the suspend fails -EBUSY with the core's
 * line, and, as the PM core does after a failed suspend, no resume
 * follows. The controller is not left marked suspended. Returns the log.
 */
static struct test_log *spi_suspend_busy(struct kunit *test,
					 struct obmf_fake *f)
{
	struct spi_controller *ctlr = spi_ctlr(f);
	struct device *dev = &chan(f, SPI_CH)->fdev->adev.dev;
	struct test_log *log;
	ktime_t start;
	s64 ms;

	log = test_log_start(test, &ctlr->dev);
	start = ktime_get();
	KUNIT_EXPECT_EQ(test, dev->driver->pm->suspend(dev), -EBUSY);
	ms = ktime_ms_delta(ktime_get(), start);
	kunit_info(test, "suspend failed after %lld ms\n", ms);
	KUNIT_EXPECT_GE(test, ms, 4900);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "queue stop failed"),
			1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "queue restart failed"),
			1);
	KUNIT_EXPECT_FALSE(test, ctlr->flags & SPI_CONTROLLER_SUSPENDED);
	return log;
}

/*
 * A system suspend while the device answers each request only after its
 * timeout, with two messages an in-kernel client queued, the first
 * request out: each message takes its request's timeout, the core's hold
 * until the late answer and the release's timeout, so the queue is still
 * busy when the SPI core gives up. Both messages still go out and end
 * -ETIMEDOUT; then the client is served, once the last late answer ends
 * the hold. A later suspend, with the queue idle, succeeds and resumes
 * as usual.
 */
static void obmf_test_spi_suspend_silent(struct kunit *test)
{
	struct obmf_fake *f = spi_fake(test, 516, 0, 1, 1000000, 1000000);
	struct spi_device *spi = spi_client(f, 0, 0, 0);
	struct device *dev = &chan(f, SPI_CH)->fdev->adev.dev;
	struct fake_step s = {
		.how = FAKE_WORK,
		.delay_ms = OBMF_DEFAULT_TIMEOUT_MS + 800,
		.channel = -1,
	};
	const struct dev_pm_ops *pm;
	struct test_log *log;
	struct spi_queued *q;
	int i, n;

	KUNIT_ASSERT_NOT_NULL(test, spi);
	pm = dev->driver->pm;
	if (!pm || !pm->suspend)
		kunit_skip(test, "no system sleep");
	/*
	 * Not freed by KUnit: a case that stops while the SPI core still
	 * holds a message leaks it rather than freeing it under the core
	 */
	q = kzalloc_objs(*q, 2, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, q);
	for (i = 0; i < 4; i++)
		fake_push(f, &s);
	n = spi_sends(f);
	for (i = 0; i < 2; i++) {
		q[i].t.tx_buf = q[i].buf;
		q[i].t.len = 1;
		init_completion(&q[i].done);
		spi_message_init_with_transfers(&q[i].m, &q[i].t, 1);
		q[i].m.complete = spi_queued_done;
		q[i].m.context = &q[i].done;
		KUNIT_ASSERT_EQ(test, spi_async(spi, &q[i].m), 0);
	}
	spi_wait_out(f, n);

	log = spi_suspend_busy(test, f);
	for (i = 0; i < 2; i++) {
		if (!wait_for_completion_timeout(&q[i].done, 10 * HZ))
			KUNIT_FAIL_AND_ABORT(test, "message %d never ended", i);
		KUNIT_EXPECT_EQ(test, q[i].m.status, -ETIMEDOUT);
	}
	kfree(q);
	KUNIT_EXPECT_EQ(test, spi_sends(f), n + 4);
	KUNIT_EXPECT_EQ(test, spi_one(spi), 0);
	KUNIT_EXPECT_EQ(test, spi_sends(f), n + 5);

	KUNIT_ASSERT_EQ(test, pm->suspend(dev), 0);
	KUNIT_EXPECT_EQ(test, spi_one(spi), -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, spi_sends(f), n + 5);
	KUNIT_ASSERT_EQ(test, pm->resume(dev), 0);
	KUNIT_EXPECT_EQ(test, spi_one(spi), 0);
	KUNIT_EXPECT_EQ(test, spi_sends(f), n + 6);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "queue restart failed"),
			1);
}

/*
 * The same with a device that answers each request just inside its wait
 * and SPI_SLOW_N messages queued: every message still goes out and
 * succeeds, with no timeout, and the client is served after
 */
static void obmf_test_spi_suspend_slow(struct kunit *test)
{
	struct obmf_fake *f = spi_fake(test, 516, 0, 1, 1000000, 1000000);
	struct spi_device *spi = spi_client(f, 0, 0, 0);
	struct obmf_channel *ch = chan(f, SPI_CH);
	const struct dev_pm_ops *pm;
	struct spi_slow_msg *q;
	long timeouts;
	int i, n;

	KUNIT_ASSERT_NOT_NULL(test, spi);
	pm = ch->fdev->adev.dev.driver->pm;
	if (!pm || !pm->suspend)
		kunit_skip(test, "no system sleep");
	timeouts = ch_cnt(ch, OBMF_CH_TIMEOUTS);
	n = spi_sends(f);
	spi_slow(f, true);
	q = spi_slow_queue(test, spi, SPI_SLOW_N, 1);
	spi_wait_out(f, n);

	spi_suspend_busy(test, f);
	spi_slow_wait(test, q, SPI_SLOW_N);
	for (i = 0; i < SPI_SLOW_N; i++)
		KUNIT_EXPECT_EQ_MSG(test, q[i].m.status, 0, "message %d", i);
	kfree(q);
	KUNIT_EXPECT_EQ(test, spi_sends(f), n + SPI_SLOW_N);
	spi_slow(f, false);
	KUNIT_EXPECT_EQ(test, spi_one(spi), 0);
	KUNIT_EXPECT_EQ(test, spi_sends(f), n + SPI_SLOW_N + 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TIMEOUTS), timeouts);
}

#if IS_ENABLED(CONFIG_SPI_OBMF_SPIDEV)
static const struct software_node sw_spidev = { .name = "obmf-test-spidev" };

static const struct software_node sw_spidev_spi = {
	.name = "spi@1",
	.parent = &sw_spidev,
	.properties = sw_reg1,
};

static const struct software_node sw_spidev_flash = {
	.name = "flash@0",
	.parent = &sw_spidev_spi,
};

static const struct software_node *const sw_spidev_nodes[] = {
	&sw_spidev,
	&sw_spidev_spi,
	&sw_spidev_flash,
	NULL,
};

static int spi_count_spidev(struct device *dev, void *data)
{
	struct spi_device *spi = to_spi_device(dev);

	if (!strcmp(spi->modalias, "spidev") && dev->driver &&
	    !strcmp(dev->driver->name, "spidev"))
		(*(int *)data)++;
	return 0;
}

static int spi_spidevs(struct spi_controller *ctlr)
{
	int n = 0;

	device_for_each_child(&ctlr->dev, &n, spi_count_spidev);
	return n;
}

/*
 * Whether the kernel command line sets spi_obmf.auto_bind_spidev, the
 * only way to set it for the built-in driver these cases run against
 */
static bool spi_auto_bind_set(struct kunit *test)
{
	char *args, *param, *val;
	bool on = false, b;

	args = kunit_kstrdup(test, saved_command_line, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, args);
	while (*args) {
		args = next_arg(args, &param, &val);
		if (!parameq(param, "spi_obmf.auto_bind_spidev"))
			continue;
		on = !val || (!kstrtobool(val, &b) && b);
	}
	return on;
}

/*
 * With auto_bind_spidev set: spidev bound on each chip select of a
 * channel the firmware describes no client for, gone at unbind; none on
 * a channel whose firmware node has a client. Skipped only when spidev
 * is not registered or the parameter is off: with both, a binding that
 * adds no spidev fails.
 */
static void obmf_test_spi_spidev(struct kunit *test)
{
	struct obmf_fake *f;
	struct spi_controller *ctlr;
	int ret;

	if (!driver_find("spidev", &spi_bus_type) || !spi_auto_bind_set(test))
		kunit_skip(test,
			   "needs spidev and spi_obmf.auto_bind_spidev=1");
	f = spi_fake(test, 516, 0, 3, 1000000, 1000000);
	ctlr = spi_ctlr(f);
	KUNIT_ASSERT_NOT_NULL(test, ctlr);
	KUNIT_EXPECT_EQ(test, spi_spidevs(ctlr), 3);
	device_release_driver(&chan(f, SPI_CH)->fdev->adev.dev);
	KUNIT_EXPECT_EQ(test, spi_spidevs(ctlr), 0);

	ret = kunit_software_node_register_node_group(test, sw_spidev_nodes);
	KUNIT_ASSERT_EQ(test, ret, 0);
	f = spi_fake_lim(test, &sw_spidev, 516, 516, 0, 2, 1000000, 1000000);
	ctlr = spi_ctlr(f);
	KUNIT_ASSERT_NOT_NULL(test, ctlr);
	KUNIT_EXPECT_PTR_EQ(test, dev_fwnode(&ctlr->dev),
			    software_node_fwnode(&sw_spidev_spi));
	KUNIT_EXPECT_EQ(test, spi_spidevs(ctlr), 0);
}
#endif

static struct kunit_case obmf_spi_cases[] = {
	KUNIT_CASE(obmf_test_spi_probe),
	KUNIT_CASE(obmf_test_spi_setup),
	KUNIT_CASE(obmf_test_spi_xfer),
	KUNIT_CASE(obmf_test_spi_refused),
	KUNIT_CASE(obmf_test_spi_limits),
	KUNIT_CASE(obmf_test_spi_errors),
	KUNIT_CASE_SLOW(obmf_test_spi_timeout),
	KUNIT_CASE(obmf_test_spi_unbind),
	KUNIT_CASE_SLOW(obmf_test_spi_unbind_silent),
	KUNIT_CASE_SLOW(obmf_test_spi_unbind_busy),
	KUNIT_CASE_SLOW(obmf_test_spi_unbind_long_send),
	KUNIT_CASE_SLOW(obmf_test_spi_unbind_slow),
	KUNIT_CASE_SLOW(obmf_test_spi_unbind_slow_long),
	KUNIT_CASE_SLOW(obmf_test_spi_iface_unbind_slow),
	KUNIT_CASE_SLOW(obmf_test_spi_client_removed),
	KUNIT_CASE(obmf_test_spi_unplug),
	KUNIT_CASE(obmf_test_spi_gone),
	KUNIT_CASE(obmf_test_spi_suspend),
	KUNIT_CASE_SLOW(obmf_test_spi_suspend_silent),
	KUNIT_CASE_SLOW(obmf_test_spi_suspend_slow),
#if IS_ENABLED(CONFIG_SPI_OBMF_SPIDEV)
	KUNIT_CASE(obmf_test_spi_spidev),
#endif
	{}
};

/* test->priv: the log of the cases that count lines */
static int obmf_spi_test_init(struct kunit *test)
{
	struct test_log *log = kunit_kzalloc(test, sizeof(*log), GFP_KERNEL);

	if (!log)
		return -ENOMEM;
	test_log_init(test, log);
	return 0;
}

static struct kunit_suite obmf_spi_suite = {
	.name = "obmf-spi",
	.suite_init = obmf_test_fn_suite_init,
	.suite_exit = obmf_test_fn_suite_exit,
	.init = obmf_spi_test_init,
	.exit = test_log_exit,
	.test_cases = obmf_spi_cases,
};

kunit_test_suite(obmf_spi_suite);

#endif /* IS_BUILTIN(CONFIG_SPI_OBMF) */

/* The serial driver on the fake transport; only when built in */
#if IS_BUILTIN(CONFIG_OBMF_TTY)

/* OBMF-ICP 1.0.0, 5.15.2, Table 78 */
#define TTY_CFG_LEN 7
#define TTY_HZ 115200
#define TTY_RTS_CTS 0x20
#define TTY_LINE (CSIZE | CSTOPB | PARENB | PARODD | CMSPAR | CRTSCTS)

/* Channel @nr's line configuration, Table 78 */
static void tty_cfg(struct obmf_fake *f, int nr, u32 hz, u8 data, u8 stop,
		    u8 line)
{
	u8 *c = f->mem + fake_ch_off(f, nr) + FAKE_CH_HDR_LEN;

	put_unaligned_le32(hz, c);
	c[4] = data;
	c[5] = stop;
	c[6] = line;
}

/* Whether a driver is bound to channel @nr's function device */
static bool tty_bound(struct obmf_fake *f, int nr)
{
	struct obmf_fdev *fdev = chan(f, nr)->fdev;

	KUNIT_ASSERT_NOT_NULL(f->test, fdev);
	return fdev->adev.dev.driver;
}

/* A tty opened in the kernel, the way speakup opens one */
struct tty_k {
	struct tty_struct *tty;
	bool open;
};

static void tty_k_close(void *data)
{
	struct tty_k *k = data;

	if (!k->tty)
		return;
	tty_lock(k->tty);
	if (k->open)
		k->tty->ops->close(k->tty, NULL);
	tty_unlock(k->tty);
	tty_kclose(k->tty);
	k->tty = NULL;
}

/* Channel @nr's tty, installed but not opened: the port stays closed */
static struct tty_k *tty_k_get(struct obmf_fake *f, int nr)
{
	struct kunit *test = f->test;
	struct obmf_fdev *fdev = chan(f, nr)->fdev;
	struct device *dev;
	struct tty_k *k;
	dev_t devt;

	KUNIT_ASSERT_NOT_NULL(test, fdev);
	dev = device_find_any_child(&fdev->adev.dev);
	KUNIT_ASSERT_NOT_NULL(test, dev);
	devt = dev->devt;
	put_device(dev);
	k = kunit_kzalloc(test, sizeof(*k), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, k);
	k->tty = tty_kopen_exclusive(devt);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, k->tty);
	tty_unlock(k->tty);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, tty_k_close, k),
			0);
	return k;
}

static struct ktermios tty_k_termios(struct tty_k *k)
{
	struct ktermios t;

	down_read(&k->tty->termios_rwsem);
	t = k->tty->termios;
	up_read(&k->tty->termios_rwsem);
	return t;
}

/*
 * Table 78: a line speed of 0 gets no tty, as the driver divides by it;
 * data bits 9, stop bits 3 or parity 7 give a tty at 8N1, which reports
 * the speed; a configuration shorter than Table 78 gets no tty.
 * Expected: "line speed 0" for channel 1, "unsupported line ..., using
 * 8N1" for channels 3 to 5, "configuration data too short" for 6.
 */
static void obmf_test_tty_line(struct kunit *test)
{
	static const struct test_chan c[] = {
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "s1", 516, 0,
		  TTY_CFG_LEN },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "s2", 516, 0,
		  TTY_CFG_LEN },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "s3", 516, 0,
		  TTY_CFG_LEN },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "s4", 516, 0,
		  TTY_CFG_LEN },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "s5", 516, 0,
		  TTY_CFG_LEN },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "s6", 516, 0,
		  TTY_CFG_LEN - 1 },
	};
	static const struct {
		u32 hz;
		u8 data, stop, line;
		tcflag_t cflag;
	} cfg[] = {
		{ 0, 8, 1, 0, 0 },
		{ TTY_HZ, 7, 2, 2, CS7 | CSTOPB | PARENB },
		{ TTY_HZ, 9, 1, 0, CS8 },
		{ TTY_HZ, 8, 3, 0, CS8 },
		{ TTY_HZ, 8, 1, 7, CS8 },
	};
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct ktermios t;
	int i;

	fake_layout(f, c, ARRAY_SIZE(c));
	for (i = 0; i < ARRAY_SIZE(cfg); i++)
		tty_cfg(f, i + 1, cfg[i].hz, cfg[i].data, cfg[i].stop,
			cfg[i].line);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_EXPECT_FALSE(test, tty_bound(f, 1));
	for (i = 1; i < ARRAY_SIZE(cfg); i++) {
		KUNIT_ASSERT_TRUE_MSG(test, tty_bound(f, i + 1), "channel %d",
				      i + 1);
		t = tty_k_termios(tty_k_get(f, i + 1));
		KUNIT_EXPECT_EQ_MSG(test, t.c_cflag & TTY_LINE, cfg[i].cflag,
				    "channel %d", i + 1);
		KUNIT_EXPECT_EQ_MSG(test, tty_termios_baud_rate(&t), TTY_HZ,
				    "channel %d", i + 1);
	}
	KUNIT_EXPECT_FALSE(test, tty_bound(f, 6));
}

/*
 * The tty reports CRTSCTS for Table 78 flow control 2
 * (RTS/CTS) only, also with the 8N1 fallback (channel 5, parity 7), and
 * leaves the input flags as the tty core set them, so never forces IXON
 * or IXOFF. Expected: "unsupported line ..., using 8N1" for channel 5.
 */
static void obmf_test_tty_flow(struct kunit *test)
{
	static const struct test_chan c[] = {
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "none", 516, 0,
		  TTY_CFG_LEN },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "xon", 516, 0,
		  TTY_CFG_LEN },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "rts", 516, 0,
		  TTY_CFG_LEN },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "dsr", 516, 0,
		  TTY_CFG_LEN },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "rts-8n1", 516, 0,
		  TTY_CFG_LEN },
	};
	static const struct {
		u8 line;
		tcflag_t cflag;
	} cfg[] = {
		{ 0x00, CS8 },
		{ 0x10, CS8 },
		{ TTY_RTS_CTS, CS8 | CRTSCTS },
		{ 0x30, CS8 },
		{ TTY_RTS_CTS | 7, CS8 | CRTSCTS },
	};
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct ktermios t;
	int i;

	fake_layout(f, c, ARRAY_SIZE(c));
	for (i = 0; i < ARRAY_SIZE(cfg); i++)
		tty_cfg(f, i + 1, TTY_HZ, 8, 1, cfg[i].line);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	for (i = 0; i < ARRAY_SIZE(cfg); i++) {
		KUNIT_ASSERT_TRUE_MSG(test, tty_bound(f, i + 1), "channel %d",
				      i + 1);
		t = tty_k_termios(tty_k_get(f, i + 1));
		KUNIT_EXPECT_EQ_MSG(test, t.c_cflag & TTY_LINE, cfg[i].cflag,
				    "channel %d", i + 1);
		KUNIT_EXPECT_EQ_MSG(test, t.c_iflag, tty_std_termios.c_iflag,
				    "channel %d", i + 1);
	}
}

/* OBMF-ICP 1.0.0, 5.5.1, Table 22 */
#define TTY_EV_GENERATE_BREAK BIT(0)
#define TTY_EV_BREAK BIT(1)
#define TTY_EV_OVERRUN BIT(2)
#define TTY_EV_CARRIER_DOWN BIT(3)
/*
 * Characters in one write, so that fake_inject() takes it; not a divisor
 * of a flip buffer's size, so a full buffer has a few bytes left
 */
#define TTY_CHUNK 60
/* MIN_TTYB_SIZE: the least flip buffer memory a port may be limited to */
#define TTY_FLIP_MIN 256

/* Channel 1: serial at 115200 8N1 */
static const struct test_chan tty_chans[] = {
	{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "uart", 516, 0, TTY_CFG_LEN },
};

static struct obmf_fake *tty_setup(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);

	fake_layout(f, tty_chans, ARRAY_SIZE(tty_chans));
	tty_cfg(f, 1, TTY_HZ, 8, 1, 0);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_ASSERT_TRUE(test, tty_bound(f, 1));
	return f;
}

/*
 * Opens the port, without echo, so the line discipline sends nothing; it
 * is closed after a failed open too, as tty_open() does
 */
static void tty_k_open(struct kunit *test, struct tty_k *k)
{
	struct ktermios t;
	int ret;

	tty_lock(k->tty);
	k->open = true;
	ret = k->tty->ops->open(k->tty, NULL);
	if (!ret) {
		t = tty_k_termios(k);
		t.c_lflag &= ~ECHO;
		tty_set_termios(k->tty, &t);
	}
	tty_unlock(k->tty);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_TRUE(test, tty_port_initialized(k->tty->port));
}

/* The last close of the port, then an open */
static void tty_k_reopen(struct kunit *test, struct tty_k *k)
{
	tty_lock(k->tty);
	k->tty->ops->close(k->tty, NULL);
	k->open = false;
	tty_unlock(k->tty);
	tty_k_open(test, k);
}

static void tty_k_clocal(struct tty_k *k, bool on)
{
	struct ktermios t = tty_k_termios(k);

	if (on)
		t.c_cflag |= CLOCAL;
	else
		t.c_cflag &= ~CLOCAL;
	tty_set_termios(k->tty, &t);
}

static struct serial_icounter_struct tty_k_icount(struct kunit *test,
						  struct tty_k *k)
{
	struct serial_icounter_struct ic = {};

	KUNIT_EXPECT_EQ(test, k->tty->ops->get_icount(k->tty, &ic), 0);
	return ic;
}

/* The transmit counters the serial driver keeps beside the icount */
struct tty_cnt {
	unsigned long dropped;
	unsigned long stalls;
};

static struct tty_cnt tty_k_cnt(struct tty_k *k)
{
	struct tty_cnt c;

	obmf_tty_kunit_counts(k->tty, &c.dropped, &c.stalls);
	return c;
}

/*
 * A device write on channel 1 with events @ev and @n characters; returns
 * the answer, of which there is exactly one
 */
static struct fake_rec *tty_write(struct obmf_fake *f, u8 ev, size_t n)
{
	int answers = fake_count(f, FAKE_SEND, 1, 1);
	u8 w[3 + TTY_CHUNK];
	size_t i;

	w[0] = ev;
	put_unaligned_le16(n, w + 1);
	for (i = 0; i < n; i++)
		w[3 + i] = 'a' + i % 26;
	fake_inject(f, 1, 0, w, 3 + n);
	flush_workqueue(f->core->wq);
	KUNIT_ASSERT_EQ(f->test, fake_count(f, FAKE_SEND, 1, 1), answers + 1);
	return last_answer(f, 1);
}

/* Whether answer @r is Table 23's {@nack, @count} */
static bool tty_answer(struct fake_rec *r, u8 nack, u16 count)
{
	return r->msg[1] == (OBMF_HDR_RQRESP | OBMF_STATUS_SUCCESS) &&
	       r->len == OBMF_HDR_LEN + 3 && r->msg[4] == nack &&
	       get_unaligned_le16(r->msg + 5) == count;
}

/*
 * The tty core has no interface that holds a flip buffer full or shows
 * what it holds, so the helpers below and the cases that use them read
 * its internals: port->buf.head and .tail, and each buffer's next, read,
 * used, size and flags, the tail room as __tty_buffer_request_room()
 * counts it, and port->buf.mem_limit; they wait for port->buf.work and
 * tty->hangup_work with flush_work(). tty_buffer_set_limit() is called
 * after the buffer's first use, which its kernel-doc rules out; it only
 * sets the limit the next allocation checks.
 */
KUNIT_DEFINE_ACTION_WRAPPER(tty_buf_unlock, tty_buffer_unlock_exclusive,
			    struct tty_port *);

/*
 * The bytes the flip buffer holds, its work held off; the first @max go
 * to @c and @fl unless they are NULL
 */
static int tty_held(struct tty_port *port, u8 *c, u8 *fl, int max)
{
	struct tty_buffer *b;
	unsigned int i;
	int n = 0;

	for (b = port->buf.head; b; b = b->next) {
		for (i = b->read; i < b->used; i++, n++) {
			if (!c || n >= max)
				continue;
			c[n] = *char_buf_ptr(b, i);
			fl[n] = b->flags ? *flag_buf_ptr(b, i) : TTY_NORMAL;
		}
	}
	return n;
}

/* The bytes left in the flip buffer's last buffer, as the tty core counts */
static int tty_tail_room(struct tty_port *port)
{
	struct tty_buffer *b = port->buf.tail;

	return (b->flags ? 1 : 2) * b->size - b->used;
}

/*
 * Tables 22 and 23: with the flip buffer full (its work held off and
 * its memory limited), a device write is NACKed with count 0, counted in
 * buf_overrun and not acted on, again when sent again; so is one whose
 * characters fit but not with the flag characters of its events. Carrier
 * down alone needs no room and counts dcd, with no hangup under CLOCAL;
 * a refused write with carrier down hangs nothing up, without CLOCAL
 * either. Nothing refused reaches the flip buffer. Once the buffer
 * drains, the write is taken whole and its events counted once.
 */
static void obmf_test_tty_full(struct kunit *test)
{
	struct obmf_fake *f = tty_setup(test);
	struct tty_k *k = tty_k_get(f, 1);
	struct serial_icounter_struct ic;
	struct tty_port *port;
	struct fake_rec *r;
	int limit, left, ret, i;

	tty_k_open(test, k);
	port = k->tty->port;
	limit = port->buf.mem_limit;
	KUNIT_ASSERT_EQ(test, tty_buffer_set_limit(port, TTY_FLIP_MIN), 0);
	tty_buffer_lock_exclusive(port);
	ret = kunit_add_action_or_reset(test, tty_buf_unlock, port);
	KUNIT_ASSERT_EQ(test, ret, 0);
	for (i = 0; i < 32; i++) {
		r = tty_write(f, 0, TTY_CHUNK);
		if (r->msg[4])
			break;
		KUNIT_EXPECT_TRUE(test, tty_answer(r, 0, TTY_CHUNK));
	}
	KUNIT_ASSERT_LT(test, i, 32);
	KUNIT_EXPECT_GT(test, i, 0);
	KUNIT_EXPECT_TRUE(test, tty_answer(r, FAKE_SERIAL_NACK, 0));
	ic = tty_k_icount(test, k);
	KUNIT_EXPECT_EQ(test, ic.rx, i * TTY_CHUNK);
	KUNIT_EXPECT_EQ(test, ic.buf_overrun, 1);

	left = tty_tail_room(port);
	KUNIT_ASSERT_GE(test, left, 2);
	KUNIT_ASSERT_LT(test, left, TTY_CHUNK);

	r = tty_write(f, TTY_EV_BREAK | TTY_EV_OVERRUN, TTY_CHUNK);
	KUNIT_EXPECT_TRUE(test, tty_answer(r, FAKE_SERIAL_NACK, 0));
	r = tty_write(f, TTY_EV_BREAK | TTY_EV_OVERRUN, left - 1);
	KUNIT_EXPECT_TRUE(test, tty_answer(r, FAKE_SERIAL_NACK, 0));
	r = tty_write(f, TTY_EV_CARRIER_DOWN, 0);
	KUNIT_EXPECT_TRUE(test, tty_answer(r, 0, 0));
	ic = tty_k_icount(test, k);
	KUNIT_EXPECT_EQ(test, ic.rx, i * TTY_CHUNK);
	KUNIT_EXPECT_EQ(test, ic.buf_overrun, 3);
	KUNIT_EXPECT_EQ(test, ic.brk, 0);
	KUNIT_EXPECT_EQ(test, ic.overrun, 0);
	KUNIT_EXPECT_EQ(test, ic.dcd, 1);
	KUNIT_EXPECT_TRUE(test, tty_port_initialized(port));

	tty_k_clocal(k, false);
	r = tty_write(f, TTY_EV_CARRIER_DOWN, TTY_CHUNK);
	KUNIT_EXPECT_TRUE(test, tty_answer(r, FAKE_SERIAL_NACK, 0));
	flush_work(&k->tty->hangup_work);
	KUNIT_EXPECT_TRUE(test, tty_port_initialized(port));
	tty_k_clocal(k, true);
	ic = tty_k_icount(test, k);
	KUNIT_EXPECT_EQ(test, ic.buf_overrun, 4);
	KUNIT_EXPECT_EQ(test, ic.dcd, 1);
	KUNIT_EXPECT_EQ(test, tty_held(port, NULL, NULL, 0), i * TTY_CHUNK);

	kunit_release_action(test, tty_buf_unlock, port);
	flush_work(&port->buf.work);
	KUNIT_EXPECT_EQ(test, tty_buffer_set_limit(port, limit), 0);
	r = tty_write(f, TTY_EV_BREAK | TTY_EV_OVERRUN, TTY_CHUNK);
	KUNIT_EXPECT_TRUE(test, tty_answer(r, 0, TTY_CHUNK));
	ic = tty_k_icount(test, k);
	KUNIT_EXPECT_EQ(test, ic.rx, (i + 1) * TTY_CHUNK);
	KUNIT_EXPECT_EQ(test, ic.buf_overrun, 4);
	KUNIT_EXPECT_EQ(test, ic.brk, 1);
	KUNIT_EXPECT_EQ(test, ic.overrun, 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_DEFAULT_ANSWERS), 0);
}

/*
 * A device write before the channel table gets, once the table is
 * published, the NACK of nothing taken (Table 23); sent again, it reaches
 * the open port and is taken whole
 */
static void obmf_test_tty_early(struct kunit *test)
{
	static const u8 write[] = { 0x00, 0x04, 0x00, 'e', 'a', 'r', 'l' };
	struct obmf_fake *f =
		early_setup(test, tty_chans, ARRAY_SIZE(tty_chans));
	struct serial_icounter_struct ic;
	struct tty_k *k;
	struct fake_rec *r;

	tty_cfg(f, 1, TTY_HZ, 8, 1, 0);
	fake_inject(f, 1, 0, write, sizeof(write));
	KUNIT_ASSERT_EQ(test, early_bind(f), 0);
	KUNIT_ASSERT_TRUE(test, tty_bound(f, 1));
	flush_workqueue(f->core->wq);
	KUNIT_ASSERT_EQ(test, fake_count(f, FAKE_SEND, 1, 1), 1);
	KUNIT_EXPECT_TRUE(test,
			  tty_answer(last_answer(f, 1), FAKE_SERIAL_NACK, 0));
	KUNIT_EXPECT_EQ(test,
			ch_cnt(f->core->chans[1], OBMF_CH_DEFAULT_ANSWERS), 1);

	k = tty_k_get(f, 1);
	tty_k_open(test, k);
	r = tty_write(f, 0, 4);
	KUNIT_EXPECT_TRUE(test, tty_answer(r, 0, 4));
	ic = tty_k_icount(test, k);
	KUNIT_EXPECT_EQ(test, ic.rx, 4);
}

/*
 * With the port open and CLOCAL clear, carrier down is
 * acknowledged, counts dcd and hangs the tty up, which closes the port
 */
static void obmf_test_tty_hangup(struct kunit *test)
{
	struct obmf_fake *f = tty_setup(test);
	struct tty_k *k = tty_k_get(f, 1);
	struct serial_icounter_struct ic;
	struct fake_rec *r;

	tty_k_open(test, k);
	tty_k_clocal(k, false);
	r = tty_write(f, TTY_EV_CARRIER_DOWN, 0);
	KUNIT_EXPECT_TRUE(test, tty_answer(r, 0, 0));
	flush_work(&k->tty->hangup_work);
	KUNIT_EXPECT_TRUE(test, test_bit(TTY_HUPPED, &k->tty->flags));
	KUNIT_EXPECT_FALSE(test, tty_port_initialized(k->tty->port));
	ic = tty_k_icount(test, k);
	KUNIT_EXPECT_EQ(test, ic.dcd, 1);
	KUNIT_EXPECT_EQ(test, ic.rx, 0);
	/* As for a hung-up file, the close does nothing more */
	if (test_bit(TTY_HUPPED, &k->tty->flags))
		k->open = false;
}

/*
 * A transport error that stops the device hangs the open tty
 * up, which closes the port, and the port refuses the next open with
 * -EIO
 */
static void obmf_test_tty_failed(struct kunit *test)
{
	struct obmf_fake *f = tty_setup(test);
	struct tty_k *k = tty_k_get(f, 1);
	int ret;

	tty_k_open(test, k);
	obmf_core_fatal(f->core, -EPROTO);
	flush_work(&f->core->fail_work);
	flush_work(&k->tty->hangup_work);
	KUNIT_EXPECT_TRUE(test, test_bit(TTY_HUPPED, &k->tty->flags));
	KUNIT_EXPECT_FALSE(test, tty_port_initialized(k->tty->port));
	/* As for a hung-up file, the close does nothing more */
	if (test_bit(TTY_HUPPED, &k->tty->flags))
		k->open = false;

	/* The tty core closes a port whose open failed */
	tty_lock(k->tty);
	k->open = true;
	ret = k->tty->ops->open(k->tty, NULL);
	tty_unlock(k->tty);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_FALSE(test, tty_port_initialized(k->tty->port));
}

/*
 * Device writes sent while the first waits for the driver take
 * the reserve and the queue; the next is refused with the default answer,
 * a NACK of count 0, counted in rx_dropped and reported, and every write
 * is answered once. Expected: "channel 1: device request queue full,
 * request refused".
 */
static void obmf_test_tty_queue_full(struct kunit *test)
{
	static const u8 w[] = { 0, 1, 0, 'a' };
	int n = OBMF_DREQ_RESERVE + OBMF_DREQ_QUEUE_MAX + 1, i, nacks = 0;
	struct obmf_fake *f = tty_setup(test);
	struct obmf_channel *ch = chan(f, 1);
	struct test_log *log = test_log_start(test, f->core->dev);
	struct tty_k *k = tty_k_get(f, 1);

	tty_k_open(test, k);

	/* Expectations only while the lock is held */
	mutex_lock(&ch->dispatch_lock);
	for (i = 0; i < n; i++)
		fake_inject(f, 1, 0, w, sizeof(w));
	KUNIT_EXPECT_EQ(test, dreq_out(ch), n - 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_DROPPED), 1);
	mutex_unlock(&ch->dispatch_lock);
	flush_workqueue(f->core->wq);

	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 1, 1), n);
	i = -1;
	while ((i = fake_find(f, i + 1, FAKE_SEND, 1, 1)) >= 0)
		nacks += tty_answer(&f->log[i], FAKE_SERIAL_NACK, 0);
	KUNIT_EXPECT_EQ(test, nacks, 1);
	KUNIT_EXPECT_EQ(test, tty_k_icount(test, k).rx, n - 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_DROPPED), 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_QUEUE_FULL), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DREQ_MAX_DEPTH), n - 1);
	KUNIT_EXPECT_EQ(test, dreq_out(ch), 0);
	n = test_log_lines(test, log, "queue full, request refused");
	KUNIT_EXPECT_EQ(test, n, 1);
}

/*
 * Table 23: while the port is closed, a device write with
 * characters is NACKed with count 0 and not acted on, and not counted in
 * buf_overrun; one with events only is acknowledged and its events
 * counted, with no flag characters. Once the port is open, the write sent
 * again is taken, and its characters and flag characters reach the flip
 * buffer once. The buffer is held while the port is closed and found
 * empty, as the line discipline opened with the tty would take anything
 * pushed then; it is let go across the open, as the tty core takes the
 * tty lock before the buffer's.
 */
static void obmf_test_tty_closed(struct kunit *test)
{
	static const u8 ev = TTY_EV_BREAK | TTY_EV_OVERRUN |
			     TTY_EV_CARRIER_DOWN;
	static const u8 c_want[] = { 0, 0, 'a', 'b', 'c' };
	static const u8 fl_want[] = { TTY_BREAK, TTY_OVERRUN, TTY_NORMAL,
				      TTY_NORMAL, TTY_NORMAL };
	struct obmf_fake *f = tty_setup(test);
	struct tty_k *k = tty_k_get(f, 1);
	struct serial_icounter_struct ic;
	u8 c[8], fl[8];
	struct fake_rec *r;
	int ret, n;

	KUNIT_ASSERT_FALSE(test, tty_port_initialized(k->tty->port));
	tty_buffer_lock_exclusive(k->tty->port);
	ret = kunit_add_action_or_reset(test, tty_buf_unlock, k->tty->port);
	KUNIT_ASSERT_EQ(test, ret, 0);
	r = tty_write(f, ev, 3);
	KUNIT_EXPECT_TRUE(test, tty_answer(r, FAKE_SERIAL_NACK, 0));
	ic = tty_k_icount(test, k);
	KUNIT_EXPECT_EQ(test, ic.rx, 0);
	KUNIT_EXPECT_EQ(test, ic.brk, 0);
	KUNIT_EXPECT_EQ(test, ic.overrun, 0);
	KUNIT_EXPECT_EQ(test, ic.dcd, 0);
	KUNIT_EXPECT_EQ(test, ic.buf_overrun, 0);
	r = tty_write(f, ev, 0);
	KUNIT_EXPECT_TRUE(test, tty_answer(r, 0, 0));
	ic = tty_k_icount(test, k);
	KUNIT_EXPECT_EQ(test, ic.brk, 1);
	KUNIT_EXPECT_EQ(test, ic.overrun, 1);
	KUNIT_EXPECT_EQ(test, ic.dcd, 1);
	KUNIT_EXPECT_EQ(test, ic.buf_overrun, 0);
	KUNIT_EXPECT_EQ(test, tty_held(k->tty->port, NULL, NULL, 0), 0);
	kunit_release_action(test, tty_buf_unlock, k->tty->port);

	tty_k_open(test, k);
	tty_buffer_lock_exclusive(k->tty->port);
	ret = kunit_add_action_or_reset(test, tty_buf_unlock, k->tty->port);
	KUNIT_ASSERT_EQ(test, ret, 0);
	r = tty_write(f, ev, 3);
	KUNIT_EXPECT_TRUE(test, tty_answer(r, 0, 3));
	ic = tty_k_icount(test, k);
	KUNIT_EXPECT_EQ(test, ic.rx, 3);
	KUNIT_EXPECT_EQ(test, ic.brk, 2);
	KUNIT_EXPECT_EQ(test, ic.overrun, 2);
	KUNIT_EXPECT_EQ(test, ic.dcd, 2);
	KUNIT_EXPECT_EQ(test, ic.buf_overrun, 0);
	KUNIT_EXPECT_TRUE(test, tty_port_initialized(k->tty->port));
	n = tty_held(k->tty->port, c, fl, sizeof(c));
	KUNIT_ASSERT_EQ(test, n, sizeof(c_want));
	KUNIT_EXPECT_MEMEQ(test, c, c_want, n);
	KUNIT_EXPECT_MEMEQ(test, fl, fl_want, n);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_DEFAULT_ANSWERS), 0);
	kunit_release_action(test, tty_buf_unlock, k->tty->port);
}

/* The serial driver's tries of a NACKed Generate Break and their spacing */
#define TTY_BREAK_TRIES 20
#define TTY_BREAK_DELAY_MS 10

/*
 * Tables 22 and 23: a Generate Break the device NACKs is sent again; after two
 * NACKs it is acknowledged and the break succeeds, each of the three
 * requests a Generate Break with count 0, and one NACKed every
 * time fails with -EIO after the last try. Ending the break sends
 * nothing: the device sets its length.
 */
static void obmf_test_tty_break(struct kunit *test)
{
	struct obmf_fake *f = tty_setup(test);
	struct tty_k *k = tty_k_get(f, 1);
	struct fake_step s = {
		.how = FAKE_INLINE,
		.channel = -1,
		.plen = 3,
		.payload = { FAKE_SERIAL_NACK },
	};
	struct fake_rec *r;
	unsigned int sends;
	int i, n = 0;
	const u8 *p;
	ktime_t t;

	tty_k_open(test, k);
	fake_push(f, &s);
	fake_push(f, &s);
	s.payload[0] = 0;
	fake_push(f, &s);
	sends = READ_ONCE(f->sends);
	i = fake_nlog(f) - 1;
	t = ktime_get();
	KUNIT_EXPECT_EQ(test, k->tty->ops->break_ctl(k->tty, -1), 0);
	KUNIT_EXPECT_GE(test, ktime_ms_delta(ktime_get(), t),
			2 * TTY_BREAK_DELAY_MS);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends + 3);
	while ((i = fake_find(f, i + 1, FAKE_SEND, 1, 0)) >= 0) {
		r = &f->log[i];
		p = r->msg + OBMF_HDR_LEN;
		KUNIT_EXPECT_EQ_MSG(test, r->len, (size_t)OBMF_HDR_LEN + 3,
				    "request %d", n);
		KUNIT_EXPECT_EQ_MSG(test, p[0], TTY_EV_GENERATE_BREAK,
				    "request %d", n);
		KUNIT_EXPECT_EQ_MSG(test, get_unaligned_le16(p + 1), 0,
				    "request %d", n);
		n++;
	}
	KUNIT_EXPECT_EQ(test, n, 3);
	KUNIT_EXPECT_EQ(test, k->tty->ops->break_ctl(k->tty, 0), 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends + 3);

	s.payload[0] = FAKE_SERIAL_NACK;
	scoped_guard(spinlock_irqsave, &f->lock)
		f->dflt = s;
	sends = READ_ONCE(f->sends);
	KUNIT_EXPECT_EQ(test, k->tty->ops->break_ctl(k->tty, -1), -EIO);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends + TTY_BREAK_TRIES);
}

/*
 * A break the device answers with a timeout status, Table 4 0x02 or the
 * line timeout 0x40, fails -ETIMEDOUT, as one the transport times out
 * does, and is not sent again. TCSBRK returns what break_ctl() returns
 * (send_break() in drivers/tty/tty_io.c).
 */
static void obmf_test_tty_break_timeout(struct kunit *test)
{
	static const u8 status[] = { OBMF_STATUS_TIMEOUT,
				     OBMF_STATUS_SERIAL_LINE_TIMEOUT };
	struct obmf_fake *f = tty_setup(test);
	struct tty_k *k = tty_k_get(f, 1);
	struct fake_step s = { .how = FAKE_INLINE, .channel = -1 };
	unsigned int sends;
	int i;

	tty_k_open(test, k);
	for (i = 0; i < ARRAY_SIZE(status); i++) {
		s.status = status[i];
		fake_push(f, &s);
		sends = READ_ONCE(f->sends);
		KUNIT_EXPECT_EQ_MSG(test, k->tty->ops->break_ctl(k->tty, -1),
				    -ETIMEDOUT, "status %#x", status[i]);
		KUNIT_EXPECT_EQ_MSG(test, READ_ONCE(f->sends), sends + 1,
				    "status %#x", status[i]);
	}
	fake_push(f, &(struct fake_step){ .send_ret = -ETIMEDOUT });
	KUNIT_EXPECT_EQ(test, k->tty->ops->break_ctl(k->tty, -1), -ETIMEDOUT);
}

/*
 * A break that finds the device gone fails -ENODEV, one the unplug ends
 * -ESHUTDOWN; neither is sent again
 */
static void obmf_test_tty_break_gone(struct kunit *test)
{
	static const int gone[] = { -ENODEV, -ESHUTDOWN };
	struct obmf_fake *f = tty_setup(test);
	struct tty_k *k = tty_k_get(f, 1);
	struct fake_step s = {};
	unsigned int sends;
	int i;

	tty_k_open(test, k);
	for (i = 0; i < ARRAY_SIZE(gone); i++) {
		s.send_ret = gone[i];
		fake_push(f, &s);
		sends = READ_ONCE(f->sends);
		KUNIT_EXPECT_EQ_MSG(test, k->tty->ops->break_ctl(k->tty, -1),
				    gone[i], "errno %d", gone[i]);
		KUNIT_EXPECT_EQ_MSG(test, READ_ONCE(f->sends), sends + 1,
				    "errno %d", gone[i]);
	}
}

#define TTY_SLOW_HZ 300
/*
 * Characters at TTY_SLOW_HZ whose time on the wire, twice over, fits the
 * core's longest wait less the default timeout, ten bits a character
 */
#define TTY_SLOW_CHARS                                                   \
	(TTY_SLOW_HZ * (OBMF_MAX_TIMEOUT_MS - OBMF_DEFAULT_TIMEOUT_MS) / \
	 (2 * 10 * MSEC_PER_SEC))
#define TTY_SLOW_LEN 200

/*
 * On a slow line, a request carries no more characters than
 * its wait for the answer has time for within the core's limit, fewer
 * than the channel's request size allows; the rest follows in the next
 */
static void obmf_test_tty_slow(struct kunit *test)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct fake_step s = {
		.how = FAKE_INLINE,
		.channel = -1,
		.plen = 3,
	};
	u8 buf[TTY_SLOW_LEN];
	struct fake_rec *r;
	int i, n = 0, t, total = 0;
	struct tty_k *k;
	ssize_t ret;
	u16 c;

	fake_layout(f, tty_chans, ARRAY_SIZE(tty_chans));
	tty_cfg(f, 1, TTY_SLOW_HZ, 8, 1, 0);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_ASSERT_TRUE(test, tty_bound(f, 1));
	k = tty_k_get(f, 1);
	tty_k_open(test, k);
	scoped_guard(spinlock_irqsave, &f->lock)
		f->dflt = s;
	i = fake_nlog(f) - 1;
	memset(buf, 'x', sizeof(buf));
	ret = k->tty->ops->write(k->tty, buf, sizeof(buf));
	KUNIT_ASSERT_EQ(test, ret, TTY_SLOW_LEN);
	for (t = 0; t < 50 && tty_k_icount(test, k).tx < TTY_SLOW_LEN; t++)
		msleep(20);
	KUNIT_EXPECT_EQ(test, tty_k_icount(test, k).tx, TTY_SLOW_LEN);
	while ((i = fake_find(f, i + 1, FAKE_SEND, 1, 0)) >= 0) {
		r = &f->log[i];
		c = get_unaligned_le16(r->msg + OBMF_HDR_LEN + 1);
		KUNIT_EXPECT_LE_MSG(test, c, TTY_SLOW_CHARS, "request %d", n);
		total += c;
		n++;
	}
	KUNIT_EXPECT_EQ(test, total, TTY_SLOW_LEN);
	KUNIT_EXPECT_EQ(test, n, DIV_ROUND_UP(TTY_SLOW_LEN, TTY_SLOW_CHARS));
}

/*
 * The nodes each function device below @parent had when it was added;
 * the uevent's OF_* values come from @of_node
 */
static struct {
	struct device *parent;
	struct fwnode_handle *node[3];
	struct device_node *of_node[3];
} tty_node_added;

static int tty_node_notify(struct notifier_block *nb, unsigned long action,
			   void *data)
{
	struct device *dev = data;
	struct obmf_fdev *fdev;

	if (action != BUS_NOTIFY_ADD_DEVICE ||
	    dev->parent != tty_node_added.parent)
		return NOTIFY_DONE;
	fdev = to_obmf_fdev(to_auxiliary_dev(dev));
	if (fdev->info->number < ARRAY_SIZE(tty_node_added.node)) {
		tty_node_added.node[fdev->info->number] = dev_fwnode(dev);
		tty_node_added.of_node[fdev->info->number] = dev_of_node(dev);
	}
	return NOTIFY_DONE;
}

static struct notifier_block tty_node_nb = {
	.notifier_call = tty_node_notify,
};

static void tty_node_unwatch(void *bus)
{
	bus_unregister_notifier(bus, &tty_node_nb);
}

/*
 * A serial channel of either role takes its node as an I2C channel does.
 * The node is its function device's when the bus adds that device, the
 * step whose uevent udev sees. The tty below it has no node, and its
 * parent is the function device, which udev rules import the node from.
 */
static void obmf_test_tty_node(struct kunit *test)
{
	static const struct test_chan c[] = {
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "p", 516, 0,
		  TTY_CFG_LEN },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_SYMMETRIC, "s", 516, 0,
		  TTY_CFG_LEN },
	};
	static const char *const paths[] = {
		"/obmf-test-tty/serial@1",
		"/obmf-test-tty/serial@2",
	};
	struct obmf_fake *any = tty_setup(test);
	const struct bus_type *bus;
	struct fwnode_handle *node;
	struct device_node *np;
	struct obmf_fdev *fdev;
	struct obmf_fake *f;
	struct device *tty;
	int i, nr;

	/* auxiliary_bus_type is static: take it from a bound function device */
	bus = chan(any, 1)->fdev->adev.dev.bus;
	KUNIT_ASSERT_EQ(test, of_overlay_apply_kunit(test, obmf_test_nodes), 0);
	f = fake_create(test, FAKE_MAX_MSG, 0);
	device_set_node(f->tp.dev,
			of_fwnode_handle(of_test_node(test, "/obmf-test-tty")));
	memset(&tty_node_added, 0, sizeof(tty_node_added));
	tty_node_added.parent = f->tp.dev;
	KUNIT_ASSERT_EQ(test, bus_register_notifier(bus, &tty_node_nb), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, tty_node_unwatch,
						  (void *)bus),
			0);
	fake_layout(f, c, ARRAY_SIZE(c));
	for (i = 0; i < ARRAY_SIZE(c); i++)
		tty_cfg(f, i + 1, TTY_HZ, 8, 1, 0);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);

	for (i = 0; i < ARRAY_SIZE(c); i++) {
		nr = i + 1;
		np = of_test_node(test, paths[i]);
		node = of_fwnode_handle(np);
		KUNIT_EXPECT_PTR_EQ_MSG(test, tty_node_added.node[nr], node,
					"channel %d", nr);
		KUNIT_EXPECT_PTR_EQ_MSG(test, tty_node_added.of_node[nr], np,
					"channel %d", nr);
		KUNIT_ASSERT_TRUE_MSG(test, tty_bound(f, nr), "channel %d", nr);
		fdev = chan(f, nr)->fdev;
		KUNIT_EXPECT_PTR_EQ_MSG(test, dev_fwnode(&fdev->adev.dev), node,
					"channel %d", nr);
		tty = device_find_any_child(&fdev->adev.dev);
		KUNIT_ASSERT_NOT_NULL_MSG(test, tty, "channel %d", nr);
		KUNIT_EXPECT_NE_MSG(test, MAJOR(tty->devt), 0, "channel %d",
				    nr);
		KUNIT_EXPECT_NULL_MSG(test, dev_fwnode(tty), "channel %d", nr);
		KUNIT_EXPECT_NULL_MSG(test, dev_of_node(tty), "channel %d", nr);
		KUNIT_EXPECT_PTR_EQ_MSG(test, tty->parent, &fdev->adev.dev,
					"channel %d", nr);
		put_device(tty);
	}
}

/*
 * Characters in one request on tty_tx_chans' channel: its request limit
 * of 23 less the serial head of 3 (5.5, Tables 22 and 23) and, in the
 * 1.0.0 layout, the 4-byte message header its limits count
 */
#if IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0)
#define TTY_TX_MAX 16
#else
#define TTY_TX_MAX 20
#endif
#define TTY_TX_LEN 40
/* The serial driver's transmit FIFO */
#define TTY_FIFO 4096

/*
 * Channel 1: serial at 115200 8N1, a request limit of 23 in both layouts:
 * TTY_TX_MAX characters a request, 16 in the 1.0.0 layout, 20 in Errata 1
 */
static const struct test_chan tty_tx_chans[] = {
	{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "uart", 23, 0, TTY_CFG_LEN },
};

/* The channels at most after the serial one, of a type no driver takes */
#define TTY_EXTRA 5

/* Channel 1 of tty_tx_chans, its tty open, then @extra IPMI channels */
static struct tty_k *tty_tx_setup_n(struct kunit *test, struct obmf_fake **fp,
				    int extra)
{
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct test_chan c[1 + TTY_EXTRA] = { tty_tx_chans[0] };
	struct tty_k *k;
	int i;

	KUNIT_ASSERT_LE(test, extra, TTY_EXTRA);
	for (i = 1; i <= extra; i++)
		c[i] = (struct test_chan){ OBMF_TYPE_IPMI, OBMF_ROLE_PRODUCER,
					   "ipmi", 516 };
	fake_layout(f, c, 1 + extra);
	tty_cfg(f, 1, TTY_HZ, 8, 1, 0);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_ASSERT_TRUE(test, tty_bound(f, 1));
	k = tty_k_get(f, 1);
	tty_k_open(test, k);
	*fp = f;
	return k;
}

static struct tty_k *tty_tx_setup(struct kunit *test, struct obmf_fake **fp)
{
	return tty_tx_setup_n(test, fp, 0);
}

/* Waits up to @ms for @tx characters sent in all and none left */
static void tty_tx_wait_ms(struct kunit *test, struct tty_k *k, u32 tx,
			   unsigned int ms)
{
	unsigned int t;

	for (t = 0; t < ms / 20; t++) {
		if (tty_k_icount(test, k).tx == tx &&
		    !k->tty->ops->chars_in_buffer(k->tty))
			break;
		msleep(20);
	}
	KUNIT_EXPECT_EQ(test, tty_k_icount(test, k).tx, tx);
	KUNIT_EXPECT_EQ(test, k->tty->ops->chars_in_buffer(k->tty), 0);
}

static void tty_tx_wait(struct kunit *test, struct tty_k *k, u32 tx)
{
	tty_tx_wait_ms(test, k, tx, 1000);
}

/* Request @r carries Operation/Event 0 and the @n characters at @src */
static void tty_tx_check(struct kunit *test, struct fake_rec *r, const u8 *src,
			 u16 n, int nr)
{
	const u8 *p = r->msg + OBMF_HDR_LEN;

	KUNIT_ASSERT_EQ_MSG(test, r->len, (size_t)OBMF_HDR_LEN + 3 + n,
			    "request %d", nr);
	KUNIT_EXPECT_EQ_MSG(test, p[0], 0, "request %d", nr);
	KUNIT_EXPECT_EQ_MSG(test, get_unaligned_le16(p + 1), n, "request %d",
			    nr);
	KUNIT_EXPECT_MEMEQ_MSG(test, p + 3, src, n, "request %d", nr);
}

/*
 * Written characters go out in order, TTY_TX_MAX a request,
 * each request with Operation/Event 0 and its Character Count. One NACKed
 * with count 0 is sent again, and one partly accepted again from the
 * first character not accepted. Characters answered busy or with the
 * request timeout status are sent again. Those whose request fails with
 * another error status are sent once and dropped, counted as dropped and
 * not in tx, and the next write goes out; so are those whose answer
 * accepts more than was sent, a protocol error. Expected: "dropped 4
 * bytes: -EIO" and "dropped 4 bytes: -EPROTO".
 */
static void obmf_test_tty_tx(struct kunit *test)
{
	struct tty_tx_req {
		u16 off, n;
	};
	/*
	 * Two NACKs, then accepted; 5 accepted, then the rest, in 16 a
	 * request in the 1.0.0 layout and 20 in Errata 1
	 */
	static const struct tty_tx_req want_100[] = {
		{ 0, 16 },  { 0, 16 },	{ 0, 16 },
		{ 16, 16 }, { 21, 16 }, { 37, 3 },
	};
	static const struct tty_tx_req want_e1[] = {
		{ 0, 20 }, { 0, 20 }, { 0, 20 }, { 20, 20 }, { 25, 15 },
	};
	const bool v100 = IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0);
	const struct tty_tx_req *want = v100 ? want_100 : want_e1;
	const int nwant = v100 ? ARRAY_SIZE(want_100) : ARRAY_SIZE(want_e1);
	struct fake_step ack = {
		.how = FAKE_INLINE,
		.channel = -1,
		.plen = 3,
	};
	struct fake_step s = ack;
	u8 buf[TTY_TX_LEN];
	unsigned int sends;
	struct obmf_fake *f;
	struct tty_k *k;
	int i, n = 0;
	long errs;

	k = tty_tx_setup(test, &f);
	for (i = 0; i < sizeof(buf); i++)
		buf[i] = 'a' + i % 26;
	scoped_guard(spinlock_irqsave, &f->lock)
		f->dflt = ack;
	s.payload[0] = FAKE_SERIAL_NACK;
	fake_push(f, &s);
	fake_push(f, &s);
	fake_push(f, &ack);
	s.payload[1] = 5;
	fake_push(f, &s);
	i = fake_nlog(f) - 1;
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, TTY_TX_LEN),
			TTY_TX_LEN);
	tty_tx_wait(test, k, TTY_TX_LEN);
	while ((i = fake_find(f, i + 1, FAKE_SEND, 1, 0)) >= 0 && n < nwant) {
		tty_tx_check(test, &f->log[i], buf + want[n].off, want[n].n, n);
		n++;
	}
	KUNIT_EXPECT_EQ(test, n, nwant);
	KUNIT_EXPECT_LT(test, i, 0);

	s = ack;
	s.plen = 0;
	s.status = OBMF_STATUS_BUSY;
	fake_push(f, &s);
	s.status = OBMF_STATUS_TIMEOUT;
	fake_push(f, &s);
	sends = READ_ONCE(f->sends);
	i = fake_nlog(f) - 1;
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	tty_tx_wait(test, k, TTY_TX_LEN + 4);
	msleep(50);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends + 3);
	n = 0;
	while ((i = fake_find(f, i + 1, FAKE_SEND, 1, 0)) >= 0)
		tty_tx_check(test, &f->log[i], buf, 4, n++);
	KUNIT_EXPECT_EQ(test, n, 3);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, 0);

	s.status = OBMF_STATUS_INVALID;
	fake_push(f, &s);
	sends = READ_ONCE(f->sends);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	tty_tx_wait(test, k, TTY_TX_LEN + 4);
	msleep(50);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends + 1);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, 4);

	s = ack;
	s.payload[1] = 5;
	fake_push(f, &s);
	errs = ch_cnt(chan(f, 1), OBMF_CH_PROTOCOL_ERRORS);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	tty_tx_wait(test, k, TTY_TX_LEN + 4);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_PROTOCOL_ERRORS),
			errs + 1);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, 8);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	tty_tx_wait(test, k, TTY_TX_LEN + 8);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, 8);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).stalls, 0);
}

/*
 * Tables 22 and 23, longer messages: an answer with a byte after its
 * fields completes the write, and a device write with two bytes after its
 * Character Count delivers that count; neither is an error
 */
static void obmf_test_tty_longer(struct kunit *test)
{
	static const u8 w[] = { 0, 2, 0, 'o', 'k', 'x', 'y' };
	static const u8 tx[] = { 'a', 'b', 'c', 'd' };
	struct fake_step ack = {
		.how = FAKE_INLINE,
		.channel = -1,
		.plen = 4,
		.payload = { 0, 0, 0, 0xee },
	};
	struct obmf_fake *f;
	struct fake_rec *r;
	struct tty_k *k;
	int answers, ret;
	u8 c[4], fl[4];

	k = tty_tx_setup(test, &f);
	scoped_guard(spinlock_irqsave, &f->lock)
		f->dflt = ack;
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, tx, 4), 4);
	tty_tx_wait(test, k, 4);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_PROTOCOL_ERRORS), 0);

	tty_buffer_lock_exclusive(k->tty->port);
	ret = kunit_add_action_or_reset(test, tty_buf_unlock, k->tty->port);
	KUNIT_ASSERT_EQ(test, ret, 0);
	answers = fake_count(f, FAKE_SEND, 1, 1);
	fake_inject(f, 1, 0, w, sizeof(w));
	flush_workqueue(f->core->wq);
	KUNIT_ASSERT_EQ(test, fake_count(f, FAKE_SEND, 1, 1), answers + 1);
	r = last_answer(f, 1);
	KUNIT_EXPECT_TRUE(test, tty_answer(r, 0, 2));
	KUNIT_EXPECT_EQ(test, tty_k_icount(test, k).rx, 2);
	KUNIT_ASSERT_EQ(test, tty_held(k->tty->port, c, fl, sizeof(c)), 2);
	KUNIT_EXPECT_MEMEQ(test, c, "ok", 2);
	kunit_release_action(test, tty_buf_unlock, k->tty->port);
}

/*
 * While a request is in flight its characters still count in
 * chars_in_buffer, and write_room is the rest of the FIFO. flush_buffer
 * then drops the characters not yet sent; those in flight count in tx
 * once the device accepts them. Characters written after the flush and
 * before that answer go out after it; nothing else is sent. A flush
 * counts nothing as dropped.
 */
static void obmf_test_tty_tx_flush(struct kunit *test)
{
	struct fake_step s = {
		.how = FAKE_WORK,
		.delay_ms = 200,
		.channel = -1,
		.plen = 3,
	};
	static const u8 late[] = "late";
	u8 buf[TTY_TX_LEN];
	unsigned int sends;
	struct obmf_fake *f;
	struct tty_k *k;
	int i;

	k = tty_tx_setup(test, &f);
	memset(buf, 'x', sizeof(buf));
	fake_push(f, &s);
	s.how = FAKE_INLINE;
	scoped_guard(spinlock_irqsave, &f->lock)
		f->dflt = s;
	sends = READ_ONCE(f->sends);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, TTY_TX_LEN),
			TTY_TX_LEN);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	KUNIT_EXPECT_EQ(test, k->tty->ops->chars_in_buffer(k->tty), TTY_TX_LEN);
	KUNIT_EXPECT_EQ(test, k->tty->ops->write_room(k->tty),
			TTY_FIFO - TTY_TX_LEN);
	k->tty->ops->flush_buffer(k->tty);
	i = fake_nlog(f) - 1;
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, late, 4), 4);
	tty_tx_wait(test, k, TTY_TX_MAX + 4);
	msleep(50);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends + 2);
	i = fake_find(f, i + 1, FAKE_SEND, 1, 0);
	KUNIT_ASSERT_GE(test, i, 0);
	tty_tx_check(test, &f->log[i], late, 4, 1);
	KUNIT_EXPECT_EQ(test, k->tty->ops->write_room(k->tty), TTY_FIFO);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, 0);
}

/*
 * Two flushes while one request is in flight, each followed
 * by a write: after the answer only the write after the second flush
 * goes out, and nothing counts as dropped.
 */
static void obmf_test_tty_tx_flush_twice(struct kunit *test)
{
	static const u8 a[] = "abcd", b[] = "ef", c[] = "gh";
	struct fake_step s = {
		.how = FAKE_WORK,
		.delay_ms = 200,
		.channel = -1,
		.plen = 3,
	};
	unsigned int sends;
	struct obmf_fake *f;
	struct tty_k *k;
	int i;

	k = tty_tx_setup(test, &f);
	fake_push(f, &s);
	s.how = FAKE_INLINE;
	scoped_guard(spinlock_irqsave, &f->lock)
		f->dflt = s;
	sends = READ_ONCE(f->sends);
	i = fake_nlog(f) - 1;
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, a, 4), 4);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	k->tty->ops->flush_buffer(k->tty);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, b, 2), 2);
	k->tty->ops->flush_buffer(k->tty);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, c, 2), 2);
	tty_tx_wait(test, k, 6);
	i = fake_find(f, i + 1, FAKE_SEND, 1, 0);
	KUNIT_ASSERT_GE(test, i, 0);
	tty_tx_check(test, &f->log[i], a, 4, 0);
	i = fake_find(f, i + 1, FAKE_SEND, 1, 0);
	KUNIT_ASSERT_GE(test, i, 0);
	tty_tx_check(test, &f->log[i], c, 2, 1);
	KUNIT_EXPECT_LT(test, fake_find(f, i + 1, FAKE_SEND, 1, 0), 0);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, 0);
}

/*
 * A flush while a request is in flight that the device then
 * accepts in part, 2 of 4, and a write after the flush: the 2 count in
 * tx, the other 2 go, not counted as dropped, and the write goes out
 * alone.
 */
static void obmf_test_tty_tx_flush_partial(struct kunit *test)
{
	static const u8 a[] = "abcd", c[] = "xy";
	struct fake_step s = {
		.how = FAKE_WORK,
		.delay_ms = 200,
		.channel = -1,
		.plen = 3,
		.payload = { FAKE_SERIAL_NACK, 2 },
	};
	unsigned int sends;
	struct obmf_fake *f;
	struct tty_k *k;
	int i;

	k = tty_tx_setup(test, &f);
	fake_push(f, &s);
	s = (struct fake_step){ .how = FAKE_INLINE, .channel = -1, .plen = 3 };
	scoped_guard(spinlock_irqsave, &f->lock)
		f->dflt = s;
	sends = READ_ONCE(f->sends);
	i = fake_nlog(f) - 1;
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, a, 4), 4);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	k->tty->ops->flush_buffer(k->tty);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, c, 2), 2);
	tty_tx_wait(test, k, 4);
	i = fake_find(f, i + 1, FAKE_SEND, 1, 0);
	KUNIT_ASSERT_GE(test, i, 0);
	tty_tx_check(test, &f->log[i], a, 4, 0);
	i = fake_find(f, i + 1, FAKE_SEND, 1, 0);
	KUNIT_ASSERT_GE(test, i, 0);
	tty_tx_check(test, &f->log[i], c, 2, 1);
	KUNIT_EXPECT_LT(test, fake_find(f, i + 1, FAKE_SEND, 1, 0), 0);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, 0);
}

/* The serial driver's delay between tries of a refused request */
#define TTY_RETRY_MS 10
/* NACKs after which the serial driver dropped the characters before */
#define TTY_OLD_TRIES 20
/* How long the refusing devices below refuse */
#define TTY_REFUSE_MS 1000
/* Twice the time on the wire of 4 characters at TTY_HZ */
#define TTY_WIRE4_MS (2 * DIV_ROUND_UP(4 * 10 * MSEC_PER_SEC, TTY_HZ))

static void tty_dflt(struct obmf_fake *f, const struct fake_step *s)
{
	guard(spinlock_irqsave)
		(&f->lock);
	f->dflt = *s;
}

static const struct fake_step tty_ack = {
	.how = FAKE_INLINE,
	.channel = -1,
	.plen = 3,
};

static const struct fake_step tty_nack = {
	.how = FAKE_INLINE,
	.channel = -1,
	.plen = 3,
	.payload = { FAKE_SERIAL_NACK },
};

/* How long the serial driver keeps a refused head before it warns */
#define TTY_STALL_MS 5000

static int obmf_tty_test_init(struct kunit *test)
{
	struct test_log *log;

	log = kunit_kzalloc(test, sizeof(*log), GFP_KERNEL);
	if (!log)
		return -ENOMEM;
	test_log_init(test, log);
	return 0;
}

/* The log lines of channel 1's function device, from now on */
static struct test_log *tty_log_start(struct obmf_fake *f)
{
	return test_log_start(f->test, &chan(f, 1)->fdev->adev.dev);
}

/* Every logged request from @i on carries the @n characters at @src */
static int tty_tx_same(struct kunit *test, struct obmf_fake *f, int i,
		       const u8 *src, u16 n)
{
	int nr = 0;

	while ((i = fake_find(f, i + 1, FAKE_SEND, 1, 0)) >= 0)
		tty_tx_check(test, &f->log[i], src, n, nr++);
	return nr;
}

/*
 * Characters the device NACKs with count 0 stay in the FIFO
 * and are sent again, TTY_RETRY_MS apart, with no limit on the tries.
 * After TTY_OLD_TRIES NACKs, the bound at which they were dropped before,
 * the next try is sent and accepted. Nothing is logged.
 */
static void obmf_test_tty_nack_bound(struct kunit *test)
{
	unsigned int sends;
	struct obmf_fake *f;
	struct tty_k *k;
	u8 buf[4];
	ktime_t t;
	int i, n;

	k = tty_tx_setup(test, &f);
	memcpy(buf, "abcd", sizeof(buf));
	tty_dflt(f, &tty_ack);
	for (i = 0; i < TTY_OLD_TRIES; i++)
		fake_push(f, &tty_nack);
	sends = READ_ONCE(f->sends);
	i = fake_nlog(f) - 1;
	t = ktime_get();
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, sizeof(buf)),
			sizeof(buf));
	tty_tx_wait_ms(test, k, sizeof(buf), 4 * TTY_REFUSE_MS);
	KUNIT_EXPECT_GE(test, ktime_ms_delta(ktime_get(), t),
			TTY_OLD_TRIES * TTY_RETRY_MS);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends + TTY_OLD_TRIES + 1);
	n = tty_tx_same(test, f, i, buf, sizeof(buf));
	KUNIT_EXPECT_EQ(test, n, TTY_OLD_TRIES + 1);
}

/*
 * A device that NACKs every request for TTY_REFUSE_MS, then
 * accepts: while it refuses, the characters stay counted in
 * chars_in_buffer and out of write_room, none counts in tx, and the
 * tries come no faster than TTY_RETRY_MS apart. Then every character
 * is sent once more, in order, and counts in tx once: none is dropped.
 * A refusal shorter than TTY_STALL_MS is neither logged nor counted as a
 * stall.
 */
static void obmf_test_tty_nack_long(struct kunit *test)
{
	unsigned int sends, tries;
	/*
	 * the requests it takes: 16, 16 and 8 in the 1.0.0 layout, 20 and 20
	 * in Errata 1
	 */
	const int r = DIV_ROUND_UP(TTY_TX_LEN, TTY_TX_MAX);
	struct fake_rec *rec[8];
	u8 buf[TTY_TX_LEN];
	struct obmf_fake *f;
	struct tty_k *k;
	struct test_log *log;
	int i, j, n;
	s64 ms;
	ktime_t t;

	k = tty_tx_setup(test, &f);
	log = tty_log_start(f);
	for (i = 0; i < sizeof(buf); i++)
		buf[i] = 'a' + i % 26;
	scoped_guard(spinlock_irqsave, &f->lock) {
		f->dflt = tty_nack;
		f->nolog = true;
	}
	sends = READ_ONCE(f->sends);
	t = ktime_get();
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, TTY_TX_LEN),
			TTY_TX_LEN);
	msleep(TTY_REFUSE_MS);
	KUNIT_EXPECT_EQ(test, k->tty->ops->chars_in_buffer(k->tty), TTY_TX_LEN);
	KUNIT_EXPECT_EQ(test, k->tty->ops->write_room(k->tty),
			TTY_FIFO - TTY_TX_LEN);
	KUNIT_EXPECT_EQ(test, tty_k_icount(test, k).tx, 0);
	scoped_guard(spinlock_irqsave, &f->lock) {
		tries = f->sends - sends;
		ms = ktime_ms_delta(ktime_get(), t);
		f->nolog = false;
		i = f->nlog - 1;
	}
	KUNIT_EXPECT_GT(test, tries, TTY_OLD_TRIES);
	KUNIT_EXPECT_LE(test, tries, ms / TTY_RETRY_MS + 1);
	/* Tries logged before the device accepts carry the first request */
	tty_dflt(f, &tty_ack);
	tty_tx_wait(test, k, TTY_TX_LEN);
	n = 0;
	while ((i = fake_find(f, i + 1, FAKE_SEND, 1, 0)) >= 0 &&
	       n < ARRAY_SIZE(rec))
		rec[n++] = &f->log[i];
	KUNIT_ASSERT_GE(test, n, r);
	KUNIT_EXPECT_LT(test, i, 0);
	for (i = 0; i <= n - r; i++)
		tty_tx_check(test, rec[i], buf, TTY_TX_MAX, i);
	/* then each later request once */
	for (j = 1; j < r; j++)
		tty_tx_check(test, rec[n - r + j], buf + j * TTY_TX_MAX,
			     min(TTY_TX_MAX, TTY_TX_LEN - j * TTY_TX_MAX),
			     n - r + j);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, 0);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).stalls, 0);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "transmit stalled"), 0);
}

/*
 * Characters whose request gets no answer in time are not sent again:
 * they stay in the FIFO and the next tries wait for the answer the
 * device owes, which says how many it took. A late answer that accepts
 * all four takes them with one request; a late NACK with count 1 takes
 * one, and the three left go in the next request. Every request waits
 * as long as the first, after a request with no answer too; answers
 * with the line timeout status have their characters sent again.
 * Nothing is counted as dropped.
 */
static void obmf_test_tty_timeout(struct kunit *test)
{
	struct fake_step s = tty_ack;
	unsigned int sends;
	struct obmf_fake *f;
	struct tty_k *k;
	long to, late;
	u8 buf[12];
	int i, n, last;

	k = tty_tx_setup(test, &f);
	for (i = 0; i < sizeof(buf); i++)
		buf[i] = 'a' + i;
	tty_dflt(f, &tty_ack);
	s.how = FAKE_WORK;
	s.delay_ms = OBMF_DEFAULT_TIMEOUT_MS + 300;
	fake_push(f, &s);
	to = ch_cnt(chan(f, 1), OBMF_CH_TIMEOUTS);
	late = ch_cnt(chan(f, 1), OBMF_CH_RX_LATE);
	sends = READ_ONCE(f->sends);
	i = fake_nlog(f) - 1;
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	tty_tx_wait_ms(test, k, 4, 2 * s.delay_ms);
	msleep(50);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends + 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_TIMEOUTS), to + 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_RX_LATE), late + 1);
	KUNIT_EXPECT_EQ(test, tty_tx_same(test, f, i, buf, 4), 1);

	s.delay_ms = 2 * OBMF_DEFAULT_TIMEOUT_MS + 300;
	s.payload[0] = FAKE_SERIAL_NACK;
	s.payload[1] = 1;
	fake_push(f, &s);
	sends = READ_ONCE(f->sends);
	i = fake_nlog(f) - 1;
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf + 4, 4), 4);
	tty_tx_wait_ms(test, k, 8, 2 * s.delay_ms);
	msleep(50);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends + 2);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_TIMEOUTS), to + 2);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_RX_LATE), late + 2);
	i = fake_find(f, i + 1, FAKE_SEND, 1, 0);
	KUNIT_ASSERT_GE(test, i, 0);
	tty_tx_check(test, &f->log[i], buf + 4, 4, 0);
	KUNIT_EXPECT_EQ(test, f->log[i].timeout_ms,
			OBMF_DEFAULT_TIMEOUT_MS + TTY_WIRE4_MS);
	KUNIT_EXPECT_EQ(test, tty_tx_same(test, f, i, buf + 5, 3), 1);

	s = tty_ack;
	s.status = OBMF_STATUS_SERIAL_LINE_TIMEOUT;
	s.plen = 0;
	tty_dflt(f, &s);
	sends = READ_ONCE(f->sends);
	i = fake_nlog(f) - 1;
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf + 8, 4), 4);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + TTY_OLD_TRIES + 1));
	KUNIT_EXPECT_EQ(test, tty_k_icount(test, k).tx, 8);
	KUNIT_EXPECT_EQ(test, k->tty->ops->chars_in_buffer(k->tty), 4);
	tty_dflt(f, &tty_ack);
	tty_tx_wait(test, k, 12);
	n = tty_tx_same(test, f, i, buf + 8, 4);
	KUNIT_EXPECT_GT(test, n, TTY_OLD_TRIES + 1);
	KUNIT_ASSERT_LT(test, fake_nlog(f), FAKE_LOG_LEN);
	last = -1;
	while ((i = fake_find(f, i + 1, FAKE_SEND, 1, 0)) >= 0)
		last = i;
	KUNIT_ASSERT_GE(test, last, 0);
	KUNIT_EXPECT_EQ(test, f->log[last].timeout_ms,
			OBMF_DEFAULT_TIMEOUT_MS + TTY_WIRE4_MS);

	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, 0);
}

/*
 * Characters whose request the device answers with an error
 * that is neither busy nor a timeout are dropped: tx_dropped counts
 * them, and the drop is counted as an event and logged once on the
 * function device; the next write goes out. Expected: "dropped 4 bytes:
 * -EIO".
 */
static void obmf_test_tty_drop_report(struct kunit *test)
{
	static const u8 buf[] = "abcdefgh";
	static const char text[] = "dropped 4 bytes: -EIO";
	struct fake_step s = tty_ack;
	struct test_log *log;
	struct obmf_fake *f;
	struct tty_k *k;
	long ev;

	k = tty_tx_setup(test, &f);
	log = tty_log_start(f);
	tty_dflt(f, &tty_ack);
	s.status = OBMF_STATUS_PERMANENT_ERROR;
	s.plen = 0;
	fake_push(f, &s);
	ev = ev_cnt(f->core, OBMF_EV_TX_DROPPED);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	/* The event is counted before the line is logged */
	KUNIT_EXPECT_EQ(test, test_log_wait(test, log, text, 1, 2000), 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_TX_DROPPED), ev + 1);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, 4);
	KUNIT_EXPECT_EQ(test, k->tty->ops->chars_in_buffer(k->tty), 0);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf + 4, 4), 4);
	tty_tx_wait(test, k, 4);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, 4);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_TX_DROPPED), ev + 1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "dropped"), 1);
}

static long tty_k_dropped(struct tty_k *k)
{
	return tty_k_cnt(k).dropped;
}

/*
 * Characters whose request finds the device gone (-ENODEV) or that the
 * unplug ends (-ESHUTDOWN) are dropped, counted in tx_dropped only: no
 * event and no line; the next write goes out
 */
static void obmf_test_tty_drop_gone(struct kunit *test)
{
	static const u8 buf[] = "abcdefgh";
	static const int gone[] = { -ENODEV, -ESHUTDOWN };
	struct fake_step s = {};
	struct test_log *log;
	struct obmf_fake *f;
	struct tty_k *k;
	long ev, n;
	int i, ret;

	k = tty_tx_setup(test, &f);
	log = tty_log_start(f);
	tty_dflt(f, &tty_ack);
	ev = ev_cnt(f->core, OBMF_EV_TX_DROPPED);
	for (i = 0; i < ARRAY_SIZE(gone); i++) {
		s.send_ret = gone[i];
		fake_push(f, &s);
		KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
		/* The drop first: the next write must be a request of its own */
		ret = read_poll_timeout(tty_k_dropped, n, n == 4 * (i + 1),
					20000, 2000000, false, k);
		KUNIT_ASSERT_EQ(test, ret, 0);
		KUNIT_ASSERT_EQ(test, k->tty->ops->chars_in_buffer(k->tty), 0);
		KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf + 4, 4),
				4);
		tty_tx_wait(test, k, 4 * (i + 1));
		KUNIT_EXPECT_EQ_MSG(test, tty_k_cnt(k).dropped, 4 * (i + 1),
				    "errno %d", gone[i]);
	}
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_TX_DROPPED), ev);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "dropped"), 0);
}

/*
 * The port's transmit counters are in debugfs while it is
 * bound, as obmf_tty/<tty>/tx_dropped and tx_stalls: after a drop,
 * tx_dropped there counts the characters. Expected: "dropped 4 bytes:
 * -EIO".
 */
static void obmf_test_tty_debugfs(struct kunit *test)
{
	static const u8 buf[] = "abcd";
	struct fake_step s = tty_ack;
	struct dentry *root, *dir, *d;
	struct obmf_fake *f;
	struct tty_k *k;
	char name[64];
	int t;

	if (!IS_ENABLED(CONFIG_DEBUG_FS))
		kunit_skip(test, "needs CONFIG_DEBUG_FS");
	k = tty_tx_setup(test, &f);
	tty_dflt(f, &tty_ack);
	s.status = OBMF_STATUS_PERMANENT_ERROR;
	s.plen = 0;
	fake_push(f, &s);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	for (t = 0; t < 100 && tty_k_cnt(k).dropped != 4; t++)
		msleep(20);
	KUNIT_ASSERT_EQ(test, tty_k_cnt(k).dropped, 4);

	root = debugfs_lookup("obmf_tty", NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, root);
	strscpy(name, tty_name(k->tty));
	dir = debugfs_lookup(name, root);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dir);
	d = debugfs_lookup("tx_dropped", dir);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, d);
	KUNIT_EXPECT_EQ(test, *(unsigned long *)d_inode(d)->i_private, 4);
	dput(d);
	d = debugfs_lookup("tx_stalls", dir);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, d);
	KUNIT_EXPECT_EQ(test, *(unsigned long *)d_inode(d)->i_private, 0);
	dput(d);
	dput(dir);

	fake_unbind(f);
	k->open = false;
	tty_k_close(k);
	dir = debugfs_lookup(name, root);
	KUNIT_EXPECT_NULL(test, dir);
	dput(dir);
	dput(root);
}

/*
 * An unbind while the port is open and a request waits for an
 * answer that never comes hangs the tty up at once and returns within one
 * request wait
 */
static void obmf_test_tty_unbind_open(struct kunit *test)
{
	static const u8 buf[] = "abcd";
	struct fake_step s = tty_ack;
	unsigned int sends;
	struct obmf_fake *f;
	struct tty_k *k;
	ktime_t t;

	k = tty_tx_setup(test, &f);
	tty_dflt(f, &tty_ack);
	s.how = FAKE_NEVER;
	fake_push(f, &s);
	sends = READ_ONCE(f->sends);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	t = ktime_get();
	fake_unbind(f);
	KUNIT_EXPECT_LT(test, ktime_ms_delta(ktime_get(), t),
			OBMF_DEFAULT_TIMEOUT_MS + 500);
	KUNIT_EXPECT_TRUE(test, test_bit(TTY_HUPPED, &k->tty->flags));
	KUNIT_EXPECT_FALSE(test, tty_port_initialized(k->tty->port));
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends + 1);
	k->open = false;
	tty_k_close(k);
}

/*
 * While the device refuses, a write that fills the FIFO is
 * taken whole, write_room falls to 0 and the next write takes nothing;
 * tcdrain waits, for its timeout. Once the device accepts, the FIFO
 * empties, write_room comes back and tcdrain returns.
 */
static void obmf_test_tty_refused_room(struct kunit *test)
{
	struct obmf_fake *f;
	struct tty_k *k;
	u8 *buf;
	ktime_t t;

	k = tty_tx_setup(test, &f);
	buf = kunit_kzalloc(test, TTY_FIFO, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	memset(buf, 'x', TTY_FIFO);
	scoped_guard(spinlock_irqsave, &f->lock) {
		f->dflt = tty_nack;
		f->nolog = true;
	}
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, TTY_FIFO),
			TTY_FIFO);
	KUNIT_EXPECT_EQ(test, k->tty->ops->write_room(k->tty), 0);
	KUNIT_EXPECT_EQ(test, k->tty->ops->write(k->tty, buf, 1), 0);
	t = ktime_get();
	tty_wait_until_sent(k->tty, msecs_to_jiffies(200));
	KUNIT_EXPECT_GE(test, ktime_ms_delta(ktime_get(), t), 150);
	KUNIT_EXPECT_EQ(test, k->tty->ops->chars_in_buffer(k->tty), TTY_FIFO);
	KUNIT_EXPECT_EQ(test, k->tty->ops->write_room(k->tty), 0);
	KUNIT_EXPECT_EQ(test, tty_k_icount(test, k).tx, 0);

	tty_dflt(f, &tty_ack);
	t = ktime_get();
	tty_wait_until_sent(k->tty, msecs_to_jiffies(5 * TTY_REFUSE_MS));
	KUNIT_EXPECT_LT(test, ktime_ms_delta(ktime_get(), t),
			5 * TTY_REFUSE_MS);
	KUNIT_EXPECT_EQ(test, k->tty->ops->chars_in_buffer(k->tty), 0);
	KUNIT_EXPECT_EQ(test, k->tty->ops->write_room(k->tty), TTY_FIFO);
	KUNIT_EXPECT_EQ(test, tty_k_icount(test, k).tx, TTY_FIFO);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, 0);
}

enum tty_stop {
	TTY_STOP_FLUSH,
	TTY_STOP_HANGUP,
	TTY_STOP_CLOSE,
	TTY_STOP_UNBIND
};

/*
 * A device that refuses every request, stopped by @how while
 * it does: the characters not sent go, nothing is sent after, and none
 * counts in tx. The flush comes while a request waits for its NACK, and
 * tcdrain returns once it comes. Only the close logs the characters it
 * discards and counts them as dropped; a hangup has flushed them.
 */
static void tty_refused_stop(struct kunit *test, enum tty_stop how)
{
	static const char closed[] = "characters not sent at close";
	struct fake_step s = tty_nack;
	unsigned int sends;
	struct obmf_fake *f;
	struct tty_k *k;
	u8 buf[TTY_TX_LEN];
	struct test_log *log;
	ktime_t t;
	int i;

	k = tty_tx_setup(test, &f);
	log = tty_log_start(f);
	memset(buf, 'x', sizeof(buf));
	if (how == TTY_STOP_FLUSH) {
		s.how = FAKE_WORK;
		s.delay_ms = 100;
	}
	scoped_guard(spinlock_irqsave, &f->lock) {
		f->dflt = s;
		f->nolog = true;
	}
	sends = READ_ONCE(f->sends);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, TTY_TX_LEN),
			TTY_TX_LEN);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 3));
	switch (how) {
	case TTY_STOP_FLUSH:
		k->tty->ops->flush_buffer(k->tty);
		/* The FIFO is reset when the answer comes */
		KUNIT_EXPECT_EQ(test, k->tty->ops->chars_in_buffer(k->tty),
				TTY_TX_LEN);
		t = ktime_get();
		tty_wait_until_sent(k->tty, msecs_to_jiffies(TTY_REFUSE_MS));
		KUNIT_EXPECT_LT(test, ktime_ms_delta(ktime_get(), t),
				TTY_REFUSE_MS);
		break;
	case TTY_STOP_HANGUP:
		tty_vhangup(k->tty);
		k->open = false;
		break;
	case TTY_STOP_CLOSE:
		k->tty->port->closing_wait = msecs_to_jiffies(200);
		t = ktime_get();
		tty_lock(k->tty);
		k->tty->ops->close(k->tty, NULL);
		k->open = false;
		tty_unlock(k->tty);
		KUNIT_EXPECT_GE(test, ktime_ms_delta(ktime_get(), t), 150);
		KUNIT_EXPECT_FALSE(test, tty_port_initialized(k->tty->port));
		break;
	case TTY_STOP_UNBIND:
		fake_unbind(f);
		k->open = false;
		break;
	}
	/* The request in flight, if any, is answered, then its characters go */
	for (i = 0; i < 50 && k->tty->ops->chars_in_buffer(k->tty); i++)
		msleep(TTY_RETRY_MS);
	KUNIT_EXPECT_EQ(test, k->tty->ops->chars_in_buffer(k->tty), 0);
	KUNIT_EXPECT_EQ(test, k->tty->ops->write_room(k->tty), TTY_FIFO);
	KUNIT_EXPECT_EQ(test, tty_k_icount(test, k).tx, 0);
	sends = READ_ONCE(f->sends);
	msleep(10 * TTY_RETRY_MS);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends);
	KUNIT_EXPECT_EQ_MSG(test, tty_k_cnt(k).dropped,
			    how == TTY_STOP_CLOSE ? TTY_TX_LEN : 0, "stop %d",
			    how);
	KUNIT_EXPECT_EQ_MSG(test, test_log_lines(test, log, closed),
			    how == TTY_STOP_CLOSE, "stop %d", how);
}

static void obmf_test_tty_refused_stop(struct kunit *test)
{
	tty_refused_stop(test, TTY_STOP_FLUSH);
	tty_refused_stop(test, TTY_STOP_HANGUP);
	tty_refused_stop(test, TTY_STOP_CLOSE);
	tty_refused_stop(test, TTY_STOP_UNBIND);
}

/*
 * A close while a request is in flight. Once it is answered in time,
 * one line counts every character the close discarded that the device
 * did not take, those in the request too: all but 2 when it accepts 2
 * of the request; they count as dropped. When it times out instead, the
 * request's characters are forgotten, counted as dropped with no line,
 * and the line counts the rest; the late answer then counts nothing.
 * After a reopen, the next answer logs and counts nothing. A hangup
 * while a request is in flight that times out logs nothing and counts
 * only the request's characters, forgotten.
 */
static void obmf_test_tty_close_try(struct kunit *test)
{
	static const char closed[] = "characters not sent at close";
	unsigned int sends, r;
	struct fake_step s;
	u8 buf[TTY_TX_LEN];
	struct obmf_fake *f;
	struct test_log *log;
	struct tty_k *k;
	char want[48];

	memset(buf, 'x', sizeof(buf));
	for (r = 0; r < 3; r++) {
		k = tty_tx_setup(test, &f);
		log = tty_log_start(f);
		tty_dflt(f, &tty_ack);
		s = r < 2 ? tty_nack : tty_ack;
		s.how = FAKE_WORK;
		s.delay_ms = OBMF_DEFAULT_TIMEOUT_MS + 300;
		if (r == 1) {
			s.delay_ms = 500;
			s.payload[1] = 2;
		}
		fake_push(f, &s);
		sends = READ_ONCE(f->sends);
		KUNIT_ASSERT_EQ(test,
				k->tty->ops->write(k->tty, buf, TTY_TX_LEN),
				TTY_TX_LEN);
		KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
		if (r == 2)
			break;
		k->tty->port->closing_wait = msecs_to_jiffies(100);
		tty_lock(k->tty);
		k->tty->ops->close(k->tty, NULL);
		k->open = false;
		tty_unlock(k->tty);
		KUNIT_EXPECT_FALSE(test, tty_port_initialized(k->tty->port));
		KUNIT_EXPECT_EQ(test, test_log_lines(test, log, closed), 0);
		snprintf(want, sizeof(want), ": %d %s",
			 r ? TTY_TX_LEN - 2 : TTY_TX_LEN - TTY_TX_MAX, closed);
		KUNIT_EXPECT_EQ_MSG(test,
				    test_log_wait(test, log, want, 1,
						  2 * OBMF_DEFAULT_TIMEOUT_MS),
				    1, "round %u", r);
		KUNIT_EXPECT_EQ(test, test_log_lines(test, log, closed), 1);
		KUNIT_EXPECT_EQ(test, k->tty->ops->chars_in_buffer(k->tty), 0);
		KUNIT_EXPECT_EQ(test, tty_k_icount(test, k).tx, r ? 2 : 0);
		KUNIT_EXPECT_EQ_MSG(test, tty_k_cnt(k).dropped,
				    r ? TTY_TX_LEN - 2 : TTY_TX_LEN, "round %u",
				    r);
		tty_k_open(test, k);
		KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
		tty_tx_wait(test, k, r ? 6 : 4);
		KUNIT_EXPECT_EQ(test, test_log_lines(test, log, closed), 1);
		KUNIT_EXPECT_EQ_MSG(test, tty_k_cnt(k).dropped,
				    r ? TTY_TX_LEN - 2 : TTY_TX_LEN, "round %u",
				    r);
	}
	/* The last round hangs up instead */
	tty_vhangup(k->tty);
	k->open = false;
	msleep(OBMF_DEFAULT_TIMEOUT_MS + 600);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, closed), 0);
	KUNIT_EXPECT_EQ(test, k->tty->ops->chars_in_buffer(k->tty), 0);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, TTY_TX_MAX);
}

/*
 * Characters the device keeps refusing get one warning once
 * they have waited TTY_STALL_MS, within a second, naming why and how
 * many wait, and none after while the refusal goes on, also when its
 * reason changes; none for a shorter refusal. Once the device takes
 * them, the next stall gets its own warning: busy, then a timeout
 * status, then no answer, for which it comes with the first wait for the
 * owed answer that ends after TTY_STALL_MS. Each
 * warning counts one stall; nothing counts as dropped. The same text
 * logged by another device is not counted.
 */
static void obmf_test_tty_stall(struct kunit *test)
{
	static const char refused[] =
		"transmit stalled: refused, 4 characters waiting";
	static const char busy[] =
		"transmit stalled: busy, 4 characters waiting";
	static const char status[] =
		"transmit stalled: timeout status, 4 characters waiting";
	static const char quiet[] =
		"transmit stalled: no answer, 4 characters waiting";
	unsigned int wait = TTY_STALL_MS + 3 * OBMF_DEFAULT_TIMEOUT_MS;
	struct fake_step s = tty_ack;
	struct obmf_fake *f;
	struct tty_k *k;
	struct test_log *log;
	u8 buf[4];

	k = tty_tx_setup(test, &f);
	log = tty_log_start(f);
	dev_warn(f->tp.dev, "%s\n", refused);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, refused), 0);
	memcpy(buf, "abcd", sizeof(buf));
	scoped_guard(spinlock_irqsave, &f->lock) {
		f->dflt = tty_nack;
		f->nolog = true;
	}
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	msleep(TTY_STALL_MS - 1000);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).stalls, 0);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "transmit stalled"), 0);
	KUNIT_EXPECT_EQ(test, test_log_wait(test, log, refused, 1, 2000), 1);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).stalls, 1);
	s.status = OBMF_STATUS_BUSY;
	s.plen = 0;
	tty_dflt(f, &s);
	msleep(1000);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "transmit stalled"), 1);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).stalls, 1);
	tty_dflt(f, &tty_ack);
	tty_tx_wait(test, k, 4);

	tty_dflt(f, &s);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	KUNIT_EXPECT_EQ(test, test_log_wait(test, log, busy, 1, wait), 1);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).stalls, 2);
	tty_dflt(f, &tty_ack);
	tty_tx_wait(test, k, 8);

	s.status = OBMF_STATUS_TIMEOUT;
	tty_dflt(f, &s);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	KUNIT_EXPECT_EQ(test, test_log_wait(test, log, status, 1, wait), 1);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).stalls, 3);
	tty_dflt(f, &tty_ack);
	tty_tx_wait(test, k, 12);

	s = tty_ack;
	s.how = FAKE_NEVER;
	tty_dflt(f, &s);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	/*
	 * The request times out 1 s after the write, then the short waits
	 * for its answer: the warning comes about 6 s after the write
	 */
	wait = TTY_STALL_MS + 6 * OBMF_DEFAULT_TIMEOUT_MS;
	KUNIT_EXPECT_EQ(test, test_log_wait(test, log, quiet, 1, wait), 1);
	tty_dflt(f, &tty_ack);
	/* The late answer accepts them; nothing is sent again */
	fake_inject(f, 1, OBMF_HDR_RQRESP, (u8[]){ 0, 0, 0 }, 3);
	tty_tx_wait_ms(test, k, 16, 3 * OBMF_DEFAULT_TIMEOUT_MS);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "transmit stalled"), 4);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).stalls, 4);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, 0);
}

/*
 * A flush ends a stall: characters written after it, under
 * the same refusal, get their own warning TTY_STALL_MS later, counted as
 * a second stall. The flush counts nothing as dropped.
 */
static void obmf_test_tty_stall_flush(struct kunit *test)
{
	static const char stalled[] = "transmit stalled: refused";
	unsigned int wait = TTY_STALL_MS + 2000;
	struct obmf_fake *f;
	struct tty_k *k;
	struct test_log *log;
	u8 buf[4];

	k = tty_tx_setup(test, &f);
	log = tty_log_start(f);
	memcpy(buf, "abcd", sizeof(buf));
	scoped_guard(spinlock_irqsave, &f->lock) {
		f->dflt = tty_nack;
		f->nolog = true;
	}
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	KUNIT_ASSERT_EQ(test, test_log_wait(test, log, stalled, 1, wait), 1);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).stalls, 1);
	k->tty->ops->flush_buffer(k->tty);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	msleep(TTY_STALL_MS - 1000);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, stalled), 1);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).stalls, 1);
	KUNIT_EXPECT_EQ(test, test_log_wait(test, log, stalled, 2, 2000), 2);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).stalls, 2);
	tty_dflt(f, &tty_ack);
	tty_tx_wait(test, k, 4);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, 0);
}

/*
 * A flush while a request is in flight that the device then
 * refuses starts no stall: TTY_STALL_MS later, characters the device
 * refuses once get no warning, and no stall is counted.
 */
static void obmf_test_tty_stall_flush_try(struct kunit *test)
{
	static const u8 buf[] = "abcd";
	struct fake_step s = tty_nack;
	unsigned int sends;
	struct obmf_fake *f;
	struct tty_k *k;
	struct test_log *log;

	k = tty_tx_setup(test, &f);
	log = tty_log_start(f);
	tty_dflt(f, &tty_ack);
	s.how = FAKE_WORK;
	s.delay_ms = 200;
	fake_push(f, &s);
	sends = READ_ONCE(f->sends);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	k->tty->ops->flush_buffer(k->tty);
	msleep(TTY_STALL_MS + 500);
	KUNIT_EXPECT_EQ(test, k->tty->ops->chars_in_buffer(k->tty), 0);
	fake_push(f, &tty_nack);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	tty_tx_wait(test, k, 4);
	msleep(100);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).stalls, 0);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "transmit stalled"), 0);
}

/*
 * A write while a request waits for its NACK does not cut
 * the back-off short: the next try comes TTY_RETRY_MS after the NACK,
 * and carries both writes.
 */
static void obmf_test_tty_backoff(struct kunit *test)
{
	static const u8 buf[] = "abcdefgh";
	struct fake_step s = tty_nack;
	struct obmf_fake *f;
	struct tty_k *k;
	int i, rx, tx;

	k = tty_tx_setup(test, &f);
	tty_dflt(f, &tty_ack);
	s.how = FAKE_WORK;
	s.delay_ms = 50;
	fake_push(f, &s);
	i = fake_nlog(f) - 1;
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	msleep(s.delay_ms / 2);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf + 4, 4), 4);
	tty_tx_wait(test, k, 8);
	rx = fake_find(f, i + 1, FAKE_RX, 1, -1);
	KUNIT_ASSERT_GE(test, rx, 0);
	tx = fake_find(f, rx + 1, FAKE_SEND, 1, 0);
	KUNIT_ASSERT_GE(test, tx, 0);
	KUNIT_EXPECT_GE(test, ktime_ms_delta(f->log[tx].t, f->log[rx].t),
			TTY_RETRY_MS / 2);
	tty_tx_check(test, &f->log[tx], buf, 8, 1);
	KUNIT_EXPECT_LT(test, fake_find(f, tx + 1, FAKE_SEND, 1, 0), 0);
}

/*
 * System suspend stops the tries of a refused head, and a
 * write while the core is quiesced sends nothing; the characters stay.
 * Resume, the core first, tries again, and they go out.
 */
static void obmf_test_tty_suspend(struct kunit *test)
{
	const struct dev_pm_ops *pm;
	struct obmf_fake *f;
	unsigned int sends;
	struct device *dev;
	struct tty_k *k;
	u8 buf[4];

	if (!IS_ENABLED(CONFIG_PM_SLEEP))
		kunit_skip(test, "needs CONFIG_PM_SLEEP");
	k = tty_tx_setup(test, &f);
	dev = &chan(f, 1)->fdev->adev.dev;
	pm = dev->driver->pm;
	KUNIT_ASSERT_NOT_NULL(test, pm);
	memcpy(buf, "abcd", sizeof(buf));
	scoped_guard(spinlock_irqsave, &f->lock) {
		f->dflt = tty_nack;
		f->nolog = true;
	}
	sends = READ_ONCE(f->sends);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 3));
	KUNIT_ASSERT_EQ(test, pm->suspend(dev), 0);
	sends = READ_ONCE(f->sends);
	msleep(5 * TTY_RETRY_MS);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends);
	KUNIT_ASSERT_EQ(test, obmf_core_quiesce(f->core), 0);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	msleep(5 * TTY_RETRY_MS);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends);
	KUNIT_EXPECT_EQ(test, k->tty->ops->chars_in_buffer(k->tty), 8);
	tty_dflt(f, &tty_ack);
	KUNIT_ASSERT_EQ(test, obmf_core_resume(f->core), 0);
	KUNIT_ASSERT_EQ(test, pm->resume(dev), 0);
	tty_tx_wait(test, k, 8);
}

/*
 * An unbind while a refused head waits for its next try, and
 * the last close of the tty right after, which frees the port: no try
 * runs after. Its timer firing on freed memory fails only under KASAN,
 * and no report is made on the test's own thread: the gate reads the
 * log.
 */
static void obmf_test_tty_unbind_backoff(struct kunit *test)
{
	unsigned int sends, late = 0;
	struct obmf_fake *f;
	struct tty_k *k;
	u8 buf[4];
	int i;

	memcpy(buf, "abcd", sizeof(buf));
	for (i = 0; i < 10; i++) {
		k = tty_tx_setup(test, &f);
		scoped_guard(spinlock_irqsave, &f->lock) {
			f->dflt = tty_nack;
			f->nolog = true;
		}
		sends = READ_ONCE(f->sends);
		KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
		KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 2));
		fake_unbind(f);
		k->open = false;
		tty_k_close(k);
		sends = READ_ONCE(f->sends);
		msleep(3 * TTY_RETRY_MS);
		late += READ_ONCE(f->sends) - sends;
	}
	KUNIT_EXPECT_EQ(test, late, 0);
}

/*
 * The driver unbound while the device has stopped answering and a write
 * waits for its answer on the open port: the try got no answer, and the
 * characters are not sent again. The unbind hangs the tty up at once and
 * returns without waiting out the owed answer. The hangup forgets the
 * characters: they count as dropped, none in tx, with no line. Nothing
 * is sent after, the core stays live and the next binding gets its port.
 */
static void obmf_test_tty_unbind_silent(struct kunit *test)
{
	static const u8 buf[] = "abcd";
	unsigned int sends, n0;
	struct test_log *log;
	struct obmf_fake *f;
	struct device *dev;
	struct tty_k *k;
	ktime_t start;
	long to;
	int first;

	k = tty_tx_setup(test, &f);
	log = tty_log_start(f);
	dev = &chan(f, 1)->fdev->adev.dev;
	tty_dflt(f, &tty_ack);
	WRITE_ONCE(f->silent_ch, 1);
	n0 = fake_nlog(f);
	sends = READ_ONCE(f->sends);
	to = ch_cnt(chan(f, 1), OBMF_CH_TIMEOUTS);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	first = fake_find(f, n0, FAKE_SEND, 1, 0);
	KUNIT_ASSERT_GE(test, first, 0);
	tty_tx_check(test, &f->log[first], buf, 4, 0);
	msleep(f->log[first].timeout_ms + 300);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_TIMEOUTS), to + 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends + 1);
	KUNIT_EXPECT_EQ(test, k->tty->ops->chars_in_buffer(k->tty), 4);

	/* The unbind forgets them: it does not wait out the owed answer */
	start = ktime_get();
	device_release_driver(dev);
	KUNIT_EXPECT_NULL(test, dev->driver);
	KUNIT_EXPECT_LT(test, ktime_ms_delta(ktime_get(), start),
			OBMF_DEFAULT_TIMEOUT_MS / 2);
	KUNIT_EXPECT_TRUE(test, test_bit(TTY_HUPPED, &k->tty->flags));
	KUNIT_EXPECT_FALSE(test, tty_port_initialized(k->tty->port));
	KUNIT_EXPECT_EQ(test, k->tty->ops->chars_in_buffer(k->tty), 0);
	KUNIT_EXPECT_EQ(test, tty_k_icount(test, k).tx, 0);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, 4);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "dropped"), 0);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);
	sends = READ_ONCE(f->sends);
	msleep(10 * TTY_RETRY_MS);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends);
	KUNIT_EXPECT_LT(test, fake_find(f, first + 1, FAKE_SEND, 1, 0), 0);
	k->open = false;
	tty_k_close(k);

	WRITE_ONCE(f->silent_ch, 0);
	KUNIT_ASSERT_EQ(test, device_attach(dev), 1);
	KUNIT_EXPECT_TRUE(test, tty_bound(f, 1));
}

/*
 * A write whose answer is owed across a system sleep: nothing is sent
 * while suspended or after the resume; the late answer, after the
 * resume, takes the characters
 */
static void obmf_test_tty_owed_sleep(struct kunit *test)
{
	static const u8 buf[] = "abcd";
	struct fake_step s = tty_ack;
	const struct dev_pm_ops *pm;
	struct obmf_fake *f;
	unsigned int sends;
	struct device *dev;
	struct tty_k *k;

	if (!IS_ENABLED(CONFIG_PM_SLEEP))
		kunit_skip(test, "needs CONFIG_PM_SLEEP");
	k = tty_tx_setup(test, &f);
	dev = &chan(f, 1)->fdev->adev.dev;
	pm = dev->driver->pm;
	KUNIT_ASSERT_NOT_NULL(test, pm);
	tty_dflt(f, &tty_ack);
	s.how = FAKE_NEVER;
	fake_push(f, &s);
	sends = READ_ONCE(f->sends);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	msleep(OBMF_DEFAULT_TIMEOUT_MS + 300);
	KUNIT_ASSERT_EQ(test, pm->suspend(dev), 0);
	KUNIT_ASSERT_EQ(test, obmf_core_quiesce(f->core), 0);
	msleep(100);
	KUNIT_ASSERT_EQ(test, obmf_core_resume(f->core), 0);
	KUNIT_ASSERT_EQ(test, pm->resume(dev), 0);
	msleep(100);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends + 1);
	KUNIT_EXPECT_EQ(test, k->tty->ops->chars_in_buffer(k->tty), 4);
	fake_inject(f, 1, OBMF_HDR_RQRESP, (u8[]){ 0, 0, 0 }, 3);
	tty_tx_wait(test, k, 4);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends + 1);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, 0);
}

/*
 * The transfer of a write times out: the core holds nothing, no answer
 * is owed, so the characters are sent again and answered
 */
static void obmf_test_tty_send_timeout(struct kunit *test)
{
	static const u8 buf[] = "abcd";
	struct obmf_fake *f;
	unsigned int sends;
	struct tty_k *k;
	int i;

	k = tty_tx_setup(test, &f);
	tty_dflt(f, &tty_ack);
	fake_push(f, &(struct fake_step){ .send_ret = -ETIMEDOUT });
	sends = READ_ONCE(f->sends);
	i = fake_nlog(f) - 1;
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	tty_tx_wait(test, k, 4);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(chan(f, 1)->slot.held));
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends + 2);
	KUNIT_EXPECT_EQ(test, tty_tx_same(test, f, i, buf, 4), 2);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, 0);
}

/*
 * A late answer that accepts more characters than were sent is a
 * protocol error: the characters are dropped and reported, not sent
 * again. Expected: "dropped 4 bytes: -EPROTO".
 */
static void obmf_test_tty_owed_bad(struct kunit *test)
{
	static const char text[] = "dropped 4 bytes: -EPROTO";
	static const u8 buf[] = "abcd";
	struct fake_step s = tty_ack;
	struct test_log *log;
	struct obmf_fake *f;
	unsigned int sends;
	struct tty_k *k;

	k = tty_tx_setup(test, &f);
	log = tty_log_start(f);
	tty_dflt(f, &tty_ack);
	s.how = FAKE_WORK;
	s.delay_ms = OBMF_DEFAULT_TIMEOUT_MS + 300;
	s.payload[1] = 9;
	fake_push(f, &s);
	sends = READ_ONCE(f->sends);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	KUNIT_EXPECT_EQ(test, test_log_wait(test, log, text, 1, 3000), 1);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, 4);
	KUNIT_EXPECT_EQ(test, tty_k_icount(test, k).tx, 0);
	KUNIT_EXPECT_EQ(test, k->tty->ops->chars_in_buffer(k->tty), 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends + 1);
}

/*
 * After a close that forgot a write owed by a device that never answers,
 * the transmit work stops: it no longer holds the channel's slot, nothing
 * is sent, and the core's hold stays until a late answer or an edge.
 * Either forget gives this, the close's own or the transmit work's after
 * a discard during its wait; the case fails only when both are gone.
 */
static void obmf_test_tty_forget_silent(struct kunit *test)
{
	static const u8 buf[] = "abcd";
	struct fake_step s = tty_ack;
	struct obmf_fake *f;
	unsigned int sends;
	struct tty_k *k;
	int i, locked = 0;

	k = tty_tx_setup(test, &f);
	tty_dflt(f, &tty_ack);
	s.how = FAKE_NEVER;
	fake_push(f, &s);
	sends = READ_ONCE(f->sends);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	msleep(OBMF_DEFAULT_TIMEOUT_MS + 300);
	k->tty->port->closing_wait = msecs_to_jiffies(100);
	tty_lock(k->tty);
	k->tty->ops->close(k->tty, NULL);
	k->open = false;
	tty_unlock(k->tty);
	msleep(300);
	for (i = 0; i < 50; i++) {
		locked += mutex_is_locked(&chan(f, 1)->slot.lock);
		msleep(20);
	}
	KUNIT_EXPECT_EQ(test, locked, 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends + 1);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(chan(f, 1)->slot.held));
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, 4);
}

/*
 * A late answer too long for the channel's slot: the core reports a bad
 * response when the owed answer is collected, and the serial driver
 * drops the characters, reported. Expected: "dropped 4 bytes: -EPROTO".
 */
static void obmf_test_tty_owed_long(struct kunit *test)
{
	static const u8 buf[] = "abcd";
	struct fake_step s = tty_ack;
	struct test_log *log;
	struct obmf_fake *f;
	unsigned int sends;
	struct tty_k *k;
	u8 big[64] = {};
	size_t n;
	long bad;

	k = tty_tx_setup(test, &f);
	log = tty_log_start(f);
	tty_dflt(f, &tty_ack);
	s.how = FAKE_NEVER;
	fake_push(f, &s);
	sends = READ_ONCE(f->sends);
	bad = ev_cnt(f->core, OBMF_EV_BAD_RESPONSE);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	msleep(OBMF_DEFAULT_TIMEOUT_MS + 300);
	n = chan(f, 1)->slot.cap + 1;
	KUNIT_ASSERT_LE(test, n, sizeof(big));
	fake_inject(f, 1, OBMF_HDR_RQRESP, big, n);
	KUNIT_EXPECT_EQ(test,
			test_log_wait(test, log, "dropped 4 bytes: -EPROTO", 1,
				      1000),
			1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_BAD_RESPONSE), bad + 1);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends + 1);
}

enum { TTY_OWED_CLOSE, TTY_OWED_HANGUP, TTY_OWED_FLUSH };

/*
 * TTY_TX_LEN characters written to a device that does not answer: the
 * first TTY_TX_MAX go out and their answer is owed. A close (after
 * closing_wait), a hangup or a flush then forgets them, as a USB serial
 * driver kills a write in flight: counted as dropped, with no line,
 * never sent again; a close also drops and logs the rest, as always.
 * Nothing is sent after; the device's late answer ends the core's hold
 * and counts nothing. After the flush, the port's next write goes out
 * and is answered.
 */
static void tty_owed_forgotten(struct kunit *test, int how)
{
	static const char closed[] = "characters not sent at close";
	struct fake_step s = tty_ack;
	u8 buf[TTY_TX_LEN];
	struct obmf_fake *f;
	struct test_log *log;
	unsigned int sends;
	struct tty_k *k;
	char want[48];

	memset(buf, 'x', sizeof(buf));
	k = tty_tx_setup(test, &f);
	log = tty_log_start(f);
	tty_dflt(f, &tty_ack);
	s.how = FAKE_NEVER;
	fake_push(f, &s);
	sends = READ_ONCE(f->sends);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, TTY_TX_LEN),
			TTY_TX_LEN);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	msleep(OBMF_DEFAULT_TIMEOUT_MS + 300);
	KUNIT_ASSERT_TRUE(test, READ_ONCE(chan(f, 1)->slot.held));
	KUNIT_EXPECT_EQ(test, k->tty->ops->chars_in_buffer(k->tty), TTY_TX_LEN);

	if (how == TTY_OWED_CLOSE) {
		k->tty->port->closing_wait = msecs_to_jiffies(100);
		tty_lock(k->tty);
		k->tty->ops->close(k->tty, NULL);
		k->open = false;
		tty_unlock(k->tty);
	} else if (how == TTY_OWED_HANGUP) {
		tty_vhangup(k->tty);
		k->open = false;
	} else {
		k->tty->ops->flush_buffer(k->tty);
	}
	KUNIT_EXPECT_EQ_MSG(test, k->tty->ops->chars_in_buffer(k->tty), 0,
			    "how %d", how);
	KUNIT_EXPECT_EQ_MSG(test, tty_k_cnt(k).dropped,
			    how == TTY_OWED_CLOSE ? TTY_TX_LEN : TTY_TX_MAX,
			    "how %d", how);
	snprintf(want, sizeof(want), ": %d %s", TTY_TX_LEN - TTY_TX_MAX,
		 closed);
	KUNIT_EXPECT_EQ_MSG(test, test_log_lines(test, log, want),
			    how == TTY_OWED_CLOSE, "how %d", how);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "dropped"), 0);
	msleep(3 * TTY_RETRY_MS);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends + 1);

	fake_inject(f, 1, OBMF_HDR_RQRESP, (u8[]){ 0, 0, 0 }, 3);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(chan(f, 1)->slot.held));
	msleep(3 * TTY_RETRY_MS);
	KUNIT_EXPECT_EQ(test, tty_k_icount(test, k).tx, 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends + 1);
	if (how != TTY_OWED_FLUSH)
		return;
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	tty_tx_wait(test, k, 4);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends + 2);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, TTY_TX_MAX);
}

static void obmf_test_tty_owed_forgotten(struct kunit *test)
{
	tty_owed_forgotten(test, TTY_OWED_CLOSE);
	tty_owed_forgotten(test, TTY_OWED_HANGUP);
	tty_owed_forgotten(test, TTY_OWED_FLUSH);
}

enum {
	TTY_GONE_UNPLUG,
	TTY_GONE_UNPLUG_IDLE,
	TTY_GONE_FAILED,
	TTY_GONE_UNBIND
};

/*
 * A write's answer owed when the device goes: an unplug with the transmit
 * work inside its wait for the answer, one with the work stopped (the
 * hangup first), a transport failure, the core's unbind. Each forgets
 * the characters, counted in tx_dropped, with no line, as a hangup does,
 * and the unbind waits for no owed answer.
 */
static void tty_owed_gone(struct kunit *test, int how)
{
	static const u8 buf[] = "abcd";
	struct fake_step s = tty_ack;
	const struct dev_pm_ops *pm;
	struct test_log *log;
	struct obmf_fake *f;
	unsigned int sends;
	struct device *dev;
	struct tty_k *k;
	ktime_t t;

	k = tty_tx_setup(test, &f);
	log = tty_log_start(f);
	dev = &chan(f, 1)->fdev->adev.dev;
	tty_dflt(f, &tty_ack);
	s.how = FAKE_NEVER;
	fake_push(f, &s);
	sends = READ_ONCE(f->sends);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	msleep(OBMF_DEFAULT_TIMEOUT_MS + 300);
	KUNIT_ASSERT_TRUE(test, READ_ONCE(chan(f, 1)->slot.held));
	if (how == TTY_GONE_UNPLUG_IDLE) {
		pm = dev->driver->pm;
		KUNIT_ASSERT_NOT_NULL(test, pm);
		KUNIT_ASSERT_EQ(test, pm->suspend(dev), 0);
	}
	if (how == TTY_GONE_FAILED) {
		obmf_core_fatal(f->core, -EIO);
		flush_workqueue(f->core->wq);
		msleep(200);
	} else {
		if (how != TTY_GONE_UNBIND)
			f->attached = false;
		t = ktime_get();
		fake_unbind(f);
		KUNIT_EXPECT_LT_MSG(test, ktime_ms_delta(ktime_get(), t),
				    OBMF_DEFAULT_TIMEOUT_MS / 2, "how %d", how);
	}
	KUNIT_EXPECT_EQ_MSG(test, test_log_lines(test, log, "dropped"), 0,
			    "how %d", how);
	KUNIT_EXPECT_EQ_MSG(test, tty_k_cnt(k).dropped, 4, "how %d", how);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends + 1);
}

static void obmf_test_tty_owed_gone(struct kunit *test)
{
	tty_owed_gone(test, TTY_GONE_UNPLUG);
	if (IS_ENABLED(CONFIG_PM_SLEEP))
		tty_owed_gone(test, TTY_GONE_UNPLUG_IDLE);
	tty_owed_gone(test, TTY_GONE_FAILED);
	tty_owed_gone(test, TTY_GONE_UNBIND);
}

/*
 * No request carries a tag. The request of "abcd" is answered
 * after its timeout; it is not sent again, the next try waits for that
 * answer, which is counted late and takes the characters. The device
 * NACKs the first try of "efgh" in time, and it is sent again. Each
 * block counts in tx once and nothing is lost.
 */
static void obmf_test_tty_shift(struct kunit *test)
{
	struct fake_step s = tty_ack;
	unsigned int sends, to, late;
	struct obmf_fake *f;
	struct tty_k *k;
	u8 buf[8];
	int i, n;

	k = tty_tx_setup(test, &f);
	tty_dflt(f, &tty_ack);
	memcpy(buf, "abcdefgh", sizeof(buf));
	s.how = FAKE_WORK;
	s.delay_ms = OBMF_DEFAULT_TIMEOUT_MS + 300;
	fake_push(f, &s);
	s = tty_nack;
	s.how = FAKE_WORK;
	s.delay_ms = 300;
	fake_push(f, &s);
	to = ch_cnt(chan(f, 1), OBMF_CH_TIMEOUTS);
	late = ch_cnt(chan(f, 1), OBMF_CH_RX_LATE);
	sends = READ_ONCE(f->sends);
	i = fake_nlog(f) - 1;
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	tty_tx_wait_ms(test, k, 4, 3 * OBMF_DEFAULT_TIMEOUT_MS);
	msleep(50);
	KUNIT_ASSERT_EQ(test, READ_ONCE(f->sends), sends + 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_RX_LATE), late + 1);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf + 4, 4), 4);
	tty_tx_wait_ms(test, k, 8, 2 * OBMF_DEFAULT_TIMEOUT_MS);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), sends + 3);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_TIMEOUTS), to + 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_RX_LATE), late + 1);
	KUNIT_EXPECT_EQ(test, tty_k_icount(test, k).tx, 8);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, 0);
	for (n = 0; n < 3; n++) {
		i = fake_find(f, i + 1, FAKE_SEND, 1, 0);
		KUNIT_ASSERT_GE(test, i, 0);
		tty_tx_check(test, &f->log[i], buf + (n ? 4 : 0), 4, n);
	}
}

/* How late the slow device below answers */
#define TTY_SLOW_MS 1500

/*
 * Two timeouts in a row: a device that answers every write TTY_SLOW_MS
 * late gets no repeat of either request, each late answer takes its
 * characters, and the second request waits as long as the first, which
 * a timeout does not lengthen; a break then waits the default. Each late
 * answer is counted late, and nothing counts as dropped.
 */
static void obmf_test_tty_wait_timeouts(struct kunit *test)
{
	static const u8 buf[] = "abcdefgh";
	struct fake_step s = tty_ack;
	unsigned int sends;
	struct obmf_fake *f;
	struct tty_k *k;
	long to, late;
	int i, j;

	k = tty_tx_setup(test, &f);
	s.how = FAKE_WORK;
	s.delay_ms = TTY_SLOW_MS;
	tty_dflt(f, &s);
	to = ch_cnt(chan(f, 1), OBMF_CH_TIMEOUTS);
	late = ch_cnt(chan(f, 1), OBMF_CH_RX_LATE);
	for (j = 0; j < 2; j++) {
		sends = READ_ONCE(f->sends);
		i = fake_nlog(f) - 1;
		KUNIT_ASSERT_EQ(test,
				k->tty->ops->write(k->tty, buf + 4 * j, 4), 4);
		tty_tx_wait_ms(test, k, 4 * (j + 1), 3 * TTY_SLOW_MS);
		msleep(50);
		KUNIT_EXPECT_EQ_MSG(test, READ_ONCE(f->sends), sends + 1,
				    "write %d", j);
		KUNIT_EXPECT_EQ_MSG(test, ch_cnt(chan(f, 1), OBMF_CH_TIMEOUTS),
				    to + j + 1, "write %d", j);
		KUNIT_EXPECT_EQ_MSG(test, ch_cnt(chan(f, 1), OBMF_CH_RX_LATE),
				    late + j + 1, "write %d", j);
		i = fake_find(f, i + 1, FAKE_SEND, 1, 0);
		KUNIT_ASSERT_GE(test, i, 0);
		KUNIT_EXPECT_EQ_MSG(test, f->log[i].timeout_ms,
				    OBMF_DEFAULT_TIMEOUT_MS + TTY_WIRE4_MS,
				    "write %d", j);
		KUNIT_EXPECT_LT(test, fake_find(f, i + 1, FAKE_SEND, 1, 0), 0);
	}

	tty_dflt(f, &tty_ack);
	i = fake_nlog(f) - 1;
	KUNIT_EXPECT_EQ(test, k->tty->ops->break_ctl(k->tty, 1), 0);
	i = fake_find(f, i + 1, FAKE_SEND, 1, 0);
	KUNIT_ASSERT_GE(test, i, 0);
	KUNIT_EXPECT_EQ(test, f->log[i].timeout_ms, OBMF_DEFAULT_TIMEOUT_MS);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_TIMEOUTS), to + 2);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, 0);
}

/*
 * Five other channels whose sends each take their whole timeout and
 * fail, as on a device that takes no data for them: the port's writes
 * go out and are answered, each with the default wait
 */
static void obmf_test_tty_wait_busy(struct kunit *test)
{
	static const int chs[] = { 2, 3, 4, 5, 6 };
	static const u8 buf[] = "abcdefgh";
	int n = ARRAY_SIZE(chs);
	struct obmf_fake *f;
	struct test_busy *b;
	struct tty_k *k;
	long to;
	int i, j;

	k = tty_tx_setup_n(test, &f, n);
	tty_dflt(f, &tty_ack);
	to = ch_cnt(chan(f, 1), OBMF_CH_TIMEOUTS);
	WRITE_ONCE(f->send_sleep_chans, GENMASK(6, 2));
	WRITE_ONCE(f->send_sleep_ret, -ETIMEDOUT);
	WRITE_ONCE(f->send_sleep_ms, OBMF_MAX_TIMEOUT_MS);
	b = test_busy_start(f, chs, n, 0);
	for (j = 0; j < 2; j++) {
		i = fake_nlog(f) - 1;
		KUNIT_ASSERT_EQ(test,
				k->tty->ops->write(k->tty, buf + 4 * j, 4), 4);
		tty_tx_wait(test, k, 4 * (j + 1));
		i = fake_find(f, i + 1, FAKE_SEND, 1, 0);
		KUNIT_ASSERT_GE(test, i, 0);
		KUNIT_EXPECT_EQ(test, f->log[i].timeout_ms,
				OBMF_DEFAULT_TIMEOUT_MS + TTY_WIRE4_MS);
	}
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_TIMEOUTS), to);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, 0);
	test_busy_end(f, b, n);
	WRITE_ONCE(f->send_sleep_ms, 0);
	WRITE_ONCE(f->send_sleep_ret, 0);
	WRITE_ONCE(f->send_sleep_chans, 0);
}

/*
 * After a timeout the writes that follow wait the default, and after
 * the port is closed and opened again too. The late answer takes the
 * characters.
 */
static void obmf_test_tty_wait_reopen(struct kunit *test)
{
	static const u8 buf[] = "abcdefgh";
	struct fake_step s = tty_ack;
	struct obmf_fake *f;
	struct tty_k *k;
	int i;

	k = tty_tx_setup(test, &f);
	tty_dflt(f, &tty_ack);
	s.how = FAKE_WORK;
	s.delay_ms = OBMF_DEFAULT_TIMEOUT_MS + 300;
	fake_push(f, &s);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	tty_tx_wait_ms(test, k, 4, 4 * OBMF_DEFAULT_TIMEOUT_MS);
	i = fake_nlog(f) - 1;
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf + 4, 4), 4);
	tty_tx_wait(test, k, 8);
	i = fake_find(f, i + 1, FAKE_SEND, 1, 0);
	KUNIT_ASSERT_GE(test, i, 0);
	KUNIT_EXPECT_EQ(test, f->log[i].timeout_ms,
			OBMF_DEFAULT_TIMEOUT_MS + TTY_WIRE4_MS);

	tty_k_reopen(test, k);
	i = fake_nlog(f) - 1;
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
	tty_tx_wait(test, k, 12);
	i = fake_find(f, i + 1, FAKE_SEND, 1, 0);
	KUNIT_ASSERT_GE(test, i, 0);
	KUNIT_EXPECT_EQ(test, f->log[i].timeout_ms,
			OBMF_DEFAULT_TIMEOUT_MS + TTY_WIRE4_MS);
	KUNIT_EXPECT_LT(test, fake_find(f, i + 1, FAKE_SEND, 1, 0), 0);
}

/* Tries the device answers with a timeout status */
#define TTY_STATUS_TRIES 8

/*
 * A device that answers every try at once with the timeout status, or
 * with the line timeout, has answered in time: every try waits as long
 * as the first, and none counts as a timeout
 */
static void obmf_test_tty_wait_status(struct kunit *test)
{
	static const u8 st[] = { OBMF_STATUS_TIMEOUT,
				 OBMF_STATUS_SERIAL_LINE_TIMEOUT };
	static const u8 buf[] = "abcd";
	struct fake_step s = tty_ack;
	unsigned int sends;
	struct obmf_fake *f;
	struct tty_k *k;
	int i, j, n;
	long to;

	k = tty_tx_setup(test, &f);
	to = ch_cnt(chan(f, 1), OBMF_CH_TIMEOUTS);
	s.plen = 0;
	for (j = 0; j < ARRAY_SIZE(st); j++) {
		s.status = st[j];
		tty_dflt(f, &s);
		sends = READ_ONCE(f->sends);
		i = fake_nlog(f) - 1;
		KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, 4), 4);
		KUNIT_ASSERT_TRUE(test,
				  fake_wait_sends(f, sends + TTY_STATUS_TRIES));
		tty_dflt(f, &tty_ack);
		tty_tx_wait(test, k, 4 * (j + 1));
		KUNIT_ASSERT_LT(test, fake_nlog(f), FAKE_LOG_LEN);
		n = 0;
		while ((i = fake_find(f, i + 1, FAKE_SEND, 1, 0)) >= 0) {
			KUNIT_EXPECT_EQ_MSG(test, f->log[i].timeout_ms,
					    OBMF_DEFAULT_TIMEOUT_MS +
						    TTY_WIRE4_MS,
					    "status %#x, try %d", st[j], n);
			n++;
		}
		KUNIT_EXPECT_GT(test, n, TTY_STATUS_TRIES);
	}
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_TIMEOUTS), to);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, 0);
}

/* A slow line, and a write that spends 2 s on it */
#define TTY_CAP_HZ 1200
#define TTY_CAP_CHARS 240
#define TTY_CAP_WIRE_MS \
	(2 * DIV_ROUND_UP(TTY_CAP_CHARS * 10 * MSEC_PER_SEC, TTY_CAP_HZ))
/*
 * Send timeouts in a row: more than the four doublings that would take
 * the default wait to OBMF_MAX_TIMEOUT_MS, so a wait that grew with
 * each try would reach the core's limit within them
 */
#define TTY_CAP_TIMEOUTS 8

/* A limit that takes the TTY_CAP_CHARS write in one request, either layout */
static const struct test_chan tty_cap_chans[] = {
	{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "uart", 247, 0, TTY_CFG_LEN },
};

/*
 * On a slow line a long write waits twice its time on the wire beyond
 * the default, within the core's limit. The transport times out the
 * first TTY_CAP_TIMEOUTS tries or more at once; every try waits as long
 * as the first, and a break then waits the default.
 */
static void obmf_test_tty_wait_slow(struct kunit *test)
{
	struct fake_step out = { .send_ret = -ETIMEDOUT };
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	unsigned int sends, n;
	u8 buf[TTY_CAP_CHARS];
	struct tty_k *k;
	long to, txe;
	int i;

	BUILD_BUG_ON(TTY_CAP_WIRE_MS != 4000);
	BUILD_BUG_ON(OBMF_DEFAULT_TIMEOUT_MS != 1000 ||
		     OBMF_MAX_TIMEOUT_MS != 10000);
	fake_layout(f, tty_cap_chans, ARRAY_SIZE(tty_cap_chans));
	tty_cfg(f, 1, TTY_CAP_HZ, 8, 1, 0);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_ASSERT_TRUE(test, tty_bound(f, 1));
	k = tty_k_get(f, 1);
	tty_k_open(test, k);
	/* More steps than the fake queues: the default times out instead */
	tty_dflt(f, &out);
	memset(buf, 'a', sizeof(buf));
	to = ch_cnt(chan(f, 1), OBMF_CH_TIMEOUTS);
	txe = ch_cnt(chan(f, 1), OBMF_CH_TX_ERRORS);
	i = fake_nlog(f) - 1;
	sends = READ_ONCE(f->sends);
	KUNIT_ASSERT_EQ(test, k->tty->ops->write(k->tty, buf, sizeof(buf)),
			sizeof(buf));
	for (n = 0; n < 250; n++) {
		if (READ_ONCE(f->sends) >= sends + TTY_CAP_TIMEOUTS)
			break;
		msleep(20);
	}
	tty_dflt(f, &tty_ack);
	tty_tx_wait(test, k, sizeof(buf));
	sends = READ_ONCE(f->sends) - sends;
	KUNIT_ASSERT_GT(test, sends, TTY_CAP_TIMEOUTS);
	for (n = 0; n < sends; n++) {
		i = fake_find(f, i + 1, FAKE_SEND, 1, 0);
		KUNIT_ASSERT_GE(test, i, 0);
		KUNIT_EXPECT_EQ_MSG(test, f->log[i].timeout_ms,
				    OBMF_DEFAULT_TIMEOUT_MS + TTY_CAP_WIRE_MS,
				    "try %u", n);
	}
	KUNIT_EXPECT_LT(test, fake_find(f, i + 1, FAKE_SEND, 1, 0), 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_TX_ERRORS),
			txe + sends - 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_TIMEOUTS), to);
	KUNIT_EXPECT_EQ(test, tty_k_cnt(k).dropped, 0);

	KUNIT_EXPECT_EQ(test, k->tty->ops->break_ctl(k->tty, 1), 0);
	i = fake_find(f, i + 1, FAKE_SEND, 1, 0);
	KUNIT_ASSERT_GE(test, i, 0);
	KUNIT_EXPECT_EQ(test, f->log[i].timeout_ms, OBMF_DEFAULT_TIMEOUT_MS);
}

/*
 * A device write with the overrun event counts overrun and
 * pushes a 0x00 with TTY_OVERRUN before its character, with no event and
 * no line from the driver
 */
static void obmf_test_tty_overrun(struct kunit *test)
{
	struct obmf_fake *f = tty_setup(test);
	struct tty_k *k = tty_k_get(f, 1);
	struct test_log *log = tty_log_start(f);
	struct tty_port *port;
	struct fake_rec *r;
	u8 c[2], fl[2];
	long ev;
	int ret;

	tty_k_open(test, k);
	port = k->tty->port;
	tty_buffer_lock_exclusive(port);
	ret = kunit_add_action_or_reset(test, tty_buf_unlock, port);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ev = er_total(f->core, OBMF_EV_NR);
	r = tty_write(f, TTY_EV_OVERRUN, 1);
	KUNIT_EXPECT_TRUE(test, tty_answer(r, 0, 1));
	KUNIT_EXPECT_EQ(test, tty_k_icount(test, k).overrun, 1);
	KUNIT_ASSERT_EQ(test, tty_held(port, c, fl, 2), 2);
	KUNIT_EXPECT_EQ(test, c[0], 0);
	KUNIT_EXPECT_EQ(test, fl[0], TTY_OVERRUN);
	KUNIT_EXPECT_EQ(test, c[1], 'a');
	KUNIT_EXPECT_EQ(test, fl[1], TTY_NORMAL);
	KUNIT_EXPECT_EQ(test, er_total(f->core, OBMF_EV_NR), ev);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, ""), 0);
	kunit_release_action(test, tty_buf_unlock, port);
}

/*
 * While the port is closed, a device write with characters is
 * NACKed with count 0 by the driver, with no event and no line
 */
static void obmf_test_tty_closed_quiet(struct kunit *test)
{
	struct obmf_fake *f = tty_setup(test);
	struct test_log *log = tty_log_start(f);
	long ev = er_total(f->core, OBMF_EV_NR);
	struct fake_rec *r;

	r = tty_write(f, 0, 4);
	KUNIT_EXPECT_TRUE(test, tty_answer(r, FAKE_SERIAL_NACK, 0));
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_DEFAULT_ANSWERS), 0);
	KUNIT_EXPECT_EQ(test, er_total(f->core, OBMF_EV_NR), ev);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, ""), 0);
}

/*
 * A serial channel whose request limit leaves no room for a character
 * gets no tty, and one with room for one gets one. Expected: "request
 * limit 3 too small" for channel 1.
 */
static void obmf_test_tty_limit(struct kunit *test)
{
	static const struct test_chan c[] = {
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "s1",
		  FAKE_LIMIT_HDR + 3, 0, TTY_CFG_LEN },
		{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "s2",
		  FAKE_LIMIT_HDR + 4, 0, TTY_CFG_LEN },
	};
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	int i;

	fake_layout(f, c, ARRAY_SIZE(c));
	for (i = 0; i < ARRAY_SIZE(c); i++)
		tty_cfg(f, i + 1, TTY_HZ, 8, 1, 0);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_EXPECT_FALSE(test, tty_bound(f, 1));
	KUNIT_EXPECT_TRUE(test, tty_bound(f, 2));
}

static struct kunit_case obmf_tty_cases[] = {
	KUNIT_CASE(obmf_test_tty_line),
	KUNIT_CASE(obmf_test_tty_flow),
	KUNIT_CASE(obmf_test_tty_full),
	KUNIT_CASE(obmf_test_tty_early),
	KUNIT_CASE(obmf_test_tty_hangup),
	KUNIT_CASE(obmf_test_tty_queue_full),
	KUNIT_CASE(obmf_test_tty_failed),
	KUNIT_CASE(obmf_test_tty_closed),
	KUNIT_CASE(obmf_test_tty_break),
	KUNIT_CASE(obmf_test_tty_break_timeout),
	KUNIT_CASE(obmf_test_tty_break_gone),
	KUNIT_CASE(obmf_test_tty_slow),
	KUNIT_CASE(obmf_test_tty_node),
	KUNIT_CASE(obmf_test_tty_tx),
	KUNIT_CASE(obmf_test_tty_longer),
	KUNIT_CASE(obmf_test_tty_tx_flush),
	KUNIT_CASE(obmf_test_tty_tx_flush_twice),
	KUNIT_CASE(obmf_test_tty_tx_flush_partial),
	KUNIT_CASE(obmf_test_tty_nack_bound),
	KUNIT_CASE_SLOW(obmf_test_tty_nack_long),
	KUNIT_CASE_SLOW(obmf_test_tty_timeout),
	KUNIT_CASE(obmf_test_tty_drop_report),
	KUNIT_CASE(obmf_test_tty_drop_gone),
	KUNIT_CASE(obmf_test_tty_debugfs),
	KUNIT_CASE(obmf_test_tty_unbind_open),
	KUNIT_CASE(obmf_test_tty_refused_room),
	KUNIT_CASE_SLOW(obmf_test_tty_refused_stop),
	KUNIT_CASE_SLOW(obmf_test_tty_close_try),
	KUNIT_CASE_SLOW(obmf_test_tty_stall),
	KUNIT_CASE_SLOW(obmf_test_tty_stall_flush),
	KUNIT_CASE_SLOW(obmf_test_tty_stall_flush_try),
	KUNIT_CASE(obmf_test_tty_backoff),
	KUNIT_CASE(obmf_test_tty_suspend),
	KUNIT_CASE(obmf_test_tty_unbind_backoff),
	KUNIT_CASE_SLOW(obmf_test_tty_unbind_silent),
	KUNIT_CASE_SLOW(obmf_test_tty_owed_forgotten),
	KUNIT_CASE_SLOW(obmf_test_tty_owed_gone),
	KUNIT_CASE_SLOW(obmf_test_tty_forget_silent),
	KUNIT_CASE_SLOW(obmf_test_tty_owed_long),
	KUNIT_CASE_SLOW(obmf_test_tty_owed_sleep),
	KUNIT_CASE(obmf_test_tty_send_timeout),
	KUNIT_CASE_SLOW(obmf_test_tty_owed_bad),
	KUNIT_CASE_SLOW(obmf_test_tty_shift),
	KUNIT_CASE_SLOW(obmf_test_tty_wait_timeouts),
	KUNIT_CASE_SLOW(obmf_test_tty_wait_busy),
	KUNIT_CASE_SLOW(obmf_test_tty_wait_reopen),
	KUNIT_CASE(obmf_test_tty_wait_status),
	KUNIT_CASE(obmf_test_tty_wait_slow),
	KUNIT_CASE(obmf_test_tty_overrun),
	KUNIT_CASE(obmf_test_tty_closed_quiet),
	KUNIT_CASE(obmf_test_tty_limit),
	{}
};

static struct kunit_suite obmf_tty_suite = {
	.name = "obmf-tty",
	.suite_init = obmf_test_fn_suite_init,
	.suite_exit = obmf_test_fn_suite_exit,
	.init = obmf_tty_test_init,
	.exit = test_log_exit,
	.test_cases = obmf_tty_cases,
};

kunit_test_suite(obmf_tty_suite);

#endif /* IS_BUILTIN(CONFIG_OBMF_TTY) */

/* The memory device driver on the fake transport; only when built in */
#if IS_BUILTIN(CONFIG_USB_OBMF_MEMDEV_HOST)

#include <linux/mtd/mtd.h>
#include <linux/mtd/partitions.h>

#define MD_SIZE SZ_4K
#define MD_RD 64

/* What channel 1's MEM_DEV_CFG (Table 87) and header declare */
/*
 * @resp_limit: MAX_RESPONSE_PAYLOAD_SIZE when not 0, else @limit too
 * @tx_msg: the transport's send size when not 0
 * @rx_msg: the transport's receive size when not 0
 *
 * The channels share one transport: @tx_msg and @rx_msg are taken from
 * the first entry only and must be 0 in the others.
 */
struct md_cfg {
	u32 caps;
	u32 size;
	u16 erase_kb;
	u16 rd;
	u16 limit;
	u32 len;
	u16 resp_limit;
	u16 tx_msg;
	u16 rx_msg;
};

static const struct md_cfg md_dflt = { 0, MD_SIZE, 1, MD_RD, 516, 16 };

/* The most memory device channels a case makes */
#define MD_CHANS 2

/*
 * Channels 1 to @n: memory devices the device consumes, off as a device
 * has them until the host switches them on, channel i + 1 named @name[i]
 * (none for NULL) and declared as @c[i]; the transport takes messages
 * of the largest limit, at least FAKE_MAX_MSG, where @c[0] sets no size
 */
static struct obmf_fake *md_create_ops(struct kunit *test,
				       const struct md_cfg *c,
				       const char *const *name, int n,
				       const struct obmf_transport_ops *ops)
{
	struct test_chan ch[MD_CHANS] = {};
	size_t max = FAKE_MAX_MSG;
	struct obmf_fake *f;
	int i;

	KUNIT_ASSERT_LE(test, n, MD_CHANS);
	for (i = 0; i < n; i++) {
		ch[i].type = OBMF_TYPE_MEMDEV;
		ch[i].role = OBMF_ROLE_CONSUMER;
		ch[i].name = name[i];
		ch[i].limit = c[i].limit;
		ch[i].resp_limit = c[i].resp_limit;
		ch[i].off = FAKE_OFF_ENABLE;
		ch[i].config_len = c[i].len;
		max = max_t(size_t, max, max(c[i].limit, c[i].resp_limit));
	}
	for (i = 1; i < n; i++) {
		KUNIT_ASSERT_EQ(test, c[i].tx_msg, 0);
		KUNIT_ASSERT_EQ(test, c[i].rx_msg, 0);
	}
	f = fake_create(test, max, 0);
	f->tp.ops = ops;
	if (c[0].tx_msg)
		f->tp.max_tx_msg = c[0].tx_msg;
	if (c[0].rx_msg)
		f->tp.max_rx_msg = c[0].rx_msg;
	fake_layout(f, ch, n);
	for (i = 0; i < n; i++) {
		struct obmf_memdev_cfg cfg = {
			.capabilities = cpu_to_le32(c[i].caps),
			.device_size = cpu_to_le32(c[i].size),
			.erase_size = cpu_to_le16(c[i].erase_kb),
			.max_read_size = cpu_to_le16(c[i].rd),
		};

		memcpy(f->mem + fake_ch_off(f, i + 1) + FAKE_CH_HDR_LEN, &cfg,
		       min_t(size_t, c[i].len, sizeof(cfg)));
	}
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	for (i = 1; i <= n; i++)
		KUNIT_ASSERT_NOT_NULL(test, chan(f, i)->fdev);
	return f;
}

static struct obmf_fake *md_create_n(struct kunit *test, const struct md_cfg *c,
				     const char *const *name, int n)
{
	return md_create_ops(test, c, name, n, &fake_ops);
}

/* Channel 1: a memory device the device consumes, "fru", as @c declares */
static struct obmf_fake *md_create(struct kunit *test, const struct md_cfg *c)
{
	static const char *const fru[] = { "fru" };

	return md_create_n(test, c, fru, 1);
}

/* Channel @nr's memory device configuration as @c declares it */
static void md_set_cfg(struct obmf_fake *f, int nr, const struct md_cfg *c)
{
	struct obmf_memdev_cfg cfg = {
		.capabilities = cpu_to_le32(c->caps),
		.device_size = cpu_to_le32(c->size),
		.erase_size = cpu_to_le16(c->erase_kb),
		.max_read_size = cpu_to_le16(c->rd),
	};

	memcpy(f->mem + fake_ch_off(f, nr) + FAKE_CH_HDR_LEN, &cfg,
	       min_t(size_t, c->len, sizeof(cfg)));
}

/* From now on, keep the log lines that contain @text, of any device */
static struct test_log *md_log_text(struct kunit *test, struct obmf_fake *f,
				    const char *text)
{
	struct test_log *log = test_log_case(test, f->tp.dev);

	scoped_guard(raw_spinlock_irqsave, &log->lock)
		strscpy(log->dev2, text);
	return log;
}

static bool md_bound_on(struct obmf_fake *f, int nr)
{
	return chan(f, nr)->fdev->adev.dev.driver;
}

static bool md_bound(struct obmf_fake *f)
{
	return md_bound_on(f, 1);
}

/* A request on channel @nr, delivered; its answer */
static struct fake_rec *md_req_on(struct obmf_fake *f, int nr, u8 cmd, u32 addr,
				  u16 size)
{
	u8 req[7];

	fake_inject(f, nr, 0, req, memdev_read_req(req, cmd, addr, size));
	flush_workqueue(f->core->wq);
	return last_answer(f, nr);
}

/* A request on channel 1, delivered; its answer */
static struct fake_rec *md_req(struct obmf_fake *f, u8 cmd, u32 addr, u16 size)
{
	return md_req_on(f, 1, cmd, addr, size);
}

static u8 md_status(const struct fake_rec *r)
{
	return r->msg[1] & OBMF_HDR_STATUS;
}

static u16 md_len(const struct fake_rec *r)
{
	return get_unaligned_le16(r->msg + 2);
}

/* Channel @nr's MTD device while the driver is bound */
static struct mtd_info *md_mtd_on(struct obmf_fake *f, int nr)
{
	return obmf_memdev_host_kunit_mtd(chan(f, nr)->fdev);
}

/* Channel 1's MTD device while the driver is bound */
static struct mtd_info *md_mtd(struct obmf_fake *f)
{
	return md_mtd_on(f, 1);
}

/*
 * A read or write of channel @nr's MTD device, as user space's; bytes or
 * an errno
 */
static ssize_t md_rw_on(struct obmf_fake *f, int nr, bool write, void *buf,
			loff_t off, size_t n)
{
	struct mtd_info *mtd = md_mtd_on(f, nr);
	size_t done = 0;
	int ret;

	if (!mtd)
		return -ENODEV;
	if (write)
		ret = mtd_write(mtd, off, n, &done, buf);
	else
		ret = mtd_read(mtd, off, n, &done, buf);
	return ret ?: done;
}

/* The same, of channel 1's MTD device */
static ssize_t md_rw(struct obmf_fake *f, bool write, void *buf, loff_t off,
		     size_t n)
{
	return md_rw_on(f, 1, write, buf, off, n);
}

/* A writer of channel @nr's MTD device closes it */
static void md_close_on(struct obmf_fake *f, int nr)
{
	mtd_sync(md_mtd_on(f, nr));
}

/*
 * A whole image for channel @nr: @head at its start, @val in the rest,
 * written and closed, so committed
 */
static void md_load_on(struct obmf_fake *f, int nr, const void *head,
		       size_t len, u8 val)
{
	struct mtd_info *mtd = md_mtd_on(f, nr);
	u8 *img;

	KUNIT_ASSERT_NOT_NULL(f->test, mtd);
	img = kunit_kmalloc(f->test, mtd->size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(f->test, img);
	memset(img, val, mtd->size);
	if (len)
		memcpy(img, head, len);
	KUNIT_ASSERT_EQ(f->test, md_rw_on(f, nr, true, img, 0, mtd->size),
			mtd->size);
	md_close_on(f, nr);
	kunit_kfree(f->test, img);
}

/*
 * Whether the device has channel @nr on: its CHANNEL_ENABLE as the host
 * last wrote it in the 1.0.0 layout, its CHANNEL_ENABLED in
 * Errata 1 (3 Dec 2026)
 */
static bool md_enabled(struct obmf_fake *f, int nr)
{
	guard(spinlock_irqsave)(&f->lock);
	if (!IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		return fake_enabled(f, nr);
	return f->mem[fake_ch_off(f, nr) + FAKE_CH_CONTROL] &
	       OBMF_CH_CONTROL_ENABLE;
}

/*
 * OBMF-ICP 1.0.0, 5.15.2, Table 87: a configuration the driver cannot
 * serve fails its probe, so the channel is not switched on: too short,
 * ERASE_SIZE 0 or not a power of two, DEVICE_SIZE 0 or not a multiple of
 * ERASE_SIZE, MAX_READ_SIZE 0, DEVICE_SIZE above the driver's 1 MiB. One
 * without the reserved bytes, and one that declares the memory
 * writeable (served read only, with the warning "memory declared
 * writeable, served read only"), bind, and stay off: no image yet.
 */
static void obmf_test_md_cfg_refused(struct kunit *test)
{
	static const struct {
		struct md_cfg c;
		const char *what;
	} bad[] = {
		{ { 0, MD_SIZE, 1, MD_RD, 516, 13 }, "short" },
		{ { 0, MD_SIZE, 0, MD_RD, 516, 16 }, "erase 0" },
		{ { 0, 3 * SZ_1K, 3, MD_RD, 516, 16 }, "erase 3 KB" },
		{ { 0, 0, 1, MD_RD, 516, 16 }, "size 0" },
		{ { 0, 3 * SZ_1K, 2, MD_RD, 516, 16 }, "size not a multiple" },
		{ { 0, MD_SIZE, 1, 0, 516, 16 }, "read size 0" },
		{ { 0, 2 * SZ_1M, 1, MD_RD, 516, 16 }, "size above 1 MiB" },
	};
	static const struct md_cfg ok[] = {
		{ 0, MD_SIZE, 1, MD_RD, 516, 14 },
		{ OBMF_MEMDEV_CAP_WRITEABLE, SZ_1M, 64, MD_RD, 516, 16 },
	};
	static const char wr[] = "memory declared writeable, served read only";
	struct test_log *log = NULL;
	struct obmf_fake *f;
	struct fake_rec *r;
	int i;

	for (i = 0; i < ARRAY_SIZE(bad); i++) {
		f = md_create(test, &bad[i].c);
		KUNIT_EXPECT_FALSE_MSG(test, md_bound(f), "%s", bad[i].what);
		KUNIT_EXPECT_EQ_MSG(test, ch0_writes(f), 0, "%s", bad[i].what);
		fake_unbind(f);
	}
	for (i = 0; i < ARRAY_SIZE(ok); i++) {
		f = md_create(test, &ok[i]);
		KUNIT_EXPECT_TRUE_MSG(test, md_bound(f), "config %d", i);
		KUNIT_EXPECT_EQ_MSG(test, ch0_writes(f), 0, "config %d", i);
		r = md_req(f, OBMF_MEMDEV_WRITE, 0, 4);
		KUNIT_EXPECT_EQ(test, md_status(r),
				OBMF_STATUS_MEMDEV_WRITE_PROTECTED);
		fake_unbind(f);
		/* from the second on, which declares the memory writeable */
		if (!log)
			log = md_log_text(test, f, wr);
	}
	KUNIT_EXPECT_EQ(test, test_log_wait(test, log, wr, 1, 1000), 1);
}

/*
 * Until an image is committed after the driver binds, the channel stays
 * off, and a read the image could answer gets busy (0x03) with no
 * payload, counted; the MTD device reads 0xff. A write of part of the
 * image, closed, commits nothing. The whole image written and closed is
 * committed, and the channel switched on: a read gets Data Size bytes,
 * 0xff where written so, up to the last byte. A new binding starts with
 * a new image, off and busy again; reads and writes past the end are
 * refused.
 */
static void obmf_test_md_not_ready_then_data(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct obmf_channel *ch = chan(f, 1);
	struct device *dev = &ch->fdev->adev.dev;
	u8 buf[64], pat[16], head[32];
	struct fake_rec *r;
	int i;

	KUNIT_ASSERT_TRUE(test, md_bound(f));
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 0);
	KUNIT_EXPECT_FALSE(test, md_enabled(f, 1));
	r = md_req(f, OBMF_MEMDEV_READ, 0, 16);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_BUSY);
	KUNIT_EXPECT_EQ(test, md_len(r), 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_MEMDEV_NOT_READY), 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_MEMDEV_REFUSED), 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS), 0);

	memset(buf, 0, sizeof(buf));
	KUNIT_EXPECT_EQ(test, md_rw(f, false, buf, 0, sizeof(buf)), 64);
	KUNIT_EXPECT_NULL(test, memchr_inv(buf, 0xff, sizeof(buf)));
	r = md_req(f, OBMF_MEMDEV_READ, 0, 16);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_BUSY);

	for (i = 0; i < sizeof(pat); i++)
		pat[i] = 0xa0 + i;
	KUNIT_EXPECT_EQ(test, md_rw(f, true, pat, 0x10, sizeof(pat)), 16);
	md_close_on(f, 1);
	KUNIT_EXPECT_FALSE(test, md_enabled(f, 1));
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 0);
	r = md_req(f, OBMF_MEMDEV_READ, 0, 16);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_BUSY);
	memset(head, 0xff, 16);
	memcpy(head + 16, pat, sizeof(pat));
	md_load_on(f, 1, head, sizeof(head), 0xff);
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 1);
	r = md_req(f, OBMF_MEMDEV_READ, 0, 32);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	KUNIT_ASSERT_EQ(test, md_len(r), 32);
	KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 4, 0xff, 16));
	KUNIT_EXPECT_EQ(test, memcmp(r->msg + 20, pat, sizeof(pat)), 0);
	r = md_req(f, OBMF_MEMDEV_READ, MD_SIZE - 4, 4);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_EQ(test, md_len(r), 4);
	KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 4, 0xff, 4));
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_MEMDEV_NOT_READY), 3);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TX_ANSWERS), 5);

	device_release_driver(dev);
	KUNIT_EXPECT_FALSE(test, md_enabled(f, 1));
	KUNIT_ASSERT_EQ(test, device_attach(dev), 1);
	KUNIT_EXPECT_FALSE(test, md_enabled(f, 1));
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 2);
	r = md_req(f, OBMF_MEMDEV_READ, 0x10, 16);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_BUSY);
	KUNIT_EXPECT_EQ(test, md_rw(f, false, buf, 0x10, 16), 16);
	KUNIT_EXPECT_NULL(test, memchr_inv(buf, 0xff, 16));
	/* the MTD core keeps to the size, a write too */
	KUNIT_EXPECT_EQ(test, md_rw(f, false, buf, MD_SIZE - 8, 16), -EINVAL);
	KUNIT_EXPECT_EQ(test, md_rw(f, true, buf, MD_SIZE - 8, 16), -EINVAL);
	r = md_req(f, OBMF_MEMDEV_READ, 0x10, 16);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_BUSY);
}

/*
 * Data Size 0 or above MAX_READ_SIZE: 0x41; an address range past
 * DEVICE_SIZE, the u32 wrap included: 0x40 (Table 60); no payload, no
 * partial read; each counted and warned. A channel whose answer limit
 * is below MAX_READ_SIZE serves up to its answer limit.
 */
static void obmf_test_md_sizes(struct kunit *test)
{
	static const struct {
		u32 addr;
		u16 size;
		u8 status;
	} t[] = {
		{ 0, 0, OBMF_STATUS_MEMDEV_SIZE_UNSUPPORTED },
		{ 0, MD_RD + 1, OBMF_STATUS_MEMDEV_SIZE_UNSUPPORTED },
		{ MD_SIZE, 1, OBMF_STATUS_MEMDEV_ACCESS_DENIED },
		{ MD_SIZE - 4, 8, OBMF_STATUS_MEMDEV_ACCESS_DENIED },
		{ 0xfffffff0, 32, OBMF_STATUS_MEMDEV_ACCESS_DENIED },
		{ 0xffffffff, 1, OBMF_STATUS_MEMDEV_ACCESS_DENIED },
		{ 0, MD_RD, OBMF_STATUS_SUCCESS },
		{ MD_SIZE - MD_RD, MD_RD, OBMF_STATUS_SUCCESS },
	};
	struct md_cfg cut = md_dflt;
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct test_log *log;
	struct fake_rec *r;
	u8 one = 0x5a;
	int i;

	md_load_on(f, 1, &one, 1, 0xff);
	for (i = 0; i < ARRAY_SIZE(t); i++) {
		r = md_req(f, OBMF_MEMDEV_READ, t[i].addr, t[i].size);
		KUNIT_EXPECT_EQ_MSG(test, md_status(r), t[i].status, "row %d",
				    i);
		KUNIT_EXPECT_EQ_MSG(test, md_len(r),
				    t[i].status ? 0 : t[i].size, "row %d", i);
	}
	KUNIT_EXPECT_EQ(test, r->msg[4 + MD_RD - 1], 0xff);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_MEMDEV_REFUSED), 6);

	/*
	 * a request limit that allows 64-byte reads (68 in the 1.0.0 layout,
	 * which counts the header; 64 in Errata 1), below 128
	 */
	cut.rd = 128;
	cut.limit = FAKE_LIMIT_HDR + 64;
	log = md_log_text(test, f,
			  "reads limited to 64 bytes, MAX_READ_SIZE 128");
	f = md_create(test, &cut);
	KUNIT_ASSERT_TRUE(test, md_bound(f));
	KUNIT_EXPECT_EQ(test,
			test_log_wait(test, log, "reads limited", 1, 1000), 1);
	md_load_on(f, 1, &one, 1, 0xff);
	r = md_req(f, OBMF_MEMDEV_READ, 0, 65);
	KUNIT_EXPECT_EQ(test, md_status(r),
			OBMF_STATUS_MEMDEV_SIZE_UNSUPPORTED);
	r = md_req(f, OBMF_MEMDEV_READ, 0, 64);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_EQ(test, md_len(r), 64);
	KUNIT_EXPECT_EQ(test, r->msg[4], 0x5a);
}

/*
 * At the largest message: a channel limit of OBMF_MAX_MSG, 4096 bytes and
 * the header, and MAX_READ_SIZE 4096 bind without the "reads limited"
 * warning. A 4096-byte read is answered in full, in one message of
 * OBMF_MAX_MSG bytes; a 4097-byte read gets 0x41 (Table 60).
 */
static void obmf_test_md_max_read(struct kunit *test)
{
	static const struct md_cfg max = {
		0, SZ_8K, 1, OBMF_MAX_PAYLOAD, OBMF_MAX_MSG, 16
	};
	struct device *dev = kunit_device_register(test, "obmf-md-max");
	struct test_log *log;
	struct obmf_fake *f;
	struct fake_rec *r;
	u8 *img;
	int i;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	img = kunit_kmalloc(test, SZ_4K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, img);
	for (i = 0; i < SZ_4K; i++)
		img[i] = i ^ (i >> 8);
	log = test_log_case(test, dev);
	scoped_guard(raw_spinlock_irqsave, &log->lock)
		strscpy(log->dev2, "reads limited");
	f = md_create(test, &max);
	KUNIT_ASSERT_TRUE(test, md_bound(f));
	KUNIT_EXPECT_EQ(test, chan(f, 1)->info.max_answer, OBMF_MAX_PAYLOAD);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "reads limited"), 0);
	md_load_on(f, 1, img, SZ_4K, 0xff);

	r = md_req(f, OBMF_MEMDEV_READ, 0, OBMF_MAX_PAYLOAD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_EQ(test, md_len(r), OBMF_MAX_PAYLOAD);
	KUNIT_EXPECT_EQ(test, r->len, OBMF_MAX_MSG);
	KUNIT_EXPECT_EQ(test,
			memcmp(r->msg + OBMF_HDR_LEN, img,
			       FAKE_KEEP - OBMF_HDR_LEN),
			0);
	r = md_req(f, OBMF_MEMDEV_READ, SZ_4K, OBMF_MAX_PAYLOAD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_EQ(test, r->len, OBMF_MAX_MSG);
	KUNIT_EXPECT_EQ(test, r->msg[OBMF_HDR_LEN], 0xff);
	r = md_req(f, OBMF_MEMDEV_READ, 0, OBMF_MAX_PAYLOAD + 1);
	KUNIT_EXPECT_EQ(test, md_status(r),
			OBMF_STATUS_MEMDEV_SIZE_UNSUPPORTED);
	KUNIT_EXPECT_EQ(test, md_len(r), 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_MEMDEV_REFUSED), 1);
}

/*
 * A read's answer is a Response: MAX_RESPONSE_PAYLOAD_SIZE, cut to what
 * the transport sends, cuts MAX_READ_SIZE, whatever
 * MAX_REQUEST_PAYLOAD_SIZE (Table 65). Rows: a response limit that
 * allows 64-byte reads (68 in the 1.0.0 layout, whose limits are read as
 * counting the message header; 64 in Errata 1) and a request limit of
 * 200: reads limited to 64, warned; a response limit of 200 and a request
 * limit of 68: reads of MAX_READ_SIZE, 128, served whole, no warning;
 * limits of 200 and a send size of 68 bytes: reads limited to 64, warned;
 * limits of 200 and a receive size of 68 bytes: reads of 128 served
 * whole, no warning, as an answer does not pass through the receive size.
 * One byte more gets 0x41 (Table 60).
 */
static void obmf_test_md_resp_limit(struct kunit *test)
{
	static const struct {
		u16 req;
		u16 resp;
		u16 tx_msg;
		u16 rx_msg;
		u16 rd_max;
		/* "reads limited" lines so far */
		int lines;
	} t[] = {
		{ 200, FAKE_LIMIT_HDR + 64, 0, 0, 64, 1 },
		{ 68, 200, 0, 0, 128, 1 },
		{ 200, 200, 68, 0, 64, 2 },
		{ 200, 200, 0, 68, 128, 2 },
	};
	static const char warn[] =
		"reads limited to 64 bytes, MAX_READ_SIZE 128";
	struct device *dev = kunit_device_register(test, "obmf-md-resp");
	struct md_cfg c = md_dflt;
	struct test_log *log;
	struct obmf_fake *f;
	struct fake_rec *r;
	u8 one = 0x5a;
	int i;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	log = test_log_case(test, dev);
	scoped_guard(raw_spinlock_irqsave, &log->lock)
		strscpy(log->dev2, "reads limited");
	for (i = 0; i < ARRAY_SIZE(t); i++) {
		c.rd = 128;
		c.limit = t[i].req;
		c.resp_limit = t[i].resp;
		c.tx_msg = t[i].tx_msg;
		c.rx_msg = t[i].rx_msg;
		f = md_create(test, &c);
		KUNIT_ASSERT_TRUE(test, md_bound(f));
		KUNIT_EXPECT_EQ_MSG(test,
				    test_log_wait(test, log, "reads limited",
						  t[i].lines, 1000),
				    t[i].lines, "row %d", i);
		md_load_on(f, 1, &one, 1, 0xff);
		r = md_req(f, OBMF_MEMDEV_READ, 0, t[i].rd_max + 1);
		KUNIT_EXPECT_EQ_MSG(test, md_status(r),
				    OBMF_STATUS_MEMDEV_SIZE_UNSUPPORTED,
				    "row %d", i);
		r = md_req(f, OBMF_MEMDEV_READ, 0, t[i].rd_max);
		KUNIT_EXPECT_EQ_MSG(test, md_status(r), OBMF_STATUS_SUCCESS,
				    "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, md_len(r), t[i].rd_max, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, r->msg[OBMF_HDR_LEN], 0x5a, "row %d",
				    i);
	}
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, warn), 2);
}

/*
 * The memory is read only on the wire: Write and Erase get 0x43 (Table
 * 87, WRITEABLE 0) and change nothing, the reserved command 3 gets 0x01
 * (Table 61); the reserved bits 7:2 of the command byte are masked. No
 * answer carries a payload but a read's.
 */
static void obmf_test_md_commands(struct kunit *test)
{
	static const struct {
		u8 cmd;
		u8 status;
	} t[] = {
		{ OBMF_MEMDEV_WRITE, OBMF_STATUS_MEMDEV_WRITE_PROTECTED },
		{ OBMF_MEMDEV_ERASE, OBMF_STATUS_MEMDEV_WRITE_PROTECTED },
		{ 3, OBMF_STATUS_INVALID },
		{ 0xfc, OBMF_STATUS_SUCCESS },
		{ 0xfd, OBMF_STATUS_MEMDEV_WRITE_PROTECTED },
		{ 0xff, OBMF_STATUS_INVALID },
	};
	struct obmf_fake *f = md_create(test, &md_dflt);
	u8 wr[11], buf[4];
	struct fake_rec *r;
	int i;

	md_load_on(f, 1, (u8[]){ 1, 2, 3, 4 }, 4, 0xff);
	for (i = 0; i < ARRAY_SIZE(t); i++) {
		r = md_req(f, t[i].cmd, 0, 4);
		KUNIT_EXPECT_EQ_MSG(test, md_status(r), t[i].status,
				    "command %#x", t[i].cmd);
		KUNIT_EXPECT_EQ_MSG(test, md_len(r), t[i].status ? 0 : 4,
				    "command %#x", t[i].cmd);
	}
	/* a Write with its data */
	memdev_read_req(wr, OBMF_MEMDEV_WRITE, 0, 4);
	memset(wr + 7, 0xee, 4);
	fake_inject(f, 1, 0, wr, sizeof(wr));
	flush_workqueue(f->core->wq);
	r = last_answer(f, 1);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_MEMDEV_WRITE_PROTECTED);
	KUNIT_EXPECT_EQ(test, md_rw(f, false, buf, 0, 4), 4);
	KUNIT_EXPECT_EQ(test, memcmp(buf, (u8[]){ 1, 2, 3, 4 }, 4), 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_MEMDEV_REFUSED), 6);
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_RX_MALFORMED), 0);
}

/*
 * A device that polls before user space loads the image: each read is
 * answered busy and counted, logged at debug level only and with no rate
 * limit, so 20 of them and one more past a rate limit's interval leave no
 * line of the device and no "callbacks suppressed" line
 */
static void obmf_test_md_not_ready_quiet(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct device *dev = &chan(f, 1)->fdev->adev.dev;
	struct test_log *log = test_log_case(test, dev);
	struct fake_rec *r;
	int i, busy = 0;

	scoped_guard(raw_spinlock_irqsave, &log->lock)
		strscpy(log->dev2, "callbacks suppressed");
	for (i = 0; i < 20; i++) {
		r = md_req(f, OBMF_MEMDEV_READ, 0, 16);
		busy += md_status(r) == OBMF_STATUS_BUSY;
	}
	msleep(jiffies_to_msecs(DEFAULT_RATELIMIT_INTERVAL) + 200);
	r = md_req(f, OBMF_MEMDEV_READ, 0, 16);
	busy += md_status(r) == OBMF_STATUS_BUSY;
	KUNIT_EXPECT_EQ(test, busy, 21);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_MEMDEV_NOT_READY), 21);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "callbacks suppressed"),
			0);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, ""), 0);
}

/*
 * Reads queued when the driver unbinds: each gets one answer, its data
 * or, once unpublished, the default busy; the channel is switched off
 * once, and the image goes only after the last read of it (KASAN)
 */
static void obmf_test_md_unbind_reads(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct device *dev = &chan(f, 1)->fdev->adev.dev;
	u8 req[7], one = 0x5a;
	int i, ok, busy;

	md_load_on(f, 1, &one, 1, 0xff);
	memdev_read_req(req, OBMF_MEMDEV_READ, 0, MD_RD);
	for (i = 0; i < 8; i++)
		fake_inject(f, 1, 0, req, sizeof(req));
	device_release_driver(dev);
	flush_workqueue(f->core->wq);
	ok = answers_with(f, 1, OBMF_STATUS_SUCCESS);
	busy = answers_with(f, 1, OBMF_STATUS_BUSY);
	KUNIT_EXPECT_EQ(test, ok + busy, 8);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 1, 1), 8);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 2);
	KUNIT_EXPECT_NULL(test, dev->driver);
}

/*
 * An MTD device named @name is registered; the first in index order, as
 * a lookup by name finds it, is @mtd if given
 */
static bool md_registered(struct kunit *test, const char *name,
			  struct mtd_info *mtd)
{
	struct mtd_info *m = get_mtd_device_nm(name);

	if (IS_ERR(m))
		return false;
	if (mtd)
		KUNIT_EXPECT_PTR_EQ(test, m, mtd);
	put_mtd_device(m);
	return true;
}

/*
 * One RAM-backed MTD device per channel while the driver is bound:
 * MTD_RAM, MTD_CAP_RAM, DEVICE_SIZE and ERASE_SIZE of the binding's
 * configuration, named by the channel, the function device its parent
 */
static void obmf_test_md_mtd(struct kunit *test)
{
	static const struct md_cfg big = { 0, SZ_1M, 64, MD_RD, 516, 16 };
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct device *dev = &chan(f, 1)->fdev->adev.dev;
	struct mtd_info *mtd = md_mtd(f);

	KUNIT_ASSERT_TRUE(test, md_bound(f));
	KUNIT_ASSERT_NOT_NULL(test, mtd);
	KUNIT_EXPECT_EQ(test, mtd->type, MTD_RAM);
	KUNIT_EXPECT_EQ(test, mtd->flags, MTD_CAP_RAM);
	KUNIT_EXPECT_EQ(test, mtd->size, MD_SIZE);
	KUNIT_EXPECT_EQ(test, mtd->erasesize, SZ_1K);
	KUNIT_EXPECT_EQ(test, mtd->writesize, 1);
	KUNIT_EXPECT_STREQ(test, mtd->name, "fru");
	KUNIT_EXPECT_PTR_EQ(test, mtd->dev.parent, dev);
	KUNIT_EXPECT_TRUE(test, md_registered(test, "fru", mtd));
	device_release_driver(dev);
	KUNIT_EXPECT_FALSE(test, md_registered(test, "fru", NULL));
	KUNIT_ASSERT_EQ(test, device_attach(dev), 1);
	KUNIT_EXPECT_TRUE(test, md_registered(test, "fru", md_mtd(f)));
	fake_unbind(f);

	f = md_create(test, &big);
	KUNIT_ASSERT_TRUE(test, md_bound(f));
	mtd = md_mtd(f);
	KUNIT_EXPECT_EQ(test, mtd->size, SZ_1M);
	KUNIT_EXPECT_EQ(test, mtd->erasesize, SZ_64K);
	KUNIT_EXPECT_TRUE(test, md_registered(test, "fru", mtd));
}

/*
 * An erase fills whole erase blocks of the MTD device with 0xff, as
 * flash; a misaligned one is refused. Erased is not written: an erase of
 * the whole device, closed, commits nothing, and the channel stays off.
 * Over a committed image, an erased block reads 0xff on the MTD device
 * while the device is still served the image; closed, it commits
 * nothing, as part of the image is not written again.
 */
static void obmf_test_md_erase(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct erase_info ei = { .addr = 0, .len = MD_SIZE };
	struct mtd_info *mtd = md_mtd(f);
	struct fake_rec *r;
	u8 *img;

	KUNIT_ASSERT_NOT_NULL(test, mtd);
	img = kunit_kmalloc(test, 2 * SZ_1K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, img);
	KUNIT_EXPECT_EQ(test, mtd_erase(mtd, &ei), 0);
	md_close_on(f, 1);
	KUNIT_EXPECT_FALSE(test, md_enabled(f, 1));
	r = md_req(f, OBMF_MEMDEV_READ, 0, 16);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_BUSY);

	md_load_on(f, 1, NULL, 0, 0x3c);
	ei.addr = SZ_1K;
	ei.len = SZ_1K;
	KUNIT_EXPECT_EQ(test, mtd_erase(mtd, &ei), 0);
	KUNIT_EXPECT_EQ(test, md_rw(f, false, img, SZ_1K - 32, 64), 64);
	KUNIT_EXPECT_NULL(test, memchr_inv(img, 0x3c, 32));
	KUNIT_EXPECT_NULL(test, memchr_inv(img + 32, 0xff, 32));
	md_close_on(f, 1);
	r = md_req(f, OBMF_MEMDEV_READ, SZ_1K - 32, 64);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	KUNIT_ASSERT_EQ(test, md_len(r), 64);
	KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 4, 0x3c, 64));
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 1);

	ei.addr = 512;
	KUNIT_EXPECT_EQ(test, mtd_erase(mtd, &ei), -EINVAL);
	ei.addr = MD_SIZE - SZ_1K;
	ei.len = 2 * SZ_1K;
	KUNIT_EXPECT_EQ(test, mtd_erase(mtd, &ei), -EINVAL);
	KUNIT_EXPECT_EQ(test, md_rw(f, false, img, 0, 4), 4);
	KUNIT_EXPECT_NULL(test, memchr_inv(img, 0x3c, 4));
}

static int md_child(struct device *dev, void *data)
{
	int *n = data;

	if (dev->type && !strcmp(dev->type->name, "mtd"))
		(*n)++;
	return 0;
}

/* The MTD devices under @dev, as user space finds them under it */
static int md_children(struct device *dev)
{
	int n = 0;

	device_for_each_child(dev, &n, md_child);
	return n;
}

/*
 * Unbound while a user holds the MTD device and the device reads: each
 * read gets one answer; the user's reads and writes fail with -ENODEV,
 * and the last put frees the image (KASAN). Without
 * CONFIG_MTD_PARTITIONED_MASTER the held device is unregistered at once;
 * with it, it stays under the function device and its name until the
 * last put, beside the new one once the driver binds again.
 */
static void obmf_test_md_mtd_held(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct device *dev = &chan(f, 1)->fdev->adev.dev;
	bool pm = IS_ENABLED(CONFIG_MTD_PARTITIONED_MASTER);
	struct mtd_info *mtd;
	u8 req[7], buf[4] = { 1, 2, 3, 4 };
	size_t done = 0;
	int i;

	mtd = get_mtd_device(md_mtd(f), -1);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mtd);
	KUNIT_ASSERT_EQ(test, md_rw(f, true, buf, 0, 4), 4);
	KUNIT_EXPECT_EQ(test, md_children(dev), 1);
	memdev_read_req(req, OBMF_MEMDEV_READ, 0, MD_RD);
	for (i = 0; i < 8; i++)
		fake_inject(f, 1, 0, req, sizeof(req));
	device_release_driver(dev);
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test,
			answers_with(f, 1, OBMF_STATUS_SUCCESS) +
				answers_with(f, 1, OBMF_STATUS_BUSY),
			8);
	KUNIT_EXPECT_EQ(test, md_registered(test, "fru", mtd), pm);
	KUNIT_EXPECT_EQ(test, md_children(dev), pm ? 1 : 0);
	KUNIT_EXPECT_EQ(test, mtd_read(mtd, 0, 4, &done, buf), -ENODEV);
	KUNIT_EXPECT_EQ(test, mtd_write(mtd, 0, 4, &done, buf), -ENODEV);
	KUNIT_EXPECT_EQ(test, done, 0);

	/* Bound again while held: the new device serves, the old one not */
	KUNIT_ASSERT_EQ(test, device_attach(dev), 1);
	KUNIT_EXPECT_EQ(test, md_children(dev), pm ? 2 : 1);
	KUNIT_EXPECT_EQ(test, md_rw(f, true, buf, 0, 4), 4);
	KUNIT_EXPECT_EQ(test, mtd_read(mtd, 0, 4, &done, buf), -ENODEV);

	/* The last put: only the new one is left */
	put_mtd_device(mtd);
	KUNIT_EXPECT_EQ(test, md_children(dev), 1);
	KUNIT_EXPECT_TRUE(test, md_registered(test, "fru", md_mtd(f)));
}

/*
 * A partition of the MTD device, opened as /dev/mtdN would be: the image
 * is held through the master, whatever the core passes; a write through
 * the partition lands at its offset
 */
static void obmf_test_md_partition(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct mtd_info *mtd = md_mtd(f), *p;
	u8 buf[4] = { 1, 2, 3, 4 }, img[4] = {};
	size_t done = 0;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, mtd);
	ret = mtd_add_partition(mtd, "obmf_test_md_part", SZ_1K, SZ_1K);
	KUNIT_ASSERT_EQ(test, ret, 0);
	p = list_first_entry(&mtd->partitions, struct mtd_info, part.node);
	KUNIT_ASSERT_STREQ(test, p->name, "obmf_test_md_part");
	KUNIT_ASSERT_EQ(test, __get_mtd_device(p), 0);
	KUNIT_EXPECT_EQ(test, mtd_write(p, 0, 4, &done, buf), 0);
	__put_mtd_device(p);
	KUNIT_EXPECT_EQ(test, md_rw(f, false, img, SZ_1K, 4), 4);
	KUNIT_EXPECT_MEMEQ(test, img, buf, 4);
}

/*
 * The MTD device not registered: the probe fails, the channel is not
 * switched on again, and the image is freed (KASAN). The probe runs in
 * the case's thread, which the stand-in needs.
 */
static void obmf_test_md_mtd_fails(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct device *dev = &chan(f, 1)->fdev->adev.dev;
	int writes;

	KUNIT_ASSERT_TRUE(test, md_bound(f));
	device_release_driver(dev);
	writes = ch0_writes(f);
	obmf_memdev_host_kunit_register_fails(test);
	KUNIT_EXPECT_LE(test, device_attach(dev), 0);
	KUNIT_EXPECT_FALSE(test, md_bound(f));
	KUNIT_EXPECT_NULL(test, md_mtd(f));
	KUNIT_EXPECT_EQ(test, ch0_writes(f), writes);
	KUNIT_EXPECT_EQ(test, md_children(dev), 0);
}

/* Two channels the device consumes: 4 KiB "fru" and 8 KiB "cart" */
static const struct md_cfg md_two[] = {
	{ 0, MD_SIZE, 1, MD_RD, 516, 16 },
	{ 0, 2 * MD_SIZE, 2, MD_RD, 516, 16 },
};

static const char *const md_two_names[] = { "fru", "cart" };

/*
 * Commit an image of @val for channel @nr, which switches the channel on,
 * and check a read of it on the wire
 */
static void md_fill(struct kunit *test, struct obmf_fake *f, int nr, u8 val)
{
	struct fake_rec *r;

	md_load_on(f, nr, NULL, 0, val);
	KUNIT_EXPECT_TRUE_MSG(test, md_enabled(f, nr), "ch%d", nr);
	r = md_req_on(f, nr, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_EQ_MSG(test, md_status(r), OBMF_STATUS_SUCCESS, "ch%d",
			    nr);
	KUNIT_ASSERT_EQ_MSG(test, md_len(r), MD_RD, "ch%d", nr);
	KUNIT_EXPECT_NULL_MSG(test, memchr_inv(r->msg + 4, val, MD_RD), "ch%d",
			      nr);
}

/*
 * Two memory device channels the device consumes, of two sizes: each has
 * its own function device, with its channel name and number, off until
 * its image is committed, and its own MTD device of its own size under
 * it; the device's reads on each channel are answered from that
 * channel's image only, and a range only the larger image has is refused
 * on the smaller one
 */
static void obmf_test_md_two_chans(struct kunit *test)
{
	struct obmf_fake *f = md_create_n(test, md_two, md_two_names, 2);
	struct mtd_info *mtd[2];
	struct fake_rec *r;
	int i;

	for (i = 0; i < 2; i++) {
		struct device *dev = &chan(f, i + 1)->fdev->adev.dev;
		char name[8], nr[8];

		KUNIT_ASSERT_TRUE_MSG(test, md_bound_on(f, i + 1), "ch%d",
				      i + 1);
		KUNIT_EXPECT_FALSE_MSG(test, md_enabled(f, i + 1), "ch%d",
				       i + 1);
		snprintf(name, sizeof(name), "%s\n", md_two_names[i]);
		snprintf(nr, sizeof(nr), "%d\n", i + 1);
		sysfs_check(test, dev, dev->groups, "name", name);
		sysfs_check(test, dev, dev->groups, "channel", nr);
		KUNIT_EXPECT_EQ(test, md_children(dev), 1);
		mtd[i] = md_mtd_on(f, i + 1);
		KUNIT_ASSERT_NOT_NULL(test, mtd[i]);
		KUNIT_EXPECT_PTR_EQ(test, mtd[i]->dev.parent, dev);
		KUNIT_EXPECT_EQ(test, mtd[i]->size, md_two[i].size);
		KUNIT_EXPECT_EQ(test, mtd[i]->erasesize,
				md_two[i].erase_kb * SZ_1K);
	}
	KUNIT_EXPECT_PTR_NE(test, mtd[0], mtd[1]);

	md_fill(test, f, 1, 0xa1);
	md_fill(test, f, 2, 0xb2);
	md_fill(test, f, 1, 0xc3);
	r = md_req_on(f, 2, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 4, 0xb2, MD_RD));
	r = md_req_on(f, 2, OBMF_MEMDEV_READ, MD_SIZE, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 4, 0xb2, MD_RD));
	r = md_req_on(f, 1, OBMF_MEMDEV_READ, MD_SIZE, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_MEMDEV_ACCESS_DENIED);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_MEMDEV_NOT_READY), 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_MEMDEV_REFUSED), 1);
}

/*
 * Channel 1's driver unbound and bound again while the device reads
 * channel 2: every read of channel 2 is answered from its image, its
 * driver, MTD device and CHANNEL_ENABLE stay; channel 1 alone is
 * switched off, answered busy by default, and comes back off, with a new
 * MTD device whose image is not committed yet, until one is
 */
static void obmf_test_md_rebind_one(struct kunit *test)
{
	struct obmf_fake *f = md_create_n(test, md_two, md_two_names, 2);
	struct device *dev1 = &chan(f, 1)->fdev->adev.dev;
	struct device *dev2 = &chan(f, 2)->fdev->adev.dev;
	struct mtd_info *mtd2 = md_mtd_on(f, 2);
	int i, writes, ok;
	struct fake_rec *r;
	u8 req[7];

	md_fill(test, f, 1, 0xa1);
	md_fill(test, f, 2, 0xb2);
	ok = answers_with(f, 2, OBMF_STATUS_SUCCESS);
	writes = ch0_writes(f);
	memdev_read_req(req, OBMF_MEMDEV_READ, 0, MD_RD);
	for (i = 0; i < 8; i++)
		fake_inject(f, 2, 0, req, sizeof(req));
	device_release_driver(dev1);
	for (i = 0; i < 8; i++)
		fake_inject(f, 2, 0, req, sizeof(req));
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, answers_with(f, 2, OBMF_STATUS_SUCCESS), ok + 16);
	KUNIT_EXPECT_EQ(test, answers_with(f, 2, OBMF_STATUS_BUSY), 0);
	r = last_answer(f, 2);
	KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 4, 0xb2, MD_RD));

	KUNIT_EXPECT_NULL(test, dev1->driver);
	KUNIT_EXPECT_EQ(test, md_children(dev1), 0);
	KUNIT_EXPECT_FALSE(test, md_enabled(f, 1));
	KUNIT_EXPECT_TRUE(test, md_bound_on(f, 2));
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 2));
	KUNIT_EXPECT_PTR_EQ(test, md_mtd_on(f, 2), mtd2);
	KUNIT_EXPECT_EQ(test, md_children(dev2), 1);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), writes + 1);
	r = md_req_on(f, 1, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_BUSY);

	KUNIT_ASSERT_EQ(test, device_attach(dev1), 1);
	KUNIT_EXPECT_FALSE(test, md_enabled(f, 1));
	KUNIT_EXPECT_EQ(test, ch0_writes(f), writes + 1);
	KUNIT_EXPECT_EQ(test, md_children(dev1), 1);
	r = md_req_on(f, 1, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_BUSY);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_MEMDEV_NOT_READY), 1);
	r = md_req_on(f, 2, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 4, 0xb2, MD_RD));
	KUNIT_EXPECT_PTR_EQ(test, md_mtd_on(f, 2), mtd2);
	md_fill(test, f, 1, 0xc3);
}

/*
 * Each channel's MTD device is named by its channel, and a lookup by name
 * finds it, not by its function device's name; a name of the field's
 * full 16 bytes is kept whole
 */
static void obmf_test_md_names(struct kunit *test)
{
	static const char *const name[] = { "fru", "cart-0123456789a" };
	struct obmf_fake *f = md_create_n(test, md_two, name, 2);
	int i;

	for (i = 1; i <= 2; i++) {
		struct device *dev = &chan(f, i)->fdev->adev.dev;
		struct mtd_info *mtd = md_mtd_on(f, i);

		KUNIT_ASSERT_NOT_NULL(test, mtd);
		KUNIT_EXPECT_STREQ(test, chan(f, i)->info.name, name[i - 1]);
		KUNIT_EXPECT_STREQ(test, mtd->name, name[i - 1]);
		KUNIT_EXPECT_TRUE(test, md_registered(test, name[i - 1], mtd));
		KUNIT_EXPECT_FALSE(test,
				   md_registered(test, dev_name(dev), NULL));
	}
}

/*
 * The name of an MTD device held past the unbind and past the removal of
 * the device stays readable until the last put (KASAN). Bound again while
 * held, the new MTD device has the same name; with
 * CONFIG_MTD_PARTITIONED_MASTER the held one is still registered, and a
 * lookup by name finds it first.
 */
static void obmf_test_md_name_held(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct device *dev = &chan(f, 1)->fdev->adev.dev;
	bool pm = IS_ENABLED(CONFIG_MTD_PARTITIONED_MASTER);
	struct mtd_info *mtd;

	mtd = get_mtd_device(md_mtd(f), -1);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mtd);
	device_release_driver(dev);
	KUNIT_EXPECT_STREQ(test, mtd->name, "fru");
	KUNIT_ASSERT_EQ(test, device_attach(dev), 1);
	KUNIT_ASSERT_NOT_NULL(test, md_mtd(f));
	KUNIT_EXPECT_STREQ(test, md_mtd(f)->name, "fru");
	KUNIT_EXPECT_TRUE(test,
			  md_registered(test, "fru", pm ? mtd : md_mtd(f)));
	fake_unbind(f);
	KUNIT_EXPECT_STREQ(test, mtd->name, "fru");
	put_mtd_device(mtd);
}

/*
 * A channel without a name, none given or one the host does not take
 * (not UTF-8), leaves the MTD core's default, its function device's
 * name: never an empty one
 */
static void obmf_test_md_no_name(struct kunit *test)
{
	static const char *const name[] = { NULL, "\xc3\x28" };
	struct obmf_fake *f = md_create_n(test, md_two, name, 2);
	int i;

	for (i = 1; i <= 2; i++) {
		struct device *dev = &chan(f, i)->fdev->adev.dev;
		struct mtd_info *mtd = md_mtd_on(f, i);

		KUNIT_EXPECT_STREQ(test, chan(f, i)->info.name, "");
		KUNIT_ASSERT_NOT_NULL(test, mtd);
		KUNIT_EXPECT_STREQ(test, mtd->name, dev_name(dev));
		KUNIT_EXPECT_TRUE(test,
				  md_registered(test, dev_name(dev), mtd));
	}
}

/* The value of channel 0 write @k (from 0), U8_MAX if none */
static u8 md_write_val(struct obmf_fake *f, int k)
{
	int i = -1;

	while ((i = fake_find(f, i + 1, FAKE_SEND, 0, 0)) >= 0) {
		if (f->log[i].msg[4] != FAKE_SHORT_WRITE || k--)
			continue;
		return f->log[i].msg[10];
	}
	return U8_MAX;
}

/*
 * What a close commits: the record of bytes written is the device's, not
 * a writer's. Half the image, closed, commits nothing; the other half,
 * closed, commits the whole, as two writers each writing half would.
 * While a new image is only staged, the device is served the committed
 * one, and the MTD device reads back the staged bytes.
 */
static void obmf_test_md_commit_rules(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct fake_rec *r;
	u8 *img;

	img = kunit_kmalloc(test, MD_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, img);
	memset(img, 0xa1, MD_SIZE / 2);
	memset(img + MD_SIZE / 2, 0xb2, MD_SIZE / 2);
	KUNIT_ASSERT_EQ(test, md_rw(f, true, img, 0, MD_SIZE / 2), MD_SIZE / 2);
	md_close_on(f, 1);
	KUNIT_EXPECT_FALSE(test, md_enabled(f, 1));
	KUNIT_ASSERT_EQ(test,
			md_rw(f, true, img + MD_SIZE / 2, MD_SIZE / 2,
			      MD_SIZE / 2),
			MD_SIZE / 2);
	md_close_on(f, 1);
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	r = md_req(f, OBMF_MEMDEV_READ, MD_SIZE / 2 - 32, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 4, 0xa1, 32));
	KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 36, 0xb2, 32));

	/* a new image staged, not closed: the device reads the old one */
	memset(img, 0xc3, MD_SIZE);
	KUNIT_ASSERT_EQ(test, md_rw(f, true, img, 0, MD_SIZE), MD_SIZE);
	r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 4, 0xa1, MD_RD));
	memset(img, 0, MD_RD);
	KUNIT_EXPECT_EQ(test, md_rw(f, false, img, 0, MD_RD), MD_RD);
	KUNIT_EXPECT_NULL(test, memchr_inv(img, 0xc3, MD_RD));
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 1);
}

/*
 * A new image, committed while the channel is on: the channel goes off,
 * the image is put in place, the channel goes on again, so the device
 * sees a new device; the same bytes committed again change nothing on
 * the device
 */
static void obmf_test_md_recommit(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct fake_rec *r;

	md_load_on(f, 1, NULL, 0, 0xa1);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 1);
	KUNIT_EXPECT_EQ(test, md_write_val(f, 0), FAKE_SW_ON);
	md_load_on(f, 1, NULL, 0, 0xb2);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 3);
	KUNIT_EXPECT_EQ(test, md_write_val(f, 1), FAKE_SW_OFF);
	KUNIT_EXPECT_EQ(test, md_write_val(f, 2), FAKE_SW_ON);
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 4, 0xb2, MD_RD));
	md_load_on(f, 1, NULL, 0, 0xb2);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 3);
	r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 4, 0xb2, MD_RD));
}

/*
 * Reads of the old image the device sent before a new one is committed:
 * each is answered from the old image, the last after the channel went
 * off and all before it goes on again; the commit returns once they are,
 * and the device's reads after it get the new image
 */
static void obmf_test_md_swap_drains(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	int i, k, off = -1, on = -1, last = -1, sent;
	u8 req[7], *img;
	struct fake_rec *r;
	ktime_t t;

	img = kunit_kmalloc(test, MD_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, img);
	md_load_on(f, 1, NULL, 0, 0xa1);
	sent = fake_count(f, FAKE_SEND, 1, 1);
	WRITE_ONCE(f->send_sleep_chans, BIT(1));
	WRITE_ONCE(f->send_sleep_ms, 150);
	memdev_read_req(req, OBMF_MEMDEV_READ, 0, MD_RD);
	for (i = 0; i < 3; i++)
		fake_inject(f, 1, 0, req, sizeof(req));
	memset(img, 0xb2, MD_SIZE);
	KUNIT_ASSERT_EQ(test, md_rw(f, true, img, 0, MD_SIZE), MD_SIZE);
	t = ktime_get();
	md_close_on(f, 1);
	KUNIT_EXPECT_GE(test, ktime_ms_delta(ktime_get(), t), 300);
	WRITE_ONCE(f->send_sleep_ms, 0);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 1, 1), sent + 3);
	for (i = -1, k = 0;
	     (i = fake_find(f, i + 1, FAKE_SEND, -1, -1)) >= 0;) {
		if (f->log[i].msg[0] == 1 &&
		    (f->log[i].msg[1] & OBMF_HDR_RQRESP)) {
			if (k++ >= sent) {
				KUNIT_EXPECT_NULL(test,
						  memchr_inv(f->log[i].msg + 4,
							     0xa1, 16));
				last = i;
			}
		} else if (!f->log[i].msg[0] &&
			   f->log[i].msg[4] == FAKE_SHORT_WRITE) {
			if (f->log[i].msg[10] == FAKE_SW_ON)
				on = i;
			else if (f->log[i].msg[10] == FAKE_SW_OFF && off < 0)
				off = i;
		}
	}
	KUNIT_EXPECT_GT(test, off, 0);
	KUNIT_EXPECT_GT(test, last, off);
	KUNIT_EXPECT_GT(test, on, last);
	r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 4, 0xb2, MD_RD));
}

/*
 * A switch-on the device does not take is tried again, apart, up to its
 * bound, then reported once and counted, the channel left off; the next
 * commit, of the same bytes, tries again and switches it on
 */
static void obmf_test_md_switch_retry(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	long n;

	WRITE_ONCE(f->ch0_write_ret, -EIO);
	md_load_on(f, 1, NULL, 0, 0xa1);
	KUNIT_ASSERT_EQ(test,
			read_poll_timeout(ev_cnt, n, n >= 1, 10000,
					  FAKE_WAIT_MS * 1000, false, f->core,
					  OBMF_EV_SWITCH_FAILED),
			0);
	msleep(500);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_SWITCH_FAILED), 1);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 5);
	KUNIT_EXPECT_FALSE(test, md_enabled(f, 1));
	WRITE_ONCE(f->ch0_write_ret, 0);
	md_load_on(f, 1, NULL, 0, 0xa1);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 6);
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
}

/*
 * The device takes every switch-on but its answers are lost (the send
 * fails -ETIMEDOUT: "the device may have taken it"): the channel is on
 * with the first image though no switch-on was answered. A new image
 * still goes in with the channel off: off, then on.
 */
static void obmf_test_md_on_unknown(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	long n;

	WRITE_ONCE(f->ch0_taken_ret, -ETIMEDOUT);
	md_load_on(f, 1, NULL, 0, 0xa1);
	KUNIT_ASSERT_EQ(test,
			read_poll_timeout(ev_cnt, n, n >= 1, 10000,
					  FAKE_WAIT_MS * 1000, false, f->core,
					  OBMF_EV_SWITCH_FAILED),
			0);
	msleep(500);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 5);
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	WRITE_ONCE(f->ch0_taken_ret, 0);
	md_load_on(f, 1, NULL, 0, 0xb2);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 7);
	KUNIT_EXPECT_EQ(test, md_write_val(f, 5), FAKE_SW_OFF);
	KUNIT_EXPECT_EQ(test, md_write_val(f, 6), FAKE_SW_ON);
}

/*
 * The device takes the switch-on but its answer is lost on the way:
 * channel 0 is held for that answer. The four retries each wait for the
 * answer and are refused, nothing sent, one "reply owed" line; the switch
 * is then reported once and the retries stop. Nothing is reset, the core
 * stays live and the hold stays.
 */
static void obmf_test_md_switch_answer_lost_held(struct kunit *test)
{
	static const char *const fru[] = { "fru" };
	struct obmf_fake *f;
	struct obmf_channel *ch0;
	long n;

	f = md_create_ops(test, &md_dflt, fru, 1, &fake_ops);
	ch0 = f->core->ch0;
	WRITE_ONCE(f->ch0_lost, true);
	md_load_on(f, 1, NULL, 0, 0xa1);
	KUNIT_ASSERT_EQ(test,
			read_poll_timeout(ev_cnt, n, n >= 1, 10000,
					  2 * FAKE_WAIT_MS * 1000, false,
					  f->core, OBMF_EV_SWITCH_FAILED),
			0);
	/* A sixth try would be refused one retry delay and one wait later */
	msleep(1500);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_SWITCH_FAILED), 1);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch0, OBMF_CH_TIMEOUTS), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch0, OBMF_CH_HELD_REFUSED), 4);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_HELD), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch0, OBMF_CH_RX_LATE), 0);
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_RESETS), 0);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ch0->slot.held));
}

/*
 * A channel an earlier binding left on, whose switch-off at this probe
 * fails too: reported, and the first commit then switches it off before
 * the image goes in place, and on again
 */
static void obmf_test_md_left_on(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct obmf_channel *ch = chan(f, 1);
	struct device *dev = &ch->fdev->adev.dev;

	device_release_driver(dev);
	WRITE_ONCE(ch->may_be_on, true);
	WRITE_ONCE(f->ch0_write_ret, -EIO);
	KUNIT_ASSERT_EQ(test, device_attach(dev), 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_SWITCH_FAILED), 1);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 1);
	WRITE_ONCE(f->ch0_write_ret, 0);
	md_load_on(f, 1, NULL, 0, 0xa1);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 3);
	KUNIT_EXPECT_EQ(test, md_write_val(f, 1), FAKE_SW_OFF);
	KUNIT_EXPECT_EQ(test, md_write_val(f, 2), FAKE_SW_ON);
}

/*
 * A writer still holding the MTD device closes it after the driver
 * unbound, a whole new image written: nothing is committed and no
 * channel 0 write follows the unbind's switch-off
 */
static void obmf_test_md_unbind_fence(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct device *dev = &chan(f, 1)->fdev->adev.dev;
	struct mtd_info *mtd;
	size_t done;
	u8 *img;

	img = kunit_kmalloc(test, MD_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, img);
	md_load_on(f, 1, NULL, 0, 0xa1);
	mtd = get_mtd_device(md_mtd(f), -1);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mtd);
	memset(img, 0xb2, MD_SIZE);
	KUNIT_EXPECT_EQ(test, mtd_write(mtd, 0, MD_SIZE, &done, img), 0);
	device_release_driver(dev);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 2);
	mtd_sync(mtd);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 2);
	KUNIT_EXPECT_FALSE(test, md_enabled(f, 1));
	put_mtd_device(mtd);
}

/* The switch_failed count when the function device's driver had unbound */
static struct {
	struct device *dev;
	struct obmf_core *core;
	bool seen;
	long switch_failed;
} md_unbound;

static int md_unbound_notify(struct notifier_block *nb, unsigned long action,
			     void *data)
{
	if (action == BUS_NOTIFY_UNBOUND_DRIVER && data == md_unbound.dev) {
		md_unbound.switch_failed =
			ev_cnt(md_unbound.core, OBMF_EV_SWITCH_FAILED);
		md_unbound.seen = true;
	}
	return NOTIFY_DONE;
}

static struct notifier_block md_unbound_nb = {
	.notifier_call = md_unbound_notify,
};

static void md_unbound_unwatch(void *bus)
{
	bus_unregister_notifier(bus, &md_unbound_nb);
}

/*
 * Unbinds the core, the device still there (@attached) or gone. The bus
 * notifies BUS_NOTIFY_UNBOUND_DRIVER after the driver's devres actions,
 * the switch-off among them, and before the core is freed.
 */
static void md_unbind_core(struct obmf_fake *f, bool attached)
{
	struct device *dev = &chan(f, 1)->fdev->adev.dev;
	const struct bus_type *bus = dev->bus;

	memset(&md_unbound, 0, sizeof(md_unbound));
	md_unbound.dev = dev;
	md_unbound.core = f->core;
	KUNIT_ASSERT_EQ(f->test, bus_register_notifier(bus, &md_unbound_nb), 0);
	KUNIT_ASSERT_EQ(f->test,
			kunit_add_action_or_reset(f->test, md_unbound_unwatch,
						  (void *)bus),
			0);
	f->attached = attached;
	fake_unbind(f);
	kunit_release_action(f->test, md_unbound_unwatch, (void *)bus);
	KUNIT_EXPECT_TRUE(f->test, md_unbound.seen);
}

/*
 * A USB disconnect with the channel on: the unbind's switch-off fails
 * -ENODEV, the device being gone, and is neither logged nor counted
 */
static void obmf_test_md_unplug_on(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct test_log *log = md_log_text(test, f, "not switched");

	md_load_on(f, 1, NULL, 0, 0xa1);
	KUNIT_ASSERT_TRUE(test, md_enabled(f, 1));
	KUNIT_ASSERT_TRUE(test, READ_ONCE(chan(f, 1)->may_be_on));
	md_unbind_core(f, false);
	KUNIT_EXPECT_EQ(test, md_unbound.switch_failed, 0);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "not switched"), 0);
}

/*
 * A software unbind with the channel on, the device there: the device
 * refuses the switch-off and keeps the channel on, which is logged and
 * counted
 */
static void obmf_test_md_unbind_off_refused(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct test_log *log = md_log_text(test, f, "not switched");
	int writes;

	md_load_on(f, 1, NULL, 0, 0xa1);
	KUNIT_ASSERT_TRUE(test, md_enabled(f, 1));
	writes = ch0_writes(f);
	WRITE_ONCE(f->ch0_write_status, OBMF_STATUS_BUSY);
	md_unbind_core(f, true);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), writes + 1);
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	KUNIT_EXPECT_EQ(test, md_unbound.switch_failed, 1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "not switched off"), 1);
}

/*
 * A software unbind with the channel on, the switch-off failing as the
 * device goes (-ENODEV) or as the stop ends it (-ESHUTDOWN): neither is
 * logged nor counted
 */
static void obmf_test_md_unbind_off_gone(struct kunit *test, int err)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct test_log *log = md_log_text(test, f, "not switched");
	int writes;

	md_load_on(f, 1, NULL, 0, 0xa1);
	KUNIT_ASSERT_TRUE(test, md_enabled(f, 1));
	writes = ch0_writes(f);
	WRITE_ONCE(f->ch0_write_ret, err);
	md_unbind_core(f, true);
	KUNIT_EXPECT_EQ(test, md_unbound.switch_failed, 0);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "not switched"), 0);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), writes + 1);
}

static void obmf_test_md_unbind_off_enodev(struct kunit *test)
{
	obmf_test_md_unbind_off_gone(test, -ENODEV);
}

static void obmf_test_md_unbind_off_ended(struct kunit *test)
{
	obmf_test_md_unbind_off_gone(test, -ESHUTDOWN);
}

/*
 * A software unbind with the channel on, the device there but stopped by
 * a transport failure, which the core reported: the unbind stops the
 * transport first, so the switch-off fails -ENODEV with nothing sent and
 * is neither logged nor counted
 */
static void obmf_test_md_unbind_failed_on(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct test_log *log = md_log_text(test, f, "not switched");
	int writes;

	md_load_on(f, 1, NULL, 0, 0xa1);
	KUNIT_ASSERT_TRUE(test, READ_ONCE(chan(f, 1)->may_be_on));
	obmf_core_fatal(f->core, -EIO);
	KUNIT_ASSERT_EQ(test, obmf_core_state(f->core), OBMF_FAILED);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_FATAL), 1);
	writes = ch0_writes(f);
	md_unbind_core(f, true);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), writes);
	KUNIT_EXPECT_EQ(test, md_unbound.switch_failed, 0);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "not switched"), 0);
}

/*
 * The memory device's driver unbound alone, the channel on, after a
 * transport failure stopped the device: the switch-off fails -EIO, which
 * is logged once and counted
 */
static void obmf_test_md_unbind_driver_failed(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct test_log *log = md_log_text(test, f, "not switched");
	struct device *dev = &chan(f, 1)->fdev->adev.dev;
	int writes;

	md_load_on(f, 1, NULL, 0, 0xa1);
	KUNIT_ASSERT_TRUE(test, READ_ONCE(chan(f, 1)->may_be_on));
	obmf_core_fatal(f->core, -EIO);
	KUNIT_ASSERT_EQ(test, obmf_core_state(f->core), OBMF_FAILED);
	writes = ch0_writes(f);
	device_release_driver(dev);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), writes);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_SWITCH_FAILED), 1);
	KUNIT_EXPECT_EQ(test,
			test_log_lines(test, log, "not switched off: -EIO"), 1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "not switched"), 1);
}

/*
 * The first commit, with the channel off, while the send of an answer is
 * blocked: the commit takes the image's lock for the copy only and does
 * not wait for the send
 */
static void obmf_test_md_commit_blocked_send(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	unsigned int sends = READ_ONCE(f->sends);
	u8 req[7];
	ktime_t t;

	WRITE_ONCE(f->send_sleep_chans, BIT(1));
	WRITE_ONCE(f->send_sleep_ms, 1000);
	fake_inject(f, 1, 0, req, memdev_read_req(req, OBMF_MEMDEV_READ, 0, 8));
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	t = ktime_get();
	md_load_on(f, 1, NULL, 0, 0xa1);
	KUNIT_EXPECT_LT(test, ktime_ms_delta(ktime_get(), t), 500);
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	WRITE_ONCE(f->send_sleep_ms, 0);
	flush_workqueue(f->core->wq);
}

/*
 * A commit while the device is suspended: the switch-on is refused, is
 * not counted as a failed try, and goes out after the resume
 */
static void obmf_test_md_commit_suspended(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	bool on;

	KUNIT_ASSERT_EQ(test, obmf_core_quiesce(f->core), 0);
	md_load_on(f, 1, NULL, 0, 0xa1);
	msleep(1500);
	KUNIT_EXPECT_FALSE(test, md_enabled(f, 1));
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_SWITCH_FAILED), 0);
	KUNIT_ASSERT_EQ(test, obmf_core_resume(f->core), 0);
	KUNIT_EXPECT_EQ(test,
			read_poll_timeout(md_enabled, on, on, 10000,
					  FAKE_WAIT_MS * 1000, false, f, 1),
			0);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 1);
}

/* A read on channel @nr whose answer's send fails, then its reset */
static void md_lose_answer(struct obmf_fake *f, int nr)
{
	u8 req[7];

	WRITE_ONCE(f->answer_once, true);
	WRITE_ONCE(f->answer_ret, -EIO);
	fake_inject(f, nr, 0, req,
		    memdev_read_req(req, OBMF_MEMDEV_READ, 0, 8));
	flush_workqueue(f->core->wq);
	flush_work(&chan(f, nr)->reset_work);
}

/*
 * An answer whose send fails resets the channel alone, by CHANNEL_RESET:
 * the driver's write keeps CHANNEL_ENABLE set and is the only write,
 * RESET_DONE is read, the reset is counted and logged once, and the next
 * read is answered from the image. Channel 2's requests are answered
 * meanwhile.
 */
static void obmf_test_md_ch_reset(struct kunit *test)
{
	static const char *const names[] = { "fru", "fru2" };
	const struct md_cfg c[2] = { md_dflt, md_dflt };
	struct obmf_fake *f;
	struct test_log *log;
	struct fake_rec *r;
	int n, m, w;
	long errs, e;
	u8 req[7];

	f = md_create_ops(test, c, names, 2, &fake_ops);
	log = md_log_text(test, f, "reset");
	md_load_on(f, 1, NULL, 0, 0xa1);
	md_load_on(f, 2, NULL, 0, 0xb2);
	WRITE_ONCE(f->chreset_nr, 1);
	md_lose_answer(f, 1);
	KUNIT_EXPECT_EQ(test, f->chresets, 1);
	KUNIT_EXPECT_EQ(test, md_write_val(f, 2), FAKE_RESET_ON);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_RESETS), 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_RESET), 1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "channel 1: reset"), 1);
	KUNIT_EXPECT_EQ(test,
			test_log_lines(test, log,
				       "reset: 0 device requests discarded"),
			1);
	/* the channel stayed on, or was switched on again (Errata 1) */
	obmf_memdev_host_kunit_flush(chan(f, 1)->fdev);
	w = ch0_writes(f);
	KUNIT_EXPECT_EQ(test, w, 3 + FAKE_RESWITCH);
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(chan(f, 1)->may_be_on));
	KUNIT_EXPECT_FALSE(test, chan(f, 1)->reset_drop);
	r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 4, 0xa1, MD_RD));

	/* RESET_DONE late: channel 2 is served during the reset */
	WRITE_ONCE(f->chreset_never, true);
	WRITE_ONCE(f->answer_once, true);
	WRITE_ONCE(f->answer_ret, -EIO);
	errs = ch_cnt(chan(f, 1), OBMF_CH_TX_ERRORS);
	fake_inject(f, 1, 0, req, memdev_read_req(req, OBMF_MEMDEV_READ, 0, 8));
	KUNIT_ASSERT_EQ(test,
			read_poll_timeout(ch_cnt, e, e > errs, 1000, 500 * 1000,
					  false, chan(f, 1), OBMF_CH_TX_ERRORS),
			0);
	n = fake_count(f, FAKE_SEND, 2, 1);
	fake_inject(f, 2, 0, req,
		    memdev_read_req(req, OBMF_MEMDEV_READ, 0, MD_RD));
	KUNIT_EXPECT_EQ(test,
			read_poll_timeout(fake_count, m, m > n, 1000,
					  500 * 1000, false, f, FAKE_SEND, 2,
					  1),
			0);
	KUNIT_EXPECT_TRUE(test, work_busy(&chan(f, 1)->reset_work));
	r = last_answer(f, 2);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	WRITE_ONCE(f->chreset_never, false);
	scoped_guard(spinlock_irqsave, &f->lock)
		f->mem[fake_ch_off(f, 1) + FAKE_CH_STATUS] |=
			OBMF_CH_STATUS_RESET_DONE;
	flush_work(&chan(f, 1)->reset_work);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_RESETS), 2);
}

/*
 * The device's read sent before it took the reset reaches the host
 * before the reset's answer: dropped and counted, not answered; the next
 * read, after the answer, is answered, the channel on throughout.
 */
static void obmf_test_md_ch_reset_stale(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct fake_rec *r;
	int answers, w;

	md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->chreset_nr, 1);
	f->chreset_stale_len =
		memdev_read_req(f->chreset_stale, OBMF_MEMDEV_READ, 8, 8);
	answers = fake_count(f, FAKE_SEND, 1, 1);
	md_lose_answer(f, 1);
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, f->chresets, 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_RESET_DROPPED), 1);
	/* the lost answer's send only */
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 1, 1), answers + 1);
	obmf_memdev_host_kunit_flush(chan(f, 1)->fdev);
	w = ch0_writes(f);
	KUNIT_EXPECT_EQ(test, w, 2 + FAKE_RESWITCH);
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	KUNIT_EXPECT_EQ(test, md_write_val(f, 1), FAKE_RESET_ON);
	r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_RESET_DROPPED), 1);
}

/*
 * A commit whose drain loses an answer, against the channel reset that
 * starts: the hooks that try to put the reset's write before the
 * commit's switch on, and after it, and what the device and the host had
 * at each step
 */
static struct {
	bool after;
	struct completion reset_seen, on_seen, op_seen;
	u8 seq[8];
	unsigned int nseq, unrecorded;
	bool reset, polled, maybe_at_poll, on_at_poll, locked_at_reset;
	bool reset_in_drain, op_called;
} md_ord;

static void md_order_ch0(struct obmf_fake *f, bool write, u32 addr, u8 val)
{
	struct obmf_channel *ch = chan(f, 1);
	u32 ctl = fake_ch_off(f, 1) + FAKE_CH_CONTROL;

	if (!write) {
		/* the reset's first poll after its write */
		if (addr == fake_ch_off(f, 1) + FAKE_CH_STATUS &&
		    md_ord.reset && !md_ord.polled) {
			md_ord.polled = true;
			md_ord.maybe_at_poll = READ_ONCE(ch->may_be_on);
			md_ord.on_at_poll = md_enabled(f, 1);
		}
		return;
	}
	if (addr != ctl)
		return;
	if (md_ord.nseq < ARRAY_SIZE(md_ord.seq))
		md_ord.seq[md_ord.nseq++] = val;
	/* the record is set before the device can take an on */
	if (val & OBMF_CH_CONTROL_ENABLE && !READ_ONCE(ch->may_be_on))
		md_ord.unrecorded++;
	if (val & OBMF_CH_CONTROL_RESET) {
		md_ord.reset = true;
		md_ord.locked_at_reset =
			obmf_memdev_host_kunit_committing(ch->fdev);
		complete(&md_ord.reset_seen);
	} else if (val & OBMF_CH_CONTROL_ENABLE) {
		complete(&md_ord.on_seen);
	}
}

/* After: the channel reset starts once the commit switched the channel on */
static void md_order_reset_hook(struct obmf_core *core)
{
	wait_for_completion_timeout(&md_ord.on_seen,
				    msecs_to_jiffies(FAKE_WAIT_MS));
}

static void md_order_op(struct obmf_channel *ch)
{
	WRITE_ONCE(md_ord.op_called, true);
	complete(&md_ord.op_seen);
}

/*
 * Before: in the commit's drain, with the channel off and the commit
 * lock held, the reset is let run up to its driver's operation, then
 * given 300 ms to reach the device before the commit goes on
 */
static void md_order_flush(struct obmf_fdev *fdev)
{
	flush_work(&fdev->ch->work);
	wait_for_completion_timeout(&md_ord.op_seen,
				    msecs_to_jiffies(FAKE_WAIT_MS));
	md_ord.reset_in_drain =
		wait_for_completion_timeout(&md_ord.reset_seen, HZ * 3 / 10);
}

static void md_order_off(void *data)
{
	struct obmf_fake *f = data;

	WRITE_ONCE(obmf_core_kunit_ch_reset_start_hook, NULL);
	WRITE_ONCE(obmf_core_kunit_ch_reset_op_hook, NULL);
	f->ch0_hook = NULL;
}

static void md_order_run(struct obmf_fake *f, bool after, u8 val)
{
	static const u8 seq[] = { FAKE_SW_OFF, FAKE_SW_ON, FAKE_RESET_ON,
				  FAKE_SW_ON };
	const unsigned int nseq = 3 + FAKE_RESWITCH;
	struct kunit *test = f->test;
	struct obmf_channel *ch = chan(f, 1);
	unsigned int sends = READ_ONCE(f->sends);
	struct fake_rec *r;
	long resets = ch_cnt(ch, OBMF_CH_RESETS);
	u8 req[7];

	memset(&md_ord, 0, sizeof(md_ord));
	md_ord.after = after;
	init_completion(&md_ord.reset_seen);
	init_completion(&md_ord.on_seen);
	init_completion(&md_ord.op_seen);
	WRITE_ONCE(obmf_core_kunit_ch_reset_op_hook, md_order_op);
	if (after)
		WRITE_ONCE(obmf_core_kunit_ch_reset_start_hook,
			   md_order_reset_hook);
	else
		kunit_activate_static_stub(test, obmf_fdev_flush,
					   md_order_flush);
	/* a read whose answer fails while the commit's drain waits for it */
	WRITE_ONCE(f->send_sleep_chans, BIT(1));
	WRITE_ONCE(f->send_sleep_ret, -EIO);
	WRITE_ONCE(f->send_sleep_ms, 200);
	fake_inject(f, 1, 0, req, memdev_read_req(req, OBMF_MEMDEV_READ, 0, 8));
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	md_load_on(f, 1, NULL, 0, val);
	WRITE_ONCE(f->send_sleep_ms, 0);
	WRITE_ONCE(f->send_sleep_ret, 0);
	WRITE_ONCE(f->send_sleep_chans, 0);
	if (!after)
		kunit_deactivate_static_stub(test, obmf_fdev_flush);
	flush_work(&ch->reset_work);
	WRITE_ONCE(obmf_core_kunit_ch_reset_start_hook, NULL);
	WRITE_ONCE(obmf_core_kunit_ch_reset_op_hook, NULL);
	/* the flush of the order before took the completion */
	KUNIT_EXPECT_TRUE(test, READ_ONCE(md_ord.op_called));
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RESETS), resets + 1);
	/*
	 * the commit's off and on, then the reset with ENABLE, nothing else;
	 * in Errata 1 (3 Dec 2026) the reset alone, then the on again
	 */
	KUNIT_EXPECT_EQ(test, md_ord.nseq, nseq);
	KUNIT_EXPECT_MEMEQ(test, md_ord.seq, seq, nseq);
	/* the reset waited for the commit's lock: not in the image change */
	KUNIT_EXPECT_FALSE(test, md_ord.reset_in_drain);
	KUNIT_EXPECT_TRUE(test, md_ord.locked_at_reset);
	KUNIT_EXPECT_TRUE(test, md_ord.polled);
	KUNIT_EXPECT_EQ(test, md_ord.on_at_poll, !FAKE_RESWITCH);
	KUNIT_EXPECT_TRUE(test, md_ord.maybe_at_poll);
	KUNIT_EXPECT_EQ(test, md_ord.unrecorded, 0);
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ch->may_be_on));
	r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 4, val, MD_RD));
}

/*
 * A commit whose drain loses an answer resets the channel while the
 * commit puts the new image in place and switches the channel on. The
 * reset's write is made under the commit lock: let run in the commit's
 * drain, it waits for the commit's on, and started after that on it
 * comes after it too. Each time the device sees the commit's off and on,
 * then CHANNEL_RESET with CHANNEL_ENABLE, and ends with the channel on
 * and the new image; the host's record of the switch is set before each
 * write that switches the channel on.
 */
static void obmf_test_md_ch_reset_commit_order(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);

	md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->chreset_nr, 1);
	f->ch0_hook = md_order_ch0;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, md_order_off, f),
			0);
	md_order_run(f, false, 0xb1);
	md_order_run(f, true, 0xb2);
}

/* A lost answer on channel 1, its reset left running */
static void md_lose_answer_nowait(struct obmf_fake *f)
{
	struct kunit *test = f->test;
	u8 req[7];
	long errs = ch_cnt(chan(f, 1), OBMF_CH_TX_ERRORS), e;

	WRITE_ONCE(f->answer_once, true);
	WRITE_ONCE(f->answer_ret, -EIO);
	fake_inject(f, 1, 0, req, memdev_read_req(req, OBMF_MEMDEV_READ, 0, 8));
	KUNIT_ASSERT_EQ(test,
			read_poll_timeout(ch_cnt, e, e > errs, 1000, 500 * 1000,
					  false, chan(f, 1), OBMF_CH_TX_ERRORS),
			0);
	msleep(50);
	KUNIT_ASSERT_TRUE(test, work_busy(&chan(f, 1)->reset_work));
}

/*
 * A suspend during a channel reset ends it at its next channel 0
 * request, nothing reported; the resume runs it again, whole. An unbind
 * during one waits for its end, within its bound.
 */
static void obmf_test_md_ch_reset_fences(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	ktime_t t;

	md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->chreset_nr, 1);
	WRITE_ONCE(f->chreset_never, true);
	md_lose_answer_nowait(f);
	KUNIT_ASSERT_EQ(test, obmf_core_quiesce(f->core), 0);
	KUNIT_EXPECT_FALSE(test, work_busy(&chan(f, 1)->reset_work));
	KUNIT_EXPECT_EQ(test, f->chresets, 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_RESET_FAILED), 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_RESETS), 0);
	WRITE_ONCE(f->chreset_never, false);
	KUNIT_ASSERT_EQ(test, obmf_core_resume(f->core), 0);
	flush_workqueue(f->core->wq);
	flush_work(&chan(f, 1)->reset_work);
	KUNIT_EXPECT_EQ(test, f->chresets, 2);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_RESETS), 1);
	KUNIT_EXPECT_FALSE(test, chan(f, 1)->reset_drop);

	WRITE_ONCE(f->chreset_never, true);
	md_lose_answer_nowait(f);
	t = ktime_get();
	fake_unbind(f);
	KUNIT_EXPECT_LT(test, ktime_ms_delta(ktime_get(), t),
			2 * OBMF_DEFAULT_TIMEOUT_MS + 500);
	KUNIT_EXPECT_EQ(test, f->chresets, 3);
}

/* The channel reset writes seen on channel 1, and the commit lock then */
static struct {
	unsigned int resets;
	bool locked;
} md_held;

static void md_held_ch0(struct obmf_fake *f, bool write, u32 addr, u8 val)
{
	if (!write || addr != fake_ch_off(f, 1) + FAKE_CH_CONTROL ||
	    !(val & OBMF_CH_CONTROL_RESET))
		return;
	md_held.resets++;
	md_held.locked = obmf_memdev_host_kunit_committing(chan(f, 1)->fdev);
}

static void md_held_off(void *data)
{
	struct obmf_fake *f = data;

	f->ch0_hook = NULL;
}

/*
 * The channel reset's write carries CHANNEL_ENABLE as the driver holds
 * it, made under its commit lock: before the first image, the channel
 * off, CHANNEL_RESET alone, and the channel stays off; with an image,
 * the channel on, CHANNEL_RESET with CHANNEL_ENABLE, and it stays on. No
 * write follows either.
 */
static void obmf_test_md_ch_reset_held_enable(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct obmf_channel *ch = chan(f, 1);
	int w;

	WRITE_ONCE(f->chreset_nr, 1);
	memset(&md_held, 0, sizeof(md_held));
	f->ch0_hook = md_held_ch0;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, md_held_off, f),
			0);
	w = ch0_writes(f);
	md_lose_answer(f, 1);
	obmf_memdev_host_kunit_flush(chan(f, 1)->fdev);
	KUNIT_EXPECT_EQ(test, md_held.resets, 1);
	KUNIT_EXPECT_TRUE(test, md_held.locked);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 1);
	KUNIT_EXPECT_EQ(test, md_write_val(f, w), OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_FALSE(test, md_enabled(f, 1));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ch->may_be_on));

	md_load_on(f, 1, NULL, 0, 0xa1);
	md_held.locked = false;
	w = ch0_writes(f);
	md_lose_answer(f, 1);
	obmf_memdev_host_kunit_flush(chan(f, 1)->fdev);
	KUNIT_EXPECT_EQ(test, md_held.resets, 2);
	KUNIT_EXPECT_TRUE(test, md_held.locked);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 1 + FAKE_RESWITCH);
	KUNIT_EXPECT_EQ(test, md_write_val(f, w), FAKE_RESET_ON);
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ch->may_be_on));
}

/*
 * A channel reset while the host is switching its channel off writes
 * CHANNEL_RESET alone, and the host then has the channel off: (a) a
 * channel an earlier binding left on, whose switch-off at this probe
 * failed, reset before the first image: the first commit makes no
 * switch-off; (b) an image change whose switch-off failed every try,
 * reported, then reset: the restore puts the new image in place and
 * switches the channel on, with no switch-off and no new commit.
 */
static void obmf_test_md_ch_reset_switching_off(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct obmf_channel *ch = chan(f, 1);
	struct device *dev = &ch->fdev->adev.dev;
	struct fake_rec *r;
	long e, n;
	int w;

	device_release_driver(dev);
	WRITE_ONCE(ch->may_be_on, true);
	WRITE_ONCE(f->ch0_write_ret, -EIO);
	KUNIT_ASSERT_EQ(test, device_attach(dev), 1);
	WRITE_ONCE(f->ch0_write_ret, 0);
	WRITE_ONCE(f->chreset_nr, 1);
	w = ch0_writes(f);
	md_lose_answer(f, 1);
	obmf_memdev_host_kunit_flush(chan(f, 1)->fdev);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RESETS), 1);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 1);
	KUNIT_EXPECT_EQ(test, md_write_val(f, w), OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ch->may_be_on));
	md_load_on(f, 1, NULL, 0, 0xa1);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 2);
	KUNIT_EXPECT_EQ(test, md_write_val(f, w + 1), FAKE_SW_ON);

	e = ev_cnt(f->core, OBMF_EV_SWITCH_FAILED);
	WRITE_ONCE(f->ch0_write_ret, -EIO);
	md_load_on(f, 1, NULL, 0, 0xb2);
	KUNIT_ASSERT_EQ(test,
			read_poll_timeout(ev_cnt, n, n > e, 10000,
					  FAKE_WAIT_MS * 1000, false, f->core,
					  OBMF_EV_SWITCH_FAILED),
			0);
	msleep(500);
	WRITE_ONCE(f->ch0_write_ret, 0);
	w = ch0_writes(f);
	md_lose_answer(f, 1);
	obmf_memdev_host_kunit_flush(chan(f, 1)->fdev);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RESETS), 2);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 2);
	KUNIT_EXPECT_EQ(test, md_write_val(f, w), OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_EQ(test, md_write_val(f, w + 1), FAKE_SW_ON);
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ch->may_be_on));
	r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 4, 0xb2, MD_RD));
}

/*
 * The offset of the first byte of channel 1's image served that is not
 * @val, -1 if none; the device's read at @at is answered from it
 */
static int md_served_not(struct obmf_fake *f, u8 val, u32 at)
{
	struct kunit *test = f->test;
	struct fake_rec *r;
	const u8 *p;
	u8 *img;
	int off;

	img = kunit_kmalloc(test, MD_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, img);
	KUNIT_ASSERT_EQ(test,
			obmf_memdev_host_kunit_served(chan(f, 1)->fdev, img,
						      MD_SIZE),
			MD_SIZE);
	r = md_req(f, OBMF_MEMDEV_READ, at, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_EQ(test, memcmp(r->msg + 4, img + at, MD_RD), 0);
	p = memchr_inv(img, val, MD_SIZE);
	off = p ? p - img : -1;
	kunit_kfree(test, img);
	return off;
}

/* Whether channel 0's last write since write @w switched a channel on */
static bool md_on_since(struct obmf_fake *f, int w)
{
	int n = ch0_writes(f);

	return n > w && md_write_val(f, n - 1) == FAKE_SW_ON;
}

/*
 * Commit an image of @val for channel 1 whose switch-off the device
 * refuses every try, and wait for the report; the device keeps the image
 * before
 */
static void md_load_refused(struct obmf_fake *f, u8 val)
{
	long e = ev_cnt(f->core, OBMF_EV_SWITCH_FAILED), n;

	WRITE_ONCE(f->ch0_write_ret, -EIO);
	md_load_on(f, 1, NULL, 0, val);
	KUNIT_ASSERT_EQ(f->test,
			read_poll_timeout(ev_cnt, n, n > e, 10000,
					  FAKE_WAIT_MS * 1000, false, f->core,
					  OBMF_EV_SWITCH_FAILED),
			0);
	WRITE_ONCE(f->ch0_write_ret, 0);
}

/*
 * An image goes in place as it was committed, whatever the MTD device's
 * writers do after the commit. The next image is half written, or a
 * block erased, while the commit's switch-off is tried again (a), or
 * once its failure was reported, before a channel reset switches the
 * channel on (b): the device is served the committed image whole, and
 * the MTD device reads back what was written. (c) After a reported
 * failure, a commit of the same image again puts it in place; one of a
 * third image puts that in place; one of the image served drops the one
 * pending, with no switch, and a reset keeps the image served.
 */
static void obmf_test_md_swap_committed(struct kunit *test)
{
	static const u8 val[] = { 0xb2, 0xd4, 0xe5, 0xf6 };
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct erase_info ei = { .addr = SZ_1K, .len = SZ_1K };
	u8 *half, buf[MD_RD];
	bool erase, ok;
	int i, w;

	half = kunit_kmalloc(test, MD_SIZE / 2, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, half);
	memset(half, 0xc3, MD_SIZE / 2);
	WRITE_ONCE(f->chreset_nr, 1);
	md_fill(test, f, 1, 0xa1);
	for (i = 0; i < ARRAY_SIZE(val); i++) {
		erase = i & 1;
		if (i < 2) {
			WRITE_ONCE(f->ch0_write_ret, -EIO);
			md_load_on(f, 1, NULL, 0, val[i]);
		} else {
			md_load_refused(f, val[i]);
		}
		if (erase)
			KUNIT_EXPECT_EQ(test, mtd_erase(md_mtd(f), &ei), 0);
		else
			KUNIT_EXPECT_EQ(test,
					md_rw(f, true, half, 0, MD_SIZE / 2),
					MD_SIZE / 2);
		w = ch0_writes(f);
		WRITE_ONCE(f->ch0_write_ret, 0);
		if (i < 2) {
			KUNIT_ASSERT_EQ(test,
					read_poll_timeout(md_on_since, ok, ok,
							  10000,
							  FAKE_WAIT_MS * 1000,
							  false, f, w),
					0);
		} else {
			md_lose_answer(f, 1);
			obmf_memdev_host_kunit_flush(chan(f, 1)->fdev);
			KUNIT_EXPECT_EQ(test, md_write_val(f, w),
					OBMF_CH_CONTROL_RESET);
			KUNIT_EXPECT_TRUE(test, md_on_since(f, w));
		}
		KUNIT_EXPECT_EQ_MSG(test,
				    md_served_not(f, val[i], erase ? SZ_1K : 0),
				    -1, "image %#x", val[i]);
		KUNIT_EXPECT_EQ(test,
				md_rw(f, false, buf, erase ? SZ_1K : 0, MD_RD),
				MD_RD);
		KUNIT_EXPECT_NULL(test,
				  memchr_inv(buf, erase ? 0xff : 0xc3, MD_RD));
	}

	md_load_refused(f, 0x17);
	md_load_on(f, 1, NULL, 0, 0x17);
	KUNIT_EXPECT_EQ(test, md_served_not(f, 0x17, 0), -1);
	md_load_refused(f, 0x28);
	md_load_on(f, 1, NULL, 0, 0x39);
	KUNIT_EXPECT_EQ(test, md_served_not(f, 0x39, 0), -1);
	md_load_refused(f, 0x4a);
	w = ch0_writes(f);
	md_load_on(f, 1, NULL, 0, 0x39);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w);
	md_lose_answer(f, 1);
	obmf_memdev_host_kunit_flush(chan(f, 1)->fdev);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 1 + FAKE_RESWITCH);
	KUNIT_EXPECT_EQ(test, md_write_val(f, w), FAKE_RESET_ON);
	KUNIT_EXPECT_EQ(test, md_served_not(f, 0x39, 0), -1);
	KUNIT_EXPECT_LT(test, fake_nlog(f), FAKE_LOG_LEN);
}

/* An unbind of the memory device's driver against its channel reset */
static struct {
	struct completion in, go, unbound;
	struct work_struct unbind;
	struct device *dev;
} md_ub;

static void md_ub_op(struct obmf_channel *ch)
{
	complete(&md_ub.in);
	wait_for_completion_timeout(&md_ub.go, msecs_to_jiffies(FAKE_WAIT_MS));
}

static void md_ub_work(struct work_struct *work)
{
	device_release_driver(md_ub.dev);
	complete(&md_ub.unbound);
}

static void md_ub_off(void *data)
{
	WRITE_ONCE(obmf_core_kunit_ch_reset_op_hook, NULL);
	complete(&md_ub.go);
	flush_work(&md_ub.unbind);
}

/*
 * The driver unbound while its channel reset is about to call its
 * channel_reset operation: the unbind switches the channel off, then
 * waits for the reset, which writes CHANNEL_RESET alone, the unbind
 * having begun, and ends only after it
 */
static void obmf_test_md_ch_reset_unbind_op(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct obmf_channel *ch = chan(f, 1);
	unsigned long wait = msecs_to_jiffies(FAKE_WAIT_MS);
	int w, n;

	md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->chreset_nr, 1);
	init_completion(&md_ub.in);
	init_completion(&md_ub.go);
	init_completion(&md_ub.unbound);
	INIT_WORK(&md_ub.unbind, md_ub_work);
	md_ub.dev = &ch->fdev->adev.dev;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, md_ub_off, NULL),
			0);
	WRITE_ONCE(obmf_core_kunit_ch_reset_op_hook, md_ub_op);
	md_lose_answer_nowait(f);
	KUNIT_ASSERT_TRUE(test, wait_for_completion_timeout(&md_ub.in, wait));
	w = ch0_writes(f);
	queue_work(system_unbound_wq, &md_ub.unbind);
	/* the unbind's switch-off, then its wait for the reset */
	KUNIT_ASSERT_EQ(test,
			read_poll_timeout(ch0_writes, n, n > w, 1000,
					  FAKE_WAIT_MS * 1000, false, f),
			0);
	msleep(200);
	KUNIT_EXPECT_FALSE(test, completion_done(&md_ub.unbound));
	complete(&md_ub.go);
	KUNIT_ASSERT_TRUE(test,
			  wait_for_completion_timeout(&md_ub.unbound, wait));
	WRITE_ONCE(obmf_core_kunit_ch_reset_op_hook, NULL);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 2);
	KUNIT_EXPECT_EQ(test, md_write_val(f, w), FAKE_SW_OFF);
	KUNIT_EXPECT_EQ(test, md_write_val(f, w + 1), OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_FALSE(test, md_enabled(f, 1));
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RESETS), 1);
}

/*
 * A suspend after the channel reset's write was answered, in its
 * RESET_DONE poll, leaves the reset due with the drop ended; the resume
 * runs it again. A read the device sends before it takes that second
 * CHANNEL_RESET reaches the host before the write's answer: dropped and
 * counted, not answered after the reset.
 */
static void obmf_test_md_ch_reset_rerun_drop(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	int answers;

	md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->chreset_nr, 1);
	WRITE_ONCE(f->chreset_never, true);
	md_lose_answer_nowait(f);
	KUNIT_ASSERT_EQ(test, obmf_core_quiesce(f->core), 0);
	KUNIT_EXPECT_EQ(test, f->chresets, 1);
	/* the first write's answer ended the drop */
	KUNIT_EXPECT_FALSE(test, chan(f, 1)->reset_drop);
	KUNIT_EXPECT_TRUE(test, chan(f, 1)->reset_due);
	WRITE_ONCE(f->chreset_never, false);
	f->chreset_stale_len =
		memdev_read_req(f->chreset_stale, OBMF_MEMDEV_READ, 8, 8);
	answers = fake_count(f, FAKE_SEND, 1, 1);
	KUNIT_ASSERT_EQ(test, obmf_core_resume(f->core), 0);
	flush_workqueue(f->core->wq);
	flush_work(&chan(f, 1)->reset_work);
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, f->chresets, 2);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_RESETS), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_RESET_DROPPED), 1);
	/* no answer to the read the device dropped with the reset */
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 1, 1), answers);
}

/*
 * The same window for the channel reset: an unplug that checks just
 * before the channel reset starts stops it there, no CHANNEL_RESET
 * written to the gone device
 */
static void obmf_test_md_ch_reset_unplug_race(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);

	md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->chreset_nr, 1);
	test_gone_hooks(test, chan(f, 1));
	md_lose_answer_nowait(f);
	KUNIT_ASSERT_TRUE(test, test_wait(&test_gone_in));
	f->attached = false;
	fake_unbind(f);
	KUNIT_EXPECT_EQ(test, f->chresets, 0);
}

/*
 * A channel reset whose RESET_DONE never comes: the failure is reported
 * and counted once, as the channel's reset failed, nothing wider follows,
 * and the channel is served as it is, its next read answered
 */
static void obmf_test_md_ch_reset_failed_served(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct test_log *log = md_log_text(test, f, "reset failed");
	struct fake_rec *r;

	md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->chreset_nr, 1);
	WRITE_ONCE(f->chreset_never, true);
	md_lose_answer(f, 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_RESET_FAILED), 1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "reset failed"), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_RESETS), 0);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);
	KUNIT_EXPECT_FALSE(test, chan(f, 1)->reset_drop);
	r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
}

/*
 * A channel reset the device does not confirm needs a reset, one
 * change; an answer the channel sends after
 * it ends it, one change. A suspend and a resume between keep it and
 * send nothing.
 */
static void obmf_test_md_state_reset_failed(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct device *dev = state_dev(test, f);
	struct fake_rec *r;

	md_load_on(f, 1, NULL, 0, 0xa1);
	flush_work(&f->core->state_work);
	state_watch(test, f);
	WRITE_ONCE(f->chreset_nr, 1);
	WRITE_ONCE(f->chreset_never, true);
	md_lose_answer(f, 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_RESET_FAILED), 1);
	state_check(test, dev, "needs_reset");
	state_sent(test, f->core, "OBMF_STATE=needs_reset");

	KUNIT_EXPECT_EQ(test, obmf_core_quiesce(f->core), 0);
	KUNIT_ASSERT_EQ(test, obmf_core_resume(f->core), 0);
	flush_workqueue(f->core->wq);
	state_check(test, dev, "needs_reset");
	state_sent(test, f->core, "OBMF_STATE=needs_reset");

	r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	state_wait_n(test, 2);
	state_check(test, dev, "live");
	state_sent(test, f->core, "OBMF_STATE=needs_reset OBMF_STATE=live");
}

/* A later channel reset the device confirms ends a failed one */
static void obmf_test_md_state_reset_ok(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct device *dev = state_dev(test, f);

	md_load_on(f, 1, NULL, 0, 0xa1);
	flush_work(&f->core->state_work);
	state_watch(test, f);
	WRITE_ONCE(f->chreset_nr, 1);
	WRITE_ONCE(f->chreset_never, true);
	md_lose_answer(f, 1);
	state_sent(test, f->core, "OBMF_STATE=needs_reset");
	WRITE_ONCE(f->chreset_never, false);
	md_lose_answer(f, 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_RESETS), 1);
	state_check(test, dev, "live");
	state_sent(test, f->core, "OBMF_STATE=needs_reset OBMF_STATE=live");
}

/*
 * With channel 0 held the channel reset fails at its channel 0 read,
 * refused: one change to "needs_reset"; the late reply ends the hold and
 * the failed reset keeps the value, so nothing is sent; an answer on the
 * channel then ends it
 */
static void obmf_test_md_state_held_over_reset(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct device *dev = state_dev(test, f);
	struct fake_rec *r;
	int held;

	md_load_on(f, 1, NULL, 0, 0xa1);
	flush_work(&f->core->state_work);
	state_watch(test, f);
	WRITE_ONCE(f->chreset_nr, 1);
	state_hold_ch0(test, f, 3 * OBMF_DEFAULT_TIMEOUT_MS, false);
	md_lose_answer(f, 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_RESET_FAILED), 1);
	KUNIT_EXPECT_TRUE(test, state_held(f->core));
	state_check(test, dev, "needs_reset");
	state_sent(test, f->core, "OBMF_STATE=needs_reset");

	KUNIT_ASSERT_EQ(test,
			read_poll_timeout(state_held, held, !held, 1000,
					  FAKE_WAIT_MS * 1000, false, f->core),
			0);
	state_check(test, dev, "needs_reset");
	state_sent(test, f->core, "OBMF_STATE=needs_reset");

	r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	state_wait_n(test, 2);
	state_check(test, dev, "live");
	state_sent(test, f->core, "OBMF_STATE=needs_reset OBMF_STATE=live");
}

static struct obmf_fake *md_state_win_f;
static struct obmf_channel *md_state_win_ch;
static long md_state_win_answers;

static long md_state_answers(struct obmf_channel *ch)
{
	return atomic_long_read(&ch->cnt[OBMF_CH_TX_ANSWERS]);
}

/*
 * Between the reset's enable of the request work and its result: a read
 * the device sends after the reset, answered there
 */
static void md_state_win_hook(struct obmf_channel *ch)
{
	struct obmf_fake *f = md_state_win_f;
	long n;
	u8 req[7];

	if (!f || ch != md_state_win_ch)
		return;
	md_state_win_f = NULL;
	n = md_state_answers(ch);
	fake_inject(f, ch->info.number, 0, req,
		    memdev_read_req(req, OBMF_MEMDEV_READ, 0, 8));
	read_poll_timeout(md_state_answers, md_state_win_answers,
			  md_state_win_answers > n, 1000, FAKE_WAIT_MS * 1000,
			  false, ch);
	md_state_win_answers -= n;
}

static void md_state_win_off(void *data)
{
	WRITE_ONCE(obmf_core_kunit_ch_reset_hook, NULL);
	md_state_win_f = NULL;
}

/*
 * An answer sent while the failed reset still runs, after it let the
 * request work run again, ends the failure: the reset records it before
 * that, so the value is "live", and a change sent ends with it
 */
static void obmf_test_md_state_reset_window(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct device *dev = state_dev(test, f);

	md_load_on(f, 1, NULL, 0, 0xa1);
	flush_work(&f->core->state_work);
	state_watch(test, f);
	WRITE_ONCE(f->chreset_nr, 1);
	WRITE_ONCE(f->chreset_never, true);
	md_state_win_ch = chan(f, 1);
	md_state_win_answers = 0;
	md_state_win_f = f;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, md_state_win_off, NULL),
			0);
	WRITE_ONCE(obmf_core_kunit_ch_reset_hook, md_state_win_hook);
	md_lose_answer(f, 1);
	WRITE_ONCE(obmf_core_kunit_ch_reset_hook, NULL);
	KUNIT_EXPECT_NULL(test, md_state_win_f);
	KUNIT_EXPECT_EQ(test, md_state_win_answers, 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_RESET_FAILED), 1);
	state_check(test, dev, "live");
	/* The failure may be sent before the answer ends it */
	flush_work(&f->core->state_work);
	state_seen_either(test, "", "OBMF_STATE=needs_reset OBMF_STATE=live");
}

/*
 * A channel reset whose RESET_DONE never comes fails after its bound,
 * logged, and the channel is served as it is: the write kept
 * CHANNEL_ENABLE (in Errata 1 (3 Dec 2026), the switch-on after it), so whether
 * the device took it or not the channel is on, nothing else is written,
 * and the image is kept
 */
static void obmf_test_md_reset_restore(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct fake_rec *r;
	int writes, i;
	ktime_t t;

	md_load_on(f, 1, NULL, 0, 0xa1);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 1);
	WRITE_ONCE(f->chreset_nr, 1);
	WRITE_ONCE(f->chreset_never, true);
	t = ktime_get();
	md_lose_answer(f, 1);
	KUNIT_EXPECT_GE(test, ktime_ms_delta(ktime_get(), t),
			OBMF_DEFAULT_TIMEOUT_MS - 20);
	KUNIT_EXPECT_LT(test, ktime_ms_delta(ktime_get(), t),
			2 * OBMF_DEFAULT_TIMEOUT_MS);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_RESET_FAILED), 1);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);
	obmf_memdev_host_kunit_flush(chan(f, 1)->fdev);
	writes = ch0_writes(f);
	/*
	 * the switch-on, then the reset write, ENABLE kept; in
	 * Errata 1 (3 Dec 2026) the reset alone and the switch-on again, as the
	 * device may have taken the reset
	 */
	KUNIT_EXPECT_EQ(test, writes, 2 + FAKE_RESWITCH);
	KUNIT_EXPECT_EQ(test, md_write_val(f, 1), FAKE_RESET_ON);
	for (i = 0; i < writes; i++)
		KUNIT_EXPECT_NE(test, md_write_val(f, i), FAKE_SW_OFF);
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 4, 0xa1, MD_RD));
}

/*
 * Channel resets that did not cure the channel give way to nothing wider:
 * each lost answer resets the channel again (four in a row here, no
 * answer sent whole between), which releases the device's read, and the
 * next read is answered
 */
static void obmf_test_md_ch_reset_no_escalate(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct fake_rec *r;
	int i, on;

	md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->chreset_nr, 1);
	for (i = 0; i < 4; i++)
		md_lose_answer(f, 1);
	KUNIT_EXPECT_EQ(test, f->chresets, 4);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_RESETS), 4);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_RESET), 4);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);
	KUNIT_ASSERT_EQ(test,
			read_poll_timeout(md_enabled, on, on, 1000,
					  FAKE_WAIT_MS * 1000, false, f, 1),
			0);
	r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 4, 0xa1, MD_RD));
}

/*
 * A RESET_DONE left set from before, as by an earlier reset whose wait
 * ended first, is cleared before the write: the wait does not take it
 * for this reset's, which the device never completes here. The reset
 * fails after its bound and is not counted done.
 */
static void obmf_test_md_ch_reset_stale_done(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	ktime_t t;

	md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->chreset_nr, 1);
	WRITE_ONCE(f->chreset_never, true);
	scoped_guard(spinlock_irqsave, &f->lock)
		f->mem[fake_ch_off(f, 1) + FAKE_CH_STATUS] |=
			OBMF_CH_STATUS_RESET_DONE;
	t = ktime_get();
	md_lose_answer(f, 1);
	KUNIT_EXPECT_GE(test, ktime_ms_delta(ktime_get(), t),
			OBMF_DEFAULT_TIMEOUT_MS - 20);
	KUNIT_EXPECT_EQ(test, f->chresets, 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_RESETS), 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_RESET_FAILED), 1);
}

/*
 * The start of the drop window: the reset work's test hook stands in for
 * a read the device sends between the lost answer and the work's start
 */
static struct obmf_fake *md_start_f;

static void md_start_hook(struct obmf_core *core)
{
	struct obmf_fake *f = md_start_f;
	u8 req[7];

	if (!f || f->core != core)
		return;
	md_start_f = NULL;
	fake_inject(f, 1, 0, req, memdev_read_req(req, OBMF_MEMDEV_READ, 8, 8));
}

static void md_start_off(void *data)
{
	WRITE_ONCE(obmf_core_kunit_ch_reset_start_hook, NULL);
	md_start_f = NULL;
}

/*
 * A read the device sends after the lost answer, before the reset work
 * starts, reaches the host with the drop on: dropped and counted, neither
 * answered ahead of the CHANNEL_RESET nor left for the discard
 */
static void obmf_test_md_ch_reset_start_drop(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	int answers;

	md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->chreset_nr, 1);
	md_start_f = f;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, md_start_off, NULL), 0);
	WRITE_ONCE(obmf_core_kunit_ch_reset_start_hook, md_start_hook);
	answers = fake_count(f, FAKE_SEND, 1, 1);
	md_lose_answer(f, 1);
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_NULL(test, md_start_f);
	KUNIT_EXPECT_EQ(test, f->chresets, 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_RESET_DROPPED), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_DISCARDED), 0);
	/* the lost answer's send only */
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 1, 1), answers + 1);
}

/*
 * Two reads queued before the first answer fails: the second is not
 * answered ahead of the reset, which the device would take for the lost
 * one's answer; the reset discards it, as the device drops it. One send,
 * one reset.
 */
static void obmf_test_md_ch_reset_queued_left(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct obmf_channel *ch = chan(f, 1);
	unsigned int sends;
	long errs, disc;
	int answers;
	u8 req[7];

	md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->chreset_nr, 1);
	errs = ch_cnt(ch, OBMF_CH_TX_ERRORS);
	disc = ch_cnt(ch, OBMF_CH_DISCARDED);
	answers = fake_count(f, FAKE_SEND, 1, 1);
	sends = READ_ONCE(f->sends);
	WRITE_ONCE(f->send_sleep_chans, BIT(1));
	WRITE_ONCE(f->send_sleep_ret, -EIO);
	WRITE_ONCE(f->send_sleep_ms, 200);
	fake_inject(f, 1, 0, req, memdev_read_req(req, OBMF_MEMDEV_READ, 0, 8));
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	fake_inject(f, 1, 0, req, memdev_read_req(req, OBMF_MEMDEV_READ, 8, 8));
	flush_workqueue(f->core->wq);
	flush_work(&ch->reset_work);
	flush_workqueue(f->core->wq);
	WRITE_ONCE(f->send_sleep_ms, 0);
	WRITE_ONCE(f->send_sleep_ret, 0);
	WRITE_ONCE(f->send_sleep_chans, 0);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 1, 1), answers + 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TX_ERRORS), errs + 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DISCARDED), disc + 1);
	KUNIT_EXPECT_EQ(test, f->chresets, 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RESETS), 1);
}

/*
 * A device that refuses the CHANNEL_RESET write with an error status:
 * the drop ends at that answer, the reset fails at once, not after the
 * RESET_DONE bound, and the channel is served as it is, its next read
 * answered
 */
static void obmf_test_md_ch_reset_refused(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct fake_rec *r;
	ktime_t t;

	md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->chreset_nr, 1);
	WRITE_ONCE(f->chreset_status, OBMF_STATUS_INVALID);
	t = ktime_get();
	md_lose_answer(f, 1);
	KUNIT_EXPECT_LT(test, ktime_ms_delta(ktime_get(), t),
			OBMF_DEFAULT_TIMEOUT_MS / 2);
	KUNIT_EXPECT_EQ(test, f->chresets, 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_RESETS), 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_RESET_FAILED), 1);
	KUNIT_EXPECT_FALSE(test, chan(f, 1)->reset_drop);
	r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
}

/*
 * The end of a channel reset: a read the device sends during the
 * RESET_DONE poll, after the write's answer, waits for the request work;
 * its answer is lost once the reset work lets that work run again. The
 * reset work's test-only hook there waits until the loss set the drop.
 */
static struct obmf_fake *md_end_f;
static bool md_end_sent;

static void md_end_ch0(struct obmf_fake *f, bool write, u32 addr, u8 val)
{
	u8 req[7];

	if (write || md_end_sent || !READ_ONCE(f->chresets) ||
	    addr != fake_ch_off(f, 1) + FAKE_CH_STATUS)
		return;
	md_end_sent = true;
	WRITE_ONCE(f->answer_once, true);
	WRITE_ONCE(f->answer_ret, -EIO);
	fake_inject(f, 1, 0, req, memdev_read_req(req, OBMF_MEMDEV_READ, 8, 8));
}

static bool md_drop_on(struct obmf_channel *ch)
{
	return READ_ONCE(ch->reset_drop);
}

static void md_end_hook(struct obmf_channel *ch)
{
	struct obmf_fake *f = md_end_f;
	bool drop;

	if (!f || chan(f, 1) != ch)
		return;
	md_end_f = NULL;
	read_poll_timeout(md_drop_on, drop, drop, 1000, FAKE_WAIT_MS * 1000,
			  false, ch);
}

static void md_end_off(void *data)
{
	struct obmf_fake *f = data;

	WRITE_ONCE(obmf_core_kunit_ch_reset_hook, NULL);
	f->ch0_hook = NULL;
	md_end_f = NULL;
}

/*
 * An answer lost just as the channel reset lets the request work run
 * again is a trigger of its own: a second reset, which ends the drop the
 * loss set; the next read is answered
 */
static void obmf_test_md_ch_reset_coalesce_end(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct obmf_channel *ch = chan(f, 1);
	struct fake_rec *r;
	long drops;
	int answers, on;

	md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->chreset_nr, 1);
	drops = ch_cnt(ch, OBMF_CH_RESET_DROPPED);
	md_end_f = f;
	md_end_sent = false;
	f->ch0_hook = md_end_ch0;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, md_end_off, f),
			0);
	WRITE_ONCE(obmf_core_kunit_ch_reset_hook, md_end_hook);
	md_lose_answer(f, 1);
	flush_work(&ch->reset_work);
	flush_workqueue(f->core->wq);
	WRITE_ONCE(obmf_core_kunit_ch_reset_hook, NULL);
	f->ch0_hook = NULL;
	KUNIT_EXPECT_TRUE(test, md_end_sent);
	KUNIT_EXPECT_NULL(test, md_end_f);
	KUNIT_EXPECT_EQ(test, f->chresets, 2);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RESETS), 2);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ch->reset_due));
	KUNIT_EXPECT_FALSE(test, md_drop_on(ch));
	KUNIT_ASSERT_EQ(test,
			read_poll_timeout(md_enabled, on, on, 1000,
					  FAKE_WAIT_MS * 1000, false, f, 1),
			0);
	answers = fake_count(f, FAKE_SEND, 1, 1);
	r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 1, 1), answers + 1);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RESET_DROPPED), drops);
}

/*
 * A read left for a channel reset that the unbind stops before it starts
 * is answered at the unbind, with the default answer. The test disables
 * the reset work first, as the unbind's own disable_work_sync() stops a
 * reset queued and not started.
 */
static void obmf_test_md_ch_reset_unbind_left(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct obmf_channel *ch = chan(f, 1);
	unsigned int sends;
	long errs, e;
	int answers;
	u8 req[7];

	md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->chreset_nr, 1);
	disable_work_sync(&ch->reset_work);
	errs = ch_cnt(ch, OBMF_CH_TX_ERRORS);
	answers = fake_count(f, FAKE_SEND, 1, 1);
	sends = READ_ONCE(f->sends);
	WRITE_ONCE(f->send_sleep_chans, BIT(1));
	WRITE_ONCE(f->send_sleep_ret, -EIO);
	WRITE_ONCE(f->send_sleep_ms, 200);
	fake_inject(f, 1, 0, req, memdev_read_req(req, OBMF_MEMDEV_READ, 0, 8));
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	fake_inject(f, 1, 0, req, memdev_read_req(req, OBMF_MEMDEV_READ, 8, 8));
	KUNIT_ASSERT_EQ(test,
			read_poll_timeout(ch_cnt, e, e > errs, 1000,
					  FAKE_WAIT_MS * 1000, false, ch,
					  OBMF_CH_TX_ERRORS),
			0);
	flush_workqueue(f->core->wq);
	WRITE_ONCE(f->send_sleep_ms, 0);
	WRITE_ONCE(f->send_sleep_ret, 0);
	WRITE_ONCE(f->send_sleep_chans, 0);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ch->reset_due));
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 1, 1), answers + 1);
	fake_unbind(f);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 1, 1), answers + 2);
	KUNIT_EXPECT_EQ(test, md_status(last_answer(f, 1)), OBMF_STATUS_BUSY);
}

/*
 * The reads of _queued_left, the second one too short to decode: its
 * invalid answer, owed, is not sent ahead of the reset either; the reset
 * discards it
 */
static void obmf_test_md_ch_reset_invalid_left(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct obmf_channel *ch = chan(f, 1);
	long errs, disc, bad, dflt;
	unsigned int sends;
	int answers;
	u8 req[7];

	md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->chreset_nr, 1);
	bad = if_cnt(f->core, OBMF_IF_RX_MALFORMED);
	errs = ch_cnt(ch, OBMF_CH_TX_ERRORS);
	disc = ch_cnt(ch, OBMF_CH_DISCARDED);
	dflt = ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS);
	answers = fake_count(f, FAKE_SEND, 1, 1);
	sends = READ_ONCE(f->sends);
	WRITE_ONCE(f->send_sleep_chans, BIT(1));
	WRITE_ONCE(f->send_sleep_ret, -EIO);
	WRITE_ONCE(f->send_sleep_ms, 200);
	fake_inject(f, 1, 0, req, memdev_read_req(req, OBMF_MEMDEV_READ, 0, 8));
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	fake_inject(f, 1, 0, req,
		    memdev_read_req(req, OBMF_MEMDEV_READ, 8, 8) - 1);
	flush_workqueue(f->core->wq);
	flush_work(&ch->reset_work);
	flush_workqueue(f->core->wq);
	WRITE_ONCE(f->send_sleep_ms, 0);
	WRITE_ONCE(f->send_sleep_ret, 0);
	WRITE_ONCE(f->send_sleep_chans, 0);
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_RX_MALFORMED), bad + 1);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 1, 1), answers + 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TX_ERRORS), errs + 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS), dflt);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DISCARDED), disc + 1);
	KUNIT_EXPECT_EQ(test, f->chresets, 1);
}

/*
 * The reads of _queued_left, then as many more as fill the queue: the
 * last one's answer is owed, the default answer, and is not sent ahead
 * of the reset either; the reset discards every one
 */
static void obmf_test_md_ch_reset_owed_left(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct obmf_channel *ch = chan(f, 1);
	int n = OBMF_DREQ_RESERVE + OBMF_DREQ_QUEUE_MAX, i;
	long errs, disc, drops, dflt;
	unsigned int sends;
	int answers;
	u8 req[7];

	md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->chreset_nr, 1);
	errs = ch_cnt(ch, OBMF_CH_TX_ERRORS);
	disc = ch_cnt(ch, OBMF_CH_DISCARDED);
	drops = ch_cnt(ch, OBMF_CH_RX_DROPPED);
	dflt = ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS);
	answers = fake_count(f, FAKE_SEND, 1, 1);
	sends = READ_ONCE(f->sends);
	WRITE_ONCE(f->send_sleep_chans, BIT(1));
	WRITE_ONCE(f->send_sleep_ret, -EIO);
	WRITE_ONCE(f->send_sleep_ms, 200);
	fake_inject(f, 1, 0, req, memdev_read_req(req, OBMF_MEMDEV_READ, 0, 8));
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	/* The first read holds a record of the reserve */
	for (i = 0; i < n; i++)
		fake_inject(f, 1, 0, req,
			    memdev_read_req(req, OBMF_MEMDEV_READ, 8 * i, 8));
	flush_workqueue(f->core->wq);
	flush_work(&ch->reset_work);
	flush_workqueue(f->core->wq);
	WRITE_ONCE(f->send_sleep_ms, 0);
	WRITE_ONCE(f->send_sleep_ret, 0);
	WRITE_ONCE(f->send_sleep_chans, 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_DROPPED), drops + 1);
	KUNIT_EXPECT_EQ(test, fake_count(f, FAKE_SEND, 1, 1), answers + 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_TX_ERRORS), errs + 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS), dflt);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DISCARDED), disc + n);
	KUNIT_EXPECT_EQ(test, f->chresets, 1);
}

/*
 * A channel with no image committed long after bind (100 ms here) is
 * reported, once; one whose image came in time is not
 */
static void obmf_test_md_no_image(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct device *dev = &chan(f, 1)->fdev->adev.dev;

	obmf_memdev_host_kunit_image_wait(test);
	device_release_driver(dev);
	KUNIT_ASSERT_EQ(test, device_attach(dev), 1);
	msleep(300);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_MEMDEV_NO_IMAGE), 1);
	device_release_driver(dev);
	KUNIT_ASSERT_EQ(test, device_attach(dev), 1);
	md_load_on(f, 1, NULL, 0, 0xa1);
	msleep(300);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_MEMDEV_NO_IMAGE), 1);
}

/*
 * The spec-literal fake (SLF): a memory device the device consumes and an
 * I2C controller it produces, at @l's offsets, entries @md and @i2c of a
 * table of @n (0: absent). Its bytes are chosen so that a register read
 * one byte off its place is refused: each limit a multiple of 256 with a
 * 0 byte after it, so read one byte on it is 2 or 3; each CONFIG_SIZE
 * below 256 with a first configuration byte of 0, so read one byte on it
 * is 0; the memory device's ERASE_SIZE 4 followed by a MAX_READ_SIZE of
 * 512 (04 00 00 02), so read one byte on its ERASE_SIZE is 0; the byte
 * after CHANNEL_CONTROL's low byte 0.
 */
static const u8 lay_md_cfg[16] = {
	/* Table 87: CAPABILITIES 0, DEVICE_SIZE 4 KiB */
	0x00,
	0x00,
	0x00,
	0x00,
	0x00,
	0x10,
	0x00,
	0x00,
	/* ERASE_SIZE 4 KiB, MAX_READ_SIZE 512, MAX_WRITE_SIZE, reserved */
	0x04,
	0x00,
	0x00,
	0x02,
	0x00,
	0x00,
	0x00,
	0x00,
};

#define LAY_MD_REQ 512
#define LAY_MD_RESP 768
#define LAY_I2C_REQ 768
#define LAY_I2C_RESP 512

static struct obmf_fake *lay_slf(struct kunit *test, const struct lay_lit *l,
				 int n, u8 md, u8 i2c)
{
	const struct lay_ch c[] = {
		{ md, OBMF_TYPE_MEMDEV, OBMF_ROLE_CONSUMER, LAY_OK, 0,
		  LAY_MD_REQ, LAY_MD_RESP, lay_md_cfg, sizeof(lay_md_cfg) },
		{ i2c, OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, LAY_OK,
		  0x01, LAY_I2C_REQ, LAY_I2C_RESP, lay_i2c_cfg,
		  sizeof(lay_i2c_cfg) },
	};
	/* no transport cut below the limits */
	struct obmf_fake *f = fake_create(test, 1024, 0);

	lay_image(f, l, n, c, ARRAY_SIZE(c), 0);
	return f;
}

/*
 * The SLF of the build's layout, bound: channel 1 the memory device. In
 * Errata 1 (3 Dec 2026) both channels report RUNTIME_CONFIG_SUPPORTED, as our
 * gadget's memory device channel does (lay_image()), and the I2C
 * channel's enable is taken: CHANNEL_ENABLED set, nothing pending in
 * CHANNEL_CONTROL
 */
static struct obmf_fake *lay_slf_bound(struct kunit *test)
{
	struct obmf_fake *f = lay_slf(test, lay_built(), 2, 1, 2);
	const bool e1 = !IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0);

	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_ASSERT_TRUE(test, md_bound_on(f, 1));
	if (e1) {
		guard(spinlock_irqsave)(&f->lock);
		*fake_ctl(f, 2) &= ~OBMF_CH_CONTROL_ENABLE;
	}
	return f;
}

/*
 * Discovery of the SLF: one channel; two; two with the first entry 0,
 * absent; the table's last two of 255 entries, the index at the field's
 * maximum. Each channel as its header gives it, the limits less what the
 * text counts beyond the payload, the configuration from
 * CONFIGURATION_DATA's start; each header and each configuration read
 * once, where the text puts them, and the table read from its start
 * once.
 */
static void obmf_test_layout_discover(struct kunit *test)
{
	static const struct {
		int n;
		u8 md, i2c;
	} rows[] = {
		{ 1, 1, 0 },
		{ 2, 1, 2 },
		{ 2, 0, 2 },
		{ 255, 254, 255 },
	};
	const struct lay_lit *l = lay_built();
	struct obmf_channel *ch;
	struct obmf_fake *f;
	int i, nr, found;
	u16 md_st = LAY_OK;
	u32 off;

	/* Errata 1 (3 Dec 2026): RUNTIME_CONFIG_SUPPORTED too (lay_image()) */
	if (l->status_len == 2)
		md_st |= OBMF_CH_STATUS_RUNTIME_SUPPORTED;
	for (i = 0; i < ARRAY_SIZE(rows); i++) {
		f = lay_slf(test, l, rows[i].n, rows[i].md, rows[i].i2c);
		KUNIT_ASSERT_EQ_MSG(test, fake_bind(f), 0, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, disc_reads_at(f, l->table), 1,
				    "row %d", i);
		found = 0;
		for (nr = 1; nr < OBMF_NR_CHANNELS; nr++)
			found += !!f->core->chans[nr];
		KUNIT_EXPECT_EQ_MSG(test, found, !!rows[i].md + !!rows[i].i2c,
				    "row %d", i);
		if (rows[i].md) {
			nr = rows[i].md;
			ch = f->core->chans[nr];
			KUNIT_ASSERT_NOT_NULL_MSG(test, ch, "row %d", i);
			off = lay_off(f, l, nr);
			KUNIT_EXPECT_EQ(test, ch->hdr_off, off);
			KUNIT_EXPECT_EQ(test, ch->info.type, OBMF_TYPE_MEMDEV);
			KUNIT_EXPECT_STREQ(test, ch->info.name, "sl-ch");
			KUNIT_EXPECT_EQ(test, ch->status, md_st);
			KUNIT_EXPECT_EQ(test, ch->control, 0);
			KUNIT_EXPECT_EQ(test, ch->info.max_req,
					LAY_MD_REQ - l->limit_hdr);
			KUNIT_EXPECT_EQ(test, ch->info.max_resp,
					LAY_MD_RESP - l->limit_hdr);
			KUNIT_EXPECT_EQ(test, ch->info.config_len,
					sizeof(lay_md_cfg));
			KUNIT_EXPECT_MEMEQ(test, ch->info.config, lay_md_cfg,
					   sizeof(lay_md_cfg));
			KUNIT_EXPECT_EQ(test, lay_reads(f, off, l->hdr_len), 1);
			KUNIT_EXPECT_EQ(test,
					lay_reads(f, off + l->hdr_len,
						  sizeof(lay_md_cfg)),
					1);
			KUNIT_EXPECT_TRUE_MSG(test, md_bound_on(f, nr),
					      "row %d", i);
		}
		if (rows[i].i2c) {
			nr = rows[i].i2c;
			ch = f->core->chans[nr];
			KUNIT_ASSERT_NOT_NULL_MSG(test, ch, "row %d", i);
			off = lay_off(f, l, nr);
			KUNIT_EXPECT_EQ(test, ch->hdr_off, off);
			KUNIT_EXPECT_EQ(test, ch->info.type,
					OBMF_TYPE_I2C_CONTROLLER);
			KUNIT_EXPECT_EQ(test, ch->control, 0x01);
			KUNIT_EXPECT_EQ(test, ch->info.max_req,
					LAY_I2C_REQ - l->limit_hdr);
			KUNIT_EXPECT_EQ(test, ch->info.max_resp,
					LAY_I2C_RESP - l->limit_hdr);
			KUNIT_EXPECT_MEMEQ(test, ch->info.config, lay_i2c_cfg,
					   sizeof(lay_i2c_cfg));
			KUNIT_EXPECT_EQ(test, lay_reads(f, off, l->hdr_len), 1);
			KUNIT_EXPECT_EQ(test,
					lay_reads(f, off + l->hdr_len,
						  sizeof(lay_i2c_cfg)),
					1);
		}
	}
}

/*
 * CHANNEL_STATUS and CHANNEL_CONTROL kept whole, each read by its own
 * width, and CONFIG_STATUS's lock bits: in Errata 1 the high byte of
 * each register is kept (CHANNEL_STATUS[8] and [9]), and the lock
 * capability and the lock come from CONFIG_STATUS's low byte, not its
 * high one. In the 1.0.0 layout each register is one byte: CHANNEL_CONTROL
 * is not read as CHANNEL_STATUS's high byte, nor CHANNEL_SPECIFIC_STATUS
 * as CHANNEL_CONTROL's, so the discovery's debug line prints the bytes
 * it printed before; and CONFIG_STATUS is not kept.
 */
static void obmf_test_layout_status_bits(struct kunit *test)
{
	static const struct {
		u16 cfg_st;
		bool supported, locked;
	} rows[] = {
		{ 0x0003, true, true },	  { 0x0001, true, false },
		{ 0x0002, false, true },  { 0x0300, false, false },
		{ 0xfffc, false, false },
	};
	const u16 st = LAY_OK | OBMF_CH_STATUS_ENABLED |
		       OBMF_CH_STATUS_RUNTIME_SUPPORTED;
	const u16 ctl = OBMF_CH_CONTROL_ENABLE | BIT(8);
	const struct lay_lit *l = lay_built();
	const bool v100 = IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0);
	struct obmf_channel *ch;
	struct obmf_fake *f;
	u8 *h;
	int i;

	for (i = 0; i < ARRAY_SIZE(rows); i++) {
		f = lay_slf(test, l, 2, 1, 2);
		/* channel 2, the I2C channel the device switches on */
		h = f->mem + lay_off(f, l, 2);
		h[l->spec_status] = 0x5a;
		if (v100) {
			/* one byte, VENDOR_CONFIGURATION_OFFSET after it */
			f->mem[l->config_status] = (u8)rows[i].cfg_st;
		} else {
			put_unaligned_le16(rows[i].cfg_st,
					   f->mem + l->config_status);
			put_unaligned_le16(st, h + l->status);
			put_unaligned_le16(ctl, h + l->control);
		}
		KUNIT_ASSERT_EQ_MSG(test, fake_bind(f), 0, "row %d", i);
		ch = f->core->chans[2];
		KUNIT_ASSERT_NOT_NULL_MSG(test, ch, "row %d", i);
		if (v100) {
			KUNIT_EXPECT_EQ_MSG(test, ch->status, h[l->status],
					    "row %d", i);
			KUNIT_EXPECT_EQ_MSG(test, ch->status, LAY_OK, "row %d",
					    i);
			KUNIT_EXPECT_EQ_MSG(test, ch->control, h[l->control],
					    "row %d", i);
			KUNIT_EXPECT_EQ_MSG(test, ch->control,
					    OBMF_CH_CONTROL_ENABLE, "row %d",
					    i);
			KUNIT_EXPECT_FALSE_MSG(test, f->core->lock_supported,
					       "row %d", i);
			KUNIT_EXPECT_FALSE_MSG(test, f->core->manuf_locked,
					       "row %d", i);
			continue;
		}
		KUNIT_EXPECT_EQ_MSG(test, ch->status, st, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, ch->control, ctl, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, f->core->lock_supported,
				    rows[i].supported, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, f->core->manuf_locked, rows[i].locked,
				    "row %d", i);
	}
}

/*
 * The switch of a channel the host switches: in the 1.0.0 layout one
 * write of CHANNEL_ENABLE; in Errata 1 (3 Dec 2026), Issues 6 and 7, an apply,
 * checked first and confirmed after. ap_seq() writes channel 0's
 * requests from log record @from on as text, each address relative to
 * channel @nr's header: "R<off>/<len>" a read, "W<off>:<bytes>" a write;
 * one outside the header "A<addr>".
 */
static void ap_seq(struct obmf_fake *f, int nr, int from, char *buf,
		   size_t size)
{
	u32 hdr = fake_ch_off(f, nr), addr;
	const char *sep = "";
	struct fake_rec *r;
	size_t n = 0, len;
	int i = from - 1;
	bool w;

	buf[0] = '\0';
	while ((i = fake_find(f, i + 1, FAKE_SEND, 0, 0)) >= 0 && n < size) {
		r = &f->log[i];
		addr = get_unaligned_le32(r->msg + 6);
		w = r->msg[4] == FAKE_SHORT_WRITE;
		if (addr < hdr || addr >= hdr + FAKE_CH_HDR_LEN)
			n += scnprintf(buf + n, size - n, "%sA%x", sep, addr);
		else
			n += scnprintf(buf + n, size - n, "%s%c%x", sep,
				       w ? 'W' : 'R', addr - hdr);
		sep = " ";
		if (w) {
			len = min_t(size_t, get_unaligned_le16(r->msg + 2) - 6,
				    8);
			n += scnprintf(buf + n, size - n, ":%*phN", (int)len,
				       r->msg + 10);
		} else {
			n += scnprintf(buf + n, size - n, "/%u",
				       get_unaligned_le16(r->msg + 10));
		}
	}
}

/* The requests one switch on (@on) or off sends, as ap_seq() writes them */
static void ap_sw(char *buf, size_t size, bool on)
{
	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		snprintf(buf, size, "W%x:%02x", OBMF_CH_CONTROL, on ? 1 : 0);
	else
		snprintf(buf, size, "R%x/4 W%x:%02x00 R%x/2 R%x/2",
			 OBMF_CH_STATUS, OBMF_CH_CONTROL, on ? 5 : 4,
			 OBMF_CH_CONTROL, OBMF_CH_STATUS);
}

/* ap_seq() from @from on equals @n switches, each on as @on[k] says */
static void ap_expect(struct kunit *test, struct obmf_fake *f, int from,
		      const bool *on, int n, const char *what)
{
	char got[256], want[256], one[64];
	size_t k = 0;
	int i;

	want[0] = '\0';
	for (i = 0; i < n; i++) {
		ap_sw(one, sizeof(one), on[i]);
		k += scnprintf(want + k, sizeof(want) - k, "%s%s", i ? " " : "",
			       one);
	}
	ap_seq(f, 1, from, got, sizeof(got));
	KUNIT_EXPECT_STREQ_MSG(test, got, want, "%s", what);
}

/* Another party's CHANNEL_CONTROL bits of channel @nr, set and cleared */
static void ap_ctl(struct obmf_fake *f, int nr, u16 set, u16 clear)
{
	u8 *c;

	guard(spinlock_irqsave)(&f->lock);
	c = fake_ctl(f, nr);
	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		*c = (*c & ~clear) | set;
	else
		put_unaligned_le16((get_unaligned_le16(c) & ~clear) | set, c);
}

/* Channel @nr's CHANNEL_STATUS bits, set and cleared (Errata 1) */
static void ap_st(struct obmf_fake *f, int nr, u16 set, u16 clear)
{
	guard(spinlock_irqsave)(&f->lock);
	fake_st_bits(f, nr, set, clear);
}

/* The next retrying switch of @ch checks the device, the interval kept */
static void ap_due(struct obmf_channel *ch)
{
	guard(mutex)(&ch->ctl_lock);
	ch->defer_next = jiffies;
}

static unsigned int ap_defer_ms(struct obmf_channel *ch)
{
	guard(mutex)(&ch->ctl_lock);
	return ch->deferring ? ch->defer_ms : 0;
}

/*
 * The device checks of switches of channel @nr: reads of its
 * CHANNEL_STATUS and CHANNEL_CONTROL in one, which only an
 * Errata 1 (3 Dec 2026) switch makes
 */
static int ap_checks(struct obmf_fake *f, int nr)
{
	return lay_reads(f, fake_ch_off(f, nr) + FAKE_CH_STATUS,
			 OBMF_CH_STATUS_LEN + OBMF_CH_CONTROL_LEN);
}

#define AP_FIRST "switch deferred, other"
#define AP_STILL "still deferred after"
#define AP_UNBIND "left on, other party"
#define AP_DEMOTED "runtime configuration not available"

/*
 * The memory device host's switches on the wire: on at the first commit,
 * off and on around the next one, off at unbind, each as ap_sw() gives
 * it; the device has the channel on after each on and serves the new
 * image after the swap. No write sets CHANNEL_RESET with
 * APPLY_CONFIGURATION, and on a device that cannot lock its
 * configuration CONFIG_CONTROL is never read.
 */
static void obmf_test_apply_wire(struct kunit *test)
{
	static const bool on[] = { true }, swap[] = { false, true },
			  off[] = { false };
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct fake_rec *r;
	int from, i;
	u8 v;

	from = fake_nlog(f);
	md_load_on(f, 1, NULL, 0, 0xa1);
	ap_expect(test, f, from, on, 1, "first commit");
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(chan(f, 1)->may_be_on));
	from = fake_nlog(f);
	md_load_on(f, 1, NULL, 0, 0xa2);
	ap_expect(test, f, from, swap, 2, "swap");
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 4, 0xa2, MD_RD));
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_SWITCH_DEFERRED), 0);
	from = fake_nlog(f);
	fake_unbind(f);
	ap_expect(test, f, from, off, 1, "unbind");
	KUNIT_EXPECT_FALSE(test, md_enabled(f, 1));
	for (i = 0; i < ch0_writes(f); i++) {
		v = md_write_val(f, i);
		KUNIT_EXPECT_NE_MSG(test,
				    v & OBMF_CH_CONTROL_RESET &&
					    v & OBMF_CH_CONTROL_APPLY,
				    true, "write %d", i);
	}
	if (!IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		KUNIT_EXPECT_EQ(test, lay_reads(f, OBMF_CH0_CONFIG_CONTROL, 2),
				0);
}

/*
 * Errata 1 (3 Dec 2026), Issue 7, Table 65: a switch writes nothing while
 * CHANNEL_CONTROL holds CHANNEL_ENABLE, CHANNEL_RESET,
 * APPLY_CONFIGURATION, MANUF_CONFIG_LOCK_REQUEST or
 * RUNTIME_CONFIG_DISABLE of another party: the commit's switch on is
 * deferred, counted, logged once, and its retries go on past
 * OBMF_MEMDEV_TRIES until the bit clears, then the switch on goes out.
 * CLEAR_CHANNEL_ERROR and a reserved bit defer nothing. In the 1.0.0
 * layout the switch is written at once whatever the register holds.
 */
static void obmf_test_apply_quiet(struct kunit *test)
{
	static const struct {
		u16 bit;
		bool defers;
	} rows[] = {
		{ OBMF_CH_CONTROL_ENABLE, true },
		{ OBMF_CH_CONTROL_RESET, true },
		{ OBMF_CH_CONTROL_APPLY, true },
		{ OBMF_CH_CONTROL_LOCK_REQ, true },
		{ OBMF_CH_CONTROL_RUNTIME_DISABLE, true },
		{ OBMF_CH_CONTROL_CLEAR_ERROR, false },
		{ BIT(6), false },
	};
	const bool v100 = IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0);
	struct test_log *log = NULL;
	struct obmf_channel *ch;
	struct obmf_fake *f;
	long failed, deferred;
	int i, w, n, ret;
	bool defers;

	for (i = 0; i < ARRAY_SIZE(rows); i++) {
		f = md_create(test, &md_dflt);
		ch = chan(f, 1);
		log = log ? test_log_start(test, f->tp.dev) :
			    test_log_case(test, f->tp.dev);
		defers = rows[i].defers && !v100;
		ap_ctl(f, 1, rows[i].bit, 0);
		md_load_on(f, 1, NULL, 0, 0xa1);
		KUNIT_EXPECT_EQ_MSG(test, ch0_writes(f), defers ? 0 : 1,
				    "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, ch_cnt(ch, OBMF_CH_SWITCH_DEFERRED),
				    defers ? 1 : 0, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, READ_ONCE(ch->may_be_on), !defers,
				    "row %d", i);
		if (defers) {
			/* six retries, none a try */
			for (n = 0; n < 6; n++) {
				ap_due(ch);
				msleep(OBMF_DEFAULT_TIMEOUT_MS / 4);
			}
			failed = ev_cnt(f->core, OBMF_EV_SWITCH_FAILED);
			deferred = ch_cnt(ch, OBMF_CH_SWITCH_DEFERRED);
			KUNIT_EXPECT_EQ_MSG(test, ch0_writes(f), 0, "row %d",
					    i);
			KUNIT_EXPECT_GE_MSG(test, deferred, 4, "row %d", i);
			KUNIT_EXPECT_EQ_MSG(test, failed, 0, "row %d", i);
			ap_ctl(f, 1, 0, rows[i].bit);
			ap_due(ch);
			ret = read_poll_timeout(ch0_writes, w, w > 0, 1000,
						FAKE_WAIT_MS * 1000, false, f);
			KUNIT_EXPECT_EQ_MSG(test, ret, 0, "row %d", i);
		}
		KUNIT_EXPECT_EQ_MSG(test, md_write_val(f, 0), FAKE_SW_ON,
				    "row %d", i);
		KUNIT_EXPECT_TRUE_MSG(test, md_enabled(f, 1), "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, test_log_lines(test, log, AP_FIRST),
				    defers ? 1 : 0, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, test_log_lines(test, log, AP_STILL),
				    0, "row %d", i);
		fake_unbind(f);
	}
}

/*
 * Errata 1 (3 Dec 2026), Issue 6: on a device that can lock its configuration
 * and has not (MANUF_CONFIG_LOCK_SUPPORTED 1, MANUF_CONFIG_LOCKED 0), as
 * discovery read it, a switch also reads CONFIG_CONTROL, and writes
 * nothing while it holds MANUF_PERSIST_ON_APPLY, APPLY_CONFIGURATION,
 * MANUF_CONFIG_LOCK_REQUEST or MANUF_CONFIG_LOCK_COMMIT; channel 0's
 * RUNTIME_CONFIG_DISABLE defers nothing. A device that cannot lock, or
 * has locked, gets no CONFIG_CONTROL read and its switch whatever the
 * register holds. In the 1.0.0 layout neither is read.
 */
static void obmf_test_apply_config_control(struct kunit *test)
{
	static const struct {
		bool supported, locked;
		u16 cc;
		bool defers;
	} rows[] = {
		{ true, false, OBMF_CH0_CONTROL_PERSIST_ON_APPLY, true },
		{ true, false, OBMF_CH0_CONTROL_APPLY, true },
		{ true, false, OBMF_CH0_CONTROL_LOCK_REQ, true },
		{ true, false, OBMF_CH0_CONTROL_LOCK_COMMIT, true },
		{ true, false, OBMF_CH0_CONTROL_RUNTIME_DISABLE, false },
		{ true, false, 0, false },
		{ true, true, 0x1f, false },
		{ false, false, 0x1f, false },
	};
	const bool v100 = IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0);
	struct obmf_fdev *fdev;
	struct obmf_fake *f;
	bool read, defers;
	int i, ret;
	u16 cs;
	u8 *m;

	for (i = 0; i < ARRAY_SIZE(rows); i++) {
		f = md_create(test, &md_dflt);
		fdev = chan(f, 1)->fdev;
		if (!v100) {
			/* discovery's copy, and the register it read */
			f->core->lock_supported = rows[i].supported;
			f->core->manuf_locked = rows[i].locked;
			cs = rows[i].supported ?
				     OBMF_CH0_STATUS_LOCK_SUPPORTED :
				     0;
			if (rows[i].locked)
				cs |= OBMF_CH0_STATUS_MANUF_LOCKED;
			scoped_guard(spinlock_irqsave, &f->lock) {
				m = f->mem;
				put_unaligned_le16(cs,
						   m + OBMF_CH0_CONFIG_STATUS);
				put_unaligned_le16(rows[i].cc,
						   m + OBMF_CH0_CONFIG_CONTROL);
			}
		}
		defers = rows[i].defers && !v100;
		read = !v100 && rows[i].supported && !rows[i].locked;
		ret = obmf_fdev_switch(fdev, true);
		KUNIT_EXPECT_EQ_MSG(test, ret, defers ? -EAGAIN : 0, "row %d",
				    i);
		KUNIT_EXPECT_EQ_MSG(test, ch0_writes(f), defers ? 0 : 1,
				    "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test,
				    lay_reads(f, OBMF_CH0_CONFIG_CONTROL, 2),
				    read ? 1 : 0, "row %d", i);
		fake_unbind(f);
	}
}

/*
 * Errata 1 (3 Dec 2026): the switch waits for APPLY_CONFIGURATION to clear,
 * reading CHANNEL_CONTROL until it does (an apply done after three
 * reads: four), and is taken only when CHANNEL_ENABLED then reads as
 * written: a device that refuses the apply gives -EIO, the record of a
 * switch on kept, no CHANNEL_RESET written; one that never ends the
 * apply gives -ETIMEDOUT within its bound. A switch on with
 * CONFIGURATION_VALID clear after it is reported once. In either layout
 * a failed exchange gives its own errno. In the 1.0.0 layout the knobs
 * of the apply change nothing: one write, 0.
 */
static void obmf_test_apply_confirm(struct kunit *test)
{
	const bool v100 = IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0);
	u32 ctl = OBMF_CH_CONTROL;
	struct obmf_channel *ch;
	struct obmf_fdev *fdev;
	struct obmf_fake *f;
	ktime_t t;
	int ret;

	f = md_create(test, &md_dflt);
	ch = chan(f, 1);
	fdev = ch->fdev;
	ctl += fake_ch_off(f, 1);
	WRITE_ONCE(f->apply_late, 3);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, true), 0);
	KUNIT_EXPECT_EQ(test, lay_reads(f, ctl, 2), v100 ? 0 : 4);
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	WRITE_ONCE(f->apply_late, 0);

	WRITE_ONCE(f->apply_refuse, true);
	ret = obmf_fdev_switch(fdev, false);
	KUNIT_EXPECT_EQ(test, ret, v100 ? 0 : -EIO);
	KUNIT_EXPECT_NE(test, READ_ONCE(ch->may_be_on), v100);
	WRITE_ONCE(f->apply_refuse, false);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, false), 0);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ch->may_be_on));
	WRITE_ONCE(f->apply_refuse, true);
	ret = obmf_fdev_switch(fdev, true);
	KUNIT_EXPECT_EQ(test, ret, v100 ? 0 : -EIO);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ch->may_be_on));
	KUNIT_EXPECT_NE(test, md_enabled(f, 1), !v100);
	WRITE_ONCE(f->apply_refuse, false);

	WRITE_ONCE(f->apply_late, UINT_MAX);
	t = ktime_get();
	ret = obmf_fdev_switch(fdev, false);
	KUNIT_EXPECT_EQ(test, ret, v100 ? 0 : -ETIMEDOUT);
	KUNIT_EXPECT_LT(test, ktime_ms_delta(ktime_get(), t),
			2 * OBMF_DEFAULT_TIMEOUT_MS);
	KUNIT_EXPECT_NE(test, READ_ONCE(ch->may_be_on), v100);
	scoped_guard(spinlock_irqsave, &f->lock) {
		f->apply_late = 0;
		f->late_left = 0;
	}
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, false), 0);
	KUNIT_EXPECT_FALSE(test, md_enabled(f, 1));

	if (!v100)
		ap_st(f, 1, 0, OBMF_CH_STATUS_CONFIG_VALID);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, true), 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_HEALTH), v100 ? 0 : 1);

	WRITE_ONCE(f->ch0_write_ret, -EPIPE);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, false), -EPIPE);
	WRITE_ONCE(f->ch0_write_ret, 0);
	KUNIT_EXPECT_EQ(test, f->chresets, 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RESETS), 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_SWITCH_FAILED), 0);
}

/*
 * A deferral backs off: a retrying switch inside the interval is refused
 * with no channel 0 request; each device check that refuses doubles the
 * interval from 200 ms up to 10 s; a "still deferred" line once the last
 * line is a minute old, then none for another minute. The episode ends
 * and the interval starts again at a switch written, at a check that
 * finds nothing pending whose write fails, at a channel reset written,
 * and at a resume, which also makes the next call check the device at
 * once, inside a long interval: each new episode logs its first line
 * again. In the 1.0.0 layout every call writes.
 */
static void obmf_test_apply_backoff(struct kunit *test)
{
	static const unsigned int ms[] = { 200,	 400,  800,   1600,
					   3200, 6400, 10000, 10000 };
	const bool v100 = IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0);
	struct obmf_channel *ch;
	struct obmf_fdev *fdev;
	struct test_log *log;
	struct obmf_fake *f;
	unsigned int sends;
	int i;

	f = md_create(test, &md_dflt);
	ch = chan(f, 1);
	fdev = ch->fdev;
	log = test_log_case(test, f->tp.dev);
	ap_ctl(f, 1, OBMF_CH_CONTROL_LOCK_REQ, 0);
	if (v100) {
		for (i = 0; i < 3; i++)
			KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, true), 0);
		KUNIT_EXPECT_EQ(test, ch0_writes(f), 3);
		KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_SWITCH_DEFERRED), 0);
		return;
	}
	for (i = 0; i < ARRAY_SIZE(ms); i++) {
		KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, true), -EAGAIN);
		KUNIT_EXPECT_EQ_MSG(test, ap_defer_ms(ch), ms[i], "check %d",
				    i);
		sends = READ_ONCE(f->sends);
		KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, true), -EAGAIN);
		KUNIT_EXPECT_EQ_MSG(test, READ_ONCE(f->sends), sends,
				    "check %d", i);
		ap_due(ch);
	}
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_SWITCH_DEFERRED),
			ARRAY_SIZE(ms));
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_FIRST), 1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_STILL), 0);
	scoped_guard(mutex, &ch->ctl_lock)
		ch->defer_told -= msecs_to_jiffies(61 * MSEC_PER_SEC);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, true), -EAGAIN);
	ap_due(ch);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, true), -EAGAIN);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_STILL), 1);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 0);

	/* a switch written ends the episode */
	ap_ctl(f, 1, 0, OBMF_CH_CONTROL_LOCK_REQ);
	ap_due(ch);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, true), 0);
	KUNIT_EXPECT_EQ(test, ap_defer_ms(ch), 0);
	ap_ctl(f, 1, OBMF_CH_CONTROL_LOCK_REQ, 0);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, false), -EAGAIN);
	KUNIT_EXPECT_EQ(test, ap_defer_ms(ch), 200);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_FIRST), 2);

	/* a channel reset written ends it */
	ap_due(ch);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, false), -EAGAIN);
	KUNIT_EXPECT_EQ(test, ap_defer_ms(ch), 400);
	WRITE_ONCE(f->chreset_nr, 1);
	md_lose_answer(f, 1);
	KUNIT_EXPECT_EQ(test, f->chresets, 1);
	KUNIT_EXPECT_EQ(test, ap_defer_ms(ch), 0);
	/* the reset cleared the selection: another party sets it again */
	ap_ctl(f, 1, OBMF_CH_CONTROL_LOCK_REQ, 0);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, false), -EAGAIN);
	KUNIT_EXPECT_EQ(test, ap_defer_ms(ch), 200);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_FIRST), 3);

	/* a resume ends it, inside a long interval: checked at once */
	for (i = 0; i < 4; i++) {
		ap_due(ch);
		KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, false), -EAGAIN);
	}
	KUNIT_EXPECT_EQ(test, ap_defer_ms(ch), 3200);
	KUNIT_ASSERT_EQ(test, obmf_core_quiesce(f->core), 0);
	KUNIT_ASSERT_EQ(test, obmf_core_resume(f->core), 0);
	sends = READ_ONCE(f->sends);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, false), -EAGAIN);
	KUNIT_EXPECT_GT(test, READ_ONCE(f->sends), sends);
	KUNIT_EXPECT_EQ(test, ap_defer_ms(ch), 200);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_FIRST), 4);

	/* a check that finds nothing pending ends it, its write failing */
	ap_due(ch);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, false), -EAGAIN);
	KUNIT_EXPECT_EQ(test, ap_defer_ms(ch), 400);
	ap_ctl(f, 1, 0, OBMF_CH_CONTROL_LOCK_REQ);
	ap_due(ch);
	WRITE_ONCE(f->ch0_write_ret, -EPIPE);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, false), -EPIPE);
	WRITE_ONCE(f->ch0_write_ret, 0);
	KUNIT_EXPECT_EQ(test, ap_defer_ms(ch), 0);
	ap_ctl(f, 1, OBMF_CH_CONTROL_LOCK_REQ, 0);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, false), -EAGAIN);
	KUNIT_EXPECT_EQ(test, ap_defer_ms(ch), 200);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_FIRST), 5);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_SWITCH_FAILED), 0);
}

/*
 * Two channels deferred at once: each its own interval and its own
 * "still deferred" line
 */
static void obmf_test_apply_backoff_two(struct kunit *test)
{
	static const char *const names[] = { "fru", "fru2" };
	const struct md_cfg c[2] = { md_dflt, md_dflt };
	struct obmf_fake *f = md_create_n(test, c, names, 2);
	struct test_log *log = test_log_case(test, f->tp.dev);
	int i, nr, ret;

	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0)) {
		KUNIT_EXPECT_EQ(test, obmf_fdev_switch(chan(f, 2)->fdev, true),
				0);
		return;
	}
	for (nr = 1; nr <= 2; nr++)
		ap_ctl(f, nr, OBMF_CH_CONTROL_LOCK_REQ, 0);
	for (i = 0; i < 2; i++) {
		for (nr = 1; nr <= 2; nr++) {
			ret = obmf_fdev_switch(chan(f, nr)->fdev, true);
			KUNIT_EXPECT_EQ(test, ret, -EAGAIN);
			ap_due(chan(f, nr));
		}
	}
	KUNIT_EXPECT_EQ(test, ap_defer_ms(chan(f, 1)), 400);
	KUNIT_EXPECT_EQ(test, ap_defer_ms(chan(f, 2)), 400);
	for (nr = 1; nr <= 2; nr++)
		scoped_guard(mutex, &chan(f, nr)->ctl_lock)
			chan(f, nr)->defer_told -=
				msecs_to_jiffies(61 * MSEC_PER_SEC);
	for (nr = 1; nr <= 2; nr++)
		KUNIT_EXPECT_EQ(test, obmf_fdev_switch(chan(f, nr)->fdev, true),
				-EAGAIN);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_FIRST), 2);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_STILL), 2);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "channel 1: " AP_STILL),
			1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "channel 2: " AP_STILL),
			1);
}

/*
 * Errata 1 (3 Dec 2026): a switch that reads RUNTIME_CONFIG_SUPPORTED 0 writes
 * nothing, returns 0, and leaves the channel to the device for the rest
 * of the binding, the record of the switch its CHANNEL_ENABLED; warned
 * once and counted. The memory device host's next commit then swaps the
 * image in place, the device served the new one, with no channel 0
 * request; nothing is reported as a failed switch, and the unbind writes
 * nothing. Variants: before the first switch on, and before a swap's
 * switch off, the device having switched the channel off itself. In the
 * 1.0.0 layout every switch is written.
 */
static void obmf_test_apply_demote(struct kunit *test)
{
	const bool v100 = IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0);
	struct obmf_channel *ch;
	struct test_log *log = NULL;
	struct obmf_fake *f;
	struct fake_rec *r;
	unsigned int sends;
	int first, w;

	for (first = 1; first >= 0; first--) {
		f = md_create(test, &md_dflt);
		ch = chan(f, 1);
		log = log ? test_log_start(test, f->tp.dev) :
			    test_log_case(test, f->tp.dev);
		if (!first)
			md_load_on(f, 1, NULL, 0, 0xa1);
		w = ch0_writes(f);
		if (!v100)
			ap_st(f, 1, 0,
			      OBMF_CH_STATUS_RUNTIME_SUPPORTED |
				      OBMF_CH_STATUS_ENABLED);
		md_load_on(f, 1, NULL, 0, 0xa2);
		KUNIT_EXPECT_EQ_MSG(test, ch0_writes(f) - w,
				    v100 ? (first ? 1 : 2) : 0, "first %d",
				    first);
		KUNIT_EXPECT_EQ_MSG(test, READ_ONCE(ch->dev_switched), !v100,
				    "first %d", first);
		KUNIT_EXPECT_EQ_MSG(test, ch_cnt(ch, OBMF_CH_DEVICE_SWITCHED),
				    v100 ? 0 : 1, "first %d", first);
		KUNIT_EXPECT_EQ_MSG(test, READ_ONCE(ch->may_be_on), v100,
				    "first %d", first);
		r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
		KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
		KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 4, 0xa2, MD_RD));
		sends = READ_ONCE(f->ch_sends[0]);
		w = ch0_writes(f);
		md_load_on(f, 1, NULL, 0, 0xa3);
		if (!v100)
			KUNIT_EXPECT_EQ_MSG(test, READ_ONCE(f->ch_sends[0]),
					    sends, "first %d", first);
		r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
		KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 4, 0xa3, MD_RD));
		KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_SWITCH_FAILED),
				0);
		w = ch0_writes(f);
		fake_unbind(f);
		KUNIT_EXPECT_EQ_MSG(test, ch0_writes(f) - w, v100 ? 1 : 0,
				    "first %d", first);
		KUNIT_EXPECT_EQ_MSG(test, test_log_lines(test, log, AP_DEMOTED),
				    v100 ? 0 : 1, "first %d", first);
	}
}

/*
 * Errata 1 (3 Dec 2026): the switch-off of the publish and of the unbind, which
 * nothing retries, checks the device whatever a deferral's interval.
 * Found on as an earlier binding left it, with a lock selection of
 * another party pending, the publish of the memory device host writes
 * nothing and logs one line of its own, no failed switch and no first
 * line of an episode. The selection gone, the unbind deep inside the
 * interval switches the channel off. A channel the device switches,
 * found so at discovery and warned there once, gets no channel 0 request
 * at the publish, the commit or the unbind. In the 1.0.0 layout each
 * writes.
 */
static void obmf_test_apply_once(struct kunit *test)
{
	static const struct test_chan c[] = {
		{ OBMF_TYPE_MEMDEV, OBMF_ROLE_CONSUMER, "md", 516, 0, 16 },
		{ OBMF_TYPE_MEMDEV, OBMF_ROLE_CONSUMER, "md", 516,
		  FAKE_OFF_RUNTIME, 16 },
	};
	const bool v100 = IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0);
	struct obmf_channel *ch;
	struct test_log *log;
	struct obmf_fake *f;
	unsigned long next;

	f = fake_create(test, FAKE_MAX_MSG, 0);
	fake_layout(f, c, 1);
	md_set_cfg(f, 1, &md_dflt);
	ap_ctl(f, 1, OBMF_CH_CONTROL_LOCK_REQ, 0);
	log = test_log_case(test, f->tp.dev);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	ch = chan(f, 1);
	KUNIT_ASSERT_TRUE(test, md_bound(f));
	KUNIT_EXPECT_EQ(test, ch0_writes(f), v100 ? 1 : 0);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_UNBIND),
			v100 ? 0 : 1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_FIRST), 0);
	KUNIT_EXPECT_EQ(test, ap_defer_ms(ch), v100 ? 0 : 200);
	KUNIT_EXPECT_NE(test, READ_ONCE(ch->may_be_on), v100);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_SWITCH_FAILED), 0);
	ap_ctl(f, 1, 0, OBMF_CH_CONTROL_LOCK_REQ);
	next = jiffies + msecs_to_jiffies(10 * MSEC_PER_SEC);
	scoped_guard(mutex, &ch->ctl_lock)
		ch->defer_next = next;
	device_release_driver(&ch->fdev->adev.dev);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 1);
	KUNIT_EXPECT_EQ(test, md_write_val(f, 0), FAKE_SW_OFF);
	KUNIT_EXPECT_FALSE(test, md_enabled(f, 1));
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_SWITCH_FAILED), 0);
	fake_unbind(f);

	f = fake_create(test, FAKE_MAX_MSG, 0);
	fake_layout(f, c + 1, 1);
	md_set_cfg(f, 1, &md_dflt);
	log = test_log_start(test, f->tp.dev);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	ch = chan(f, 1);
	KUNIT_ASSERT_TRUE(test, md_bound(f));
	KUNIT_EXPECT_EQ(test, READ_ONCE(ch->dev_switched), !v100);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), v100 ? 1 : 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEVICE_SWITCHED),
			v100 ? 0 : 1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_DEMOTED),
			v100 ? 0 : 1);
	md_load_on(f, 1, NULL, 0, 0xa1);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), v100 ? 2 : 0);
	device_release_driver(&ch->fdev->adev.dev);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), v100 ? 3 : 0);
	KUNIT_EXPECT_EQ(test, ap_checks(f, 1), 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_SWITCH_FAILED), 0);
	fake_unbind(f);
}

/*
 * The unbind's switch-off reports by its own result, not by a deferral
 * in force: during one, a switch-off whose write the device refuses is
 * reported once, with no deferral line. An unbind while the device is
 * suspended stops the core first: its switch-off finds the device gone
 * and reports nothing. In either layout.
 */
static void obmf_test_apply_unbind_reports(struct kunit *test)
{
	const bool v100 = IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0);
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct obmf_channel *ch = chan(f, 1);
	struct test_log *log = md_log_text(test, f, "not switched");

	md_load_on(f, 1, NULL, 0, 0xa1);
	KUNIT_ASSERT_TRUE(test, READ_ONCE(ch->may_be_on));
	ap_ctl(f, 1, OBMF_CH_CONTROL_LOCK_REQ, 0);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(ch->fdev, true),
			v100 ? 0 : -EAGAIN);
	KUNIT_EXPECT_EQ(test, ap_defer_ms(ch), v100 ? 0 : 200);
	ap_ctl(f, 1, 0, OBMF_CH_CONTROL_LOCK_REQ);
	WRITE_ONCE(f->ch0_write_status, OBMF_STATUS_BUSY);
	md_unbind_core(f, true);
	KUNIT_EXPECT_EQ(test, md_unbound.switch_failed, 1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "not switched off: "),
			1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_UNBIND), 0);

	f = md_create(test, &md_dflt);
	ch = chan(f, 1);
	log = test_log_start(test, f->tp.dev);
	scoped_guard(raw_spinlock_irqsave, &log->lock)
		strscpy(log->dev2, "not switched");
	md_load_on(f, 1, NULL, 0, 0xa1);
	ap_ctl(f, 1, OBMF_CH_CONTROL_LOCK_REQ, 0);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(ch->fdev, true),
			v100 ? 0 : -EAGAIN);
	KUNIT_ASSERT_EQ(test, obmf_core_quiesce(f->core), 0);
	md_unbind_core(f, true);
	KUNIT_EXPECT_EQ(test, md_unbound.switch_failed, 0);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "not switched"), 0);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_UNBIND), 0);
}

/* A switch on of channel 1 from a work, as a driver's commit makes it */
static struct {
	struct work_struct work;
	struct obmf_fdev *fdev;
	int ret;
} ap_bg;

static void ap_bg_switch(struct work_struct *work)
{
	WRITE_ONCE(ap_bg.ret, obmf_fdev_switch(ap_bg.fdev, true));
}

static void ap_bg_start(struct obmf_fake *f)
{
	struct kunit *test = f->test;
	int w;

	ap_bg.fdev = chan(f, 1)->fdev;
	ap_bg.ret = 1;
	INIT_WORK(&ap_bg.work, ap_bg_switch);
	WRITE_ONCE(f->apply_late, UINT_MAX);
	queue_work(system_unbound_wq, &ap_bg.work);
	KUNIT_ASSERT_EQ(test,
			read_poll_timeout(ch0_writes, w, w > 0, 1000,
					  FAKE_WAIT_MS * 1000, false, f),
			0);
	msleep(100);
	KUNIT_ASSERT_TRUE(test, work_busy(&ap_bg.work));
}

/*
 * Errata 1 (3 Dec 2026): a switch waiting for an apply that does not end is
 * ended from outside: by a suspend at its next read (-EAGAIN, so its driver
 * tries again after the resume, when the switch goes through), and by an
 * unplug (-ENODEV or -ESHUTDOWN), each well inside the wait's bound. A
 * software unbind with the device there waits for the switch's own
 * bound: the switch ends -ETIMEDOUT, and the unbind's switch-off, finding
 * that apply still pending, leaves the channel with no line and reports
 * nothing.
 */
static void obmf_test_apply_poll_ended(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct test_log *log;
	ktime_t t;
	int ret;
	s64 ms;

	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0)) {
		KUNIT_EXPECT_EQ(test, obmf_fdev_switch(chan(f, 1)->fdev, true),
				0);
		return;
	}
	ap_bg_start(f);
	t = ktime_get();
	KUNIT_ASSERT_EQ(test, obmf_core_quiesce(f->core), 0);
	flush_work(&ap_bg.work);
	ms = ktime_ms_delta(ktime_get(), t);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ap_bg.ret), -EAGAIN);
	KUNIT_EXPECT_LT(test, ms, OBMF_DEFAULT_TIMEOUT_MS / 2);
	scoped_guard(spinlock_irqsave, &f->lock) {
		f->apply_late = 0;
		f->late_left = 0;
	}
	KUNIT_ASSERT_EQ(test, obmf_core_resume(f->core), 0);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(chan(f, 1)->fdev, true), 0);
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	fake_unbind(f);

	f = md_create(test, &md_dflt);
	ap_bg_start(f);
	f->attached = false;
	t = ktime_get();
	fake_unbind(f);
	flush_work(&ap_bg.work);
	ms = ktime_ms_delta(ktime_get(), t);
	ret = READ_ONCE(ap_bg.ret);
	KUNIT_EXPECT_TRUE(test, ret == -ENODEV || ret == -ESHUTDOWN);
	KUNIT_EXPECT_LT(test, ms, OBMF_DEFAULT_TIMEOUT_MS / 2);

	f = md_create(test, &md_dflt);
	log = test_log_case(test, f->tp.dev);
	ap_bg_start(f);
	t = ktime_get();
	md_unbind_core(f, true);
	flush_work(&ap_bg.work);
	ms = ktime_ms_delta(ktime_get(), t);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ap_bg.ret), -ETIMEDOUT);
	KUNIT_EXPECT_LT(test, ms, OBMF_CH_RESET_MS + OBMF_DEFAULT_TIMEOUT_MS);
	KUNIT_EXPECT_EQ(test, md_unbound.switch_failed, 0);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_UNBIND), 0);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_FIRST), 0);
}

/*
 * Errata 1 (3 Dec 2026): after a switch (on as @on says) whose apply did not
 * complete in time, an APPLY_CONFIGURATION still read 1 is that apply's,
 * with the CHANNEL_ENABLE a switch on latched beside it: the next
 * switches write nothing and return -EAGAIN with a deferral's back-off,
 * log no line and count in own_apply_pending, not in switch_deferred.
 * Once a read shows the apply complete, and after a switch whose apply
 * did, an APPLY_CONFIGURATION read 1 is another party's again, as it is
 * after a write that failed before it left the host; a write the device
 * got, its answer malformed, is marked. The unbind's
 * switch-off, the host's own apply pending, leaves the channel with no
 * line and reports nothing.
 */
static void ap_own(struct kunit *test, bool on)
{
	struct obmf_channel *ch;
	struct obmf_fdev *fdev;
	struct test_log *log;
	struct obmf_fake *f;
	int w;

	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "Errata 1 layout only");
	f = md_create(test, &md_dflt);
	ch = chan(f, 1);
	fdev = ch->fdev;
	log = test_log_case(test, f->tp.dev);
	if (!on)
		md_load_on(f, 1, NULL, 0, 0xa1);
	w = ch0_writes(f);
	WRITE_ONCE(f->apply_late, UINT_MAX);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, on), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, on), -EAGAIN);
	KUNIT_EXPECT_EQ(test, ap_defer_ms(ch), 200);
	ap_due(ch);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, on), -EAGAIN);
	KUNIT_EXPECT_EQ(test, ap_defer_ms(ch), 400);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_OWN_APPLY_PENDING), 2);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_SWITCH_DEFERRED), 0);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_FIRST), 0);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 1);

	/* the apply completes at the next read; then other parties' changes */
	scoped_guard(spinlock_irqsave, &f->lock) {
		f->apply_late = 0;
		f->late_left = 0;
	}
	ap_ctl(f, 1, OBMF_CH_CONTROL_LOCK_REQ, 0);
	ap_due(ch);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, on), -EAGAIN);
	KUNIT_EXPECT_EQ(test, md_enabled(f, 1), on);
	ap_ctl(f, 1, OBMF_CH_CONTROL_APPLY, OBMF_CH_CONTROL_LOCK_REQ);
	ap_due(ch);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, on), -EAGAIN);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_SWITCH_DEFERRED), 2);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_OWN_APPLY_PENDING), 2);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_FIRST), 1);
	ap_ctl(f, 1, 0, OBMF_CH_CONTROL_APPLY);
	ap_due(ch);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, on), 0);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 2);
	ap_ctl(f, 1, OBMF_CH_CONTROL_APPLY, 0);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(fdev, !on), -EAGAIN);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_SWITCH_DEFERRED), 3);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_OWN_APPLY_PENDING), 2);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_FIRST), 2);
	ap_ctl(f, 1, 0, OBMF_CH_CONTROL_APPLY);
	fake_unbind(f);

	/* a write that never left the host is no apply of its own */
	f = md_create(test, &md_dflt);
	ch = chan(f, 1);
	log = test_log_start(test, f->tp.dev);
	if (!on)
		md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->ch0_write_ret, -EPIPE);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(ch->fdev, on), -EPIPE);
	WRITE_ONCE(f->ch0_write_ret, 0);
	ap_ctl(f, 1, OBMF_CH_CONTROL_APPLY, 0);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(ch->fdev, on), -EAGAIN);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_SWITCH_DEFERRED), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_OWN_APPLY_PENDING), 0);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_FIRST), 1);
	ap_ctl(f, 1, 0, OBMF_CH_CONTROL_APPLY);

	/*
	 * A malformed answer: the device got the write and took its apply,
	 * which completes unseen. Another party's apply that latches no bit
	 * beyond the host's is then taken for the host's, the stated limit;
	 * one with a bit of its own is another party's.
	 */
	ap_due(ch);
	WRITE_ONCE(f->ch0_taken_ret, -EPROTO);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(ch->fdev, on), -EPROTO);
	WRITE_ONCE(f->ch0_taken_ret, 0);
	KUNIT_EXPECT_EQ(test, md_enabled(f, 1), on);
	ap_ctl(f, 1, OBMF_CH_CONTROL_APPLY, 0);
	ap_due(ch);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(ch->fdev, on), -EAGAIN);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_OWN_APPLY_PENDING), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_SWITCH_DEFERRED), 1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_FIRST), 1);
	ap_ctl(f, 1, OBMF_CH_CONTROL_LOCK_REQ, 0);
	ap_due(ch);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(ch->fdev, on), -EAGAIN);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_SWITCH_DEFERRED), 2);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_FIRST), 2);
	ap_ctl(f, 1, 0, OBMF_CH_CONTROL_APPLY | OBMF_CH_CONTROL_LOCK_REQ);
	fake_unbind(f);

	f = md_create(test, &md_dflt);
	ch = chan(f, 1);
	log = test_log_start(test, f->tp.dev);
	if (!on)
		md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->apply_late, UINT_MAX);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(ch->fdev, on), -ETIMEDOUT);
	KUNIT_ASSERT_TRUE(test, READ_ONCE(ch->may_be_on));
	md_unbind_core(f, true);
	KUNIT_EXPECT_EQ(test, md_unbound.switch_failed, 0);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_UNBIND), 0);
}

static void obmf_test_apply_own(struct kunit *test)
{
	ap_own(test, true);
}

static void obmf_test_apply_own_off(struct kunit *test)
{
	ap_own(test, false);
}

/*
 * The SLF's CHANNEL_CONTROL writes: the memory device driver's switch on
 * once it has an image, and the host's own switch of the I2C channel, off
 * then on; each at the text's address, the whole register, low byte
 * first, the bytes above it 0
 */
static void obmf_test_layout_enable(struct kunit *test)
{
	const struct lay_lit *l = lay_built();
	struct obmf_fake *f = lay_slf_bound(test);
	const u8 *d;
	size_t len;
	u32 addr;
	int w, k, on;

	KUNIT_EXPECT_EQ(test, ch0_writes(f), 0);
	md_load_on(f, 1, NULL, 0, 0x5a);
	KUNIT_ASSERT_EQ(test, ch0_writes(f), 1);
	d = lay_write(f, 0, &addr, &len);
	KUNIT_ASSERT_NOT_NULL(test, d);
	KUNIT_EXPECT_EQ(test, addr, lay_off(f, l, 1) + l->control);
	KUNIT_EXPECT_EQ(test, len, l->control_len);
	KUNIT_EXPECT_EQ(test, d[0], FAKE_SW_ON);
	for (k = 1; k < len; k++)
		KUNIT_EXPECT_EQ_MSG(test, d[k], 0, "byte %d", k);

	for (on = 0; on <= 1; on++) {
		w = ch0_writes(f);
		KUNIT_ASSERT_EQ(test, obmf_ch_enable(chan(f, 2), on), 0);
		KUNIT_ASSERT_EQ(test, ch0_writes(f), w + 1);
		d = lay_write(f, w, &addr, &len);
		KUNIT_ASSERT_NOT_NULL(test, d);
		KUNIT_EXPECT_EQ(test, addr, lay_off(f, l, 2) + l->control);
		KUNIT_EXPECT_EQ(test, len, l->control_len);
		KUNIT_EXPECT_EQ(test, d[0], on ? FAKE_SW_ON : FAKE_SW_OFF);
		for (k = 1; k < len; k++)
			KUNIT_EXPECT_EQ_MSG(test, d[k], 0, "byte %d", k);
	}
}

/*
 * The memory device's channel reset on the SLF, after an answer whose
 * send failed: CHANNEL_STATUS read whole before the write and polled
 * whole for RESET_DONE after it, at the text's address; one write of the
 * whole CHANNEL_CONTROL, RESET with ENABLE, the bytes above it 0. The
 * SLF takes the reset only with ENABLE in it. In Errata 1 (3 Dec 2026) the
 * write is RESET alone, and the channel is switched on again after it.
 */
static void obmf_test_layout_reset(struct kunit *test)
{
	const struct lay_lit *l = lay_built();
	struct obmf_fake *f = lay_slf_bound(test);
	u32 off = lay_off(f, l, 1), addr;
	int w, k, before;
	const u8 *d;
	size_t len;

	md_load_on(f, 1, NULL, 0, 0x5a);
	KUNIT_ASSERT_TRUE(test, md_enabled(f, 1));
	WRITE_ONCE(f->chreset_nr, 1);
	w = ch0_writes(f);
	before = lay_reads(f, off + l->status, l->status_len);
	md_lose_answer(f, 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_RESETS), 1);
	KUNIT_EXPECT_EQ(test, f->chresets, 1);
	KUNIT_ASSERT_EQ(test, ch0_writes(f), w + 1 + FAKE_RESWITCH);
	d = lay_write(f, w, &addr, &len);
	KUNIT_ASSERT_NOT_NULL(test, d);
	KUNIT_EXPECT_EQ(test, addr, off + l->control);
	KUNIT_EXPECT_EQ(test, len, l->control_len);
	KUNIT_EXPECT_EQ(test, d[0], FAKE_RESWITCH ? 0x02 : 0x03);
	for (k = 1; k < len; k++)
		KUNIT_EXPECT_EQ_MSG(test, d[k], 0, "byte %d", k);
	if (FAKE_RESWITCH) {
		d = lay_write(f, w + 1, &addr, &len);
		KUNIT_ASSERT_NOT_NULL(test, d);
		KUNIT_EXPECT_EQ(test, addr, off + l->control);
		KUNIT_EXPECT_EQ(test, d[0], 0x05);
		KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	}
	KUNIT_EXPECT_GE(test, lay_reads(f, off + l->status, l->status_len),
			before + 2);
	KUNIT_EXPECT_EQ(test, f->mem[off + l->status] & BIT(4), 0);
}

/*
 * The SLF's I2C channel: obmf_ch_status_read() in one read from
 * CHANNEL_STATUS to CHANNEL_SPECIFIC_STATUS, its first and last byte;
 * obmf_ch_control_update() at CHANNEL_SPECIFIC_CONTROL
 */
static void obmf_test_layout_regs(struct kunit *test)
{
	const struct lay_lit *l = lay_built();
	struct obmf_fake *f = lay_slf_bound(test);
	struct obmf_fdev *fdev = chan(f, 2)->fdev;
	u32 off = lay_off(f, l, 2), addr;
	u8 status, specific, *h;
	struct fake_rec *r;
	const u8 *d;
	size_t len;
	int w;

	KUNIT_ASSERT_NOT_NULL(test, fdev);
	h = f->mem + off;
	memset(h + l->status, 0x55, l->spec_control - l->status);
	h[l->status] = 0x81;
	h[l->spec_status] = 0x42;
	KUNIT_EXPECT_EQ(test, obmf_ch_status_read(fdev, &status, &specific), 0);
	KUNIT_EXPECT_EQ(test, status, 0x81);
	KUNIT_EXPECT_EQ(test, specific, 0x42);
	r = &f->log[send_index(f, 0)];
	KUNIT_EXPECT_EQ(test, r->msg[4], FAKE_SHORT_READ);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(r->msg + 6), off + l->status);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(r->msg + 10),
			l->spec_status - l->status + 1);

	h[l->spec_control] = 0xa5;
	w = ch0_writes(f);
	KUNIT_EXPECT_EQ(test, obmf_ch_control_update(fdev, 0x0f, 0x03), 0);
	d = lay_write(f, w, &addr, &len);
	KUNIT_ASSERT_NOT_NULL(test, d);
	KUNIT_EXPECT_EQ(test, addr, off + l->spec_control);
	KUNIT_EXPECT_EQ(test, len, 1);
	KUNIT_EXPECT_EQ(test, d[0], 0xa3);
	KUNIT_EXPECT_EQ(test, lay_reads(f, off + l->spec_control, 1), 1);
}

/*
 * The SLF's I2C request limit under the build's rule: a request whose
 * payload is the limit less what the text counts beyond it, or one byte
 * less, goes out; one byte more does not. The receive buffer holds the
 * response limit and what the text counts beyond the payload.
 */
static void obmf_test_layout_request_limit(struct kunit *test)
{
	const struct lay_lit *l = lay_built();
	struct obmf_fake *f = lay_slf_bound(test);
	struct obmf_channel *ch = chan(f, 2);
	const size_t max = LAY_I2C_REQ - l->limit_hdr;
	u8 *req, resp[16];
	size_t rlen;
	int n;

	req = kunit_kzalloc(test, max, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, req);
	KUNIT_EXPECT_EQ(test, ch->rx_cap, LAY_I2C_RESP + l->limit_hdr);
	/* the command byte and max - 2, max - 1, max bytes after it */
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 0x01, req, max - 2, resp,
					sizeof(resp), &rlen, 0),
			0);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 0x01, req, max - 1, resp,
					sizeof(resp), &rlen, 0),
			0);
	n = READ_ONCE(f->sends);
	KUNIT_EXPECT_EQ(test,
			obmf_ch_request(ch, 0x01, req, max, resp, sizeof(resp),
					&rlen, 0),
			-EMSGSIZE);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->sends), n);
}

/*
 * A device of the other layout: its table of @n entries and its headers
 * at its own literal offsets, from @first (padded) or right after the
 * table (the gadget function f_obmf's shape),
 * VENDOR_CONFIGURATION_OFFSET 0. Its channel 1, a memory device it
 * consumes, is the one the host reads in the other layout's place, so its
 * bytes are set for the host's reading to pass every check after the
 * CHANNEL_NUMBER one:
 *
 * an Errata 1 device read by a 1.0.0 host (the host's entry 2 is the
 * device's entry 1): the reserved byte 0x13 set to CONFIGURATION_VALID
 * and HEALTH_STATUS 1, read as CHANNEL_STATUS; CHANNEL_CONTROL's upper
 * byte and CHANNEL_SPECIFIC_STATUS (0x17, 0x18) 00 02 read as a request
 * limit of 512; CHANNEL_SPECIFIC_CONTROL 0 and MAX_REQUEST 0x0202 (0x19-
 * 0x1b: 00 02 02) as a response limit of 512; MAX_RESPONSE 16 (0x1c) and
 * the reserved 0x1e-0x1f 0 as a CONFIG_SIZE of 16 (0x1c); CONFIG_SIZE 16
 * (0x20) and the first 12 configuration bytes as the memory device's
 * configuration (0x20): CAPABILITIES 16 (no WRITEABLE), DEVICE_SIZE 4
 * KiB, ERASE_SIZE 4 KiB, MAX_READ_SIZE 512;
 *
 * a 1.0.0 device read by an Errata 1 host (the host's entry 1 is the
 * device's entry 2: channel 2 is the one read, as channel 1):
 * CHANNEL_CONTROL 0x14 set to ENABLE and, in a bit 1.0.0 reserves,
 * CONFIGURATION_VALID, read as CHANNEL_STATUS; MAX_RESPONSE 0x2000
 * (0x19: 00 20) and the reserved 0x1b 0 read as a request limit of 32
 * (0x1a); CONFIG_SIZE 20 (0x1c) as a response limit of 20; the first 4
 * configuration bytes, 16, as CONFIG_SIZE (0x20); configuration bytes
 * 4-19 as the memory device's configuration (0x24), lay_md_cfg.
 *
 * Each device's own CHANNEL_STATUS is CONFIGURATION_VALID and
 * HEALTH_STATUS 1; CHANNEL_CONTROL is not read for a channel the host
 * switches.
 */
static void lay_mixed_image(struct obmf_fake *f, const struct lay_lit *dl,
			    int n, u32 first)
{
	u32 off = first ?: ALIGN(dl->table + 4 * n, 4);
	u8 *m = f->mem, *h;
	int nr;

	f->lay = true;
	f->lay_table = dl->table;
	f->lay_status = dl->status;
	f->lay_control = dl->control;
	memset(m, 0, f->mem_len);
	m[1] = 0x01;
	memcpy(m + 6, "mix", 3);
	m[0x26] = n;
	for (nr = 1; nr <= n; nr++) {
		put_unaligned_le32(off, m + dl->table + 4 * (nr - 1));
		h = m + off;
		h[0] = OBMF_TYPE_MEMDEV;
		h[1] = nr;
		memcpy(h + 2, "mix", 3);
		h[0x12] = OBMF_ROLE_CONSUMER;
		h[0x13] = LAY_OK;
		if (dl == &lay_e1) {
			h[0x14] = LAY_OK;
			h[0x18] = 0x02;
			put_unaligned_le16(0x0202, h + 0x1a);
			put_unaligned_le16(16, h + 0x1c);
			put_unaligned_le32(16, h + 0x20);
			memcpy(h + 0x24, lay_md_cfg + 4, 12);
			memcpy(h + 0x30, lay_md_cfg, 4);
			off += 0x24 + 16;
		} else {
			h[0x14] = LAY_OK;
			put_unaligned_le16(512, h + 0x17);
			put_unaligned_le16(0x2000, h + 0x19);
			put_unaligned_le32(20, h + 0x1c);
			put_unaligned_le32(16, h + 0x20);
			memcpy(h + 0x24, lay_md_cfg, 16);
			off += 0x20 + 20;
		}
		off = ALIGN(off, 4);
	}
}

/*
 * A host and a device of different layouts (the device of the other
 * layout, lay_mixed_image()): one and two channels, the gadget function
 * f_obmf's shape and a padded one. No channel binds and no byte of the
 * device's channel 0 space is written, an image loaded into any memory
 * device found included. With two channels the host logs the header of
 * its channel 2 giving 1 (1.0.0 host) or of its channel 1 giving 2
 * (Errata 1 host); an Errata 1 host fails -EIO on the gadget function's
 * shape, where its last table entry is the first four bytes of the
 * device's channel 1 header.
 */
static void obmf_test_layout_mixed(struct kunit *test)
{
	static const struct {
		int n;
		u32 first;
	} rows[] = { { 1, 0 }, { 1, 0x100 }, { 2, 0 }, { 2, 0x100 } };
	const struct lay_lit *l = lay_built(), *dl = lay_other();
	bool v100 = l == &lay_v100;
	struct obmf_fake *f;
	struct test_log *log = NULL;
	char warn[64];
	int i, nr, found, ret, fail;
	u8 *before;

	for (i = 0; i < ARRAY_SIZE(rows); i++) {
		f = fake_create(test, 1024, 0);
		log = log ? test_log_start(test, f->tp.dev) :
			    test_log_case(test, f->tp.dev);
		lay_mixed_image(f, dl, rows[i].n, rows[i].first);
		before = kunit_kmalloc(test, f->mem_len, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, before);
		memcpy(before, f->mem, f->mem_len);
		ret = fake_bind(f);
		/* Errata 1 host, the gadget function's shape: last entry past */
		fail = !v100 && !rows[i].first;
		KUNIT_EXPECT_EQ_MSG(test, ret, fail ? -EIO : 0, "row %d", i);
		found = 0;
		for (nr = 1; nr < OBMF_NR_CHANNELS; nr++) {
			if (!f->core->chans[nr])
				continue;
			found++;
			if (f->core->chans[nr]->fdev && md_bound_on(f, nr))
				md_load_on(f, nr, NULL, 0, 0x5a);
		}
		KUNIT_EXPECT_EQ_MSG(test, found, 0, "row %d", i);
		KUNIT_EXPECT_EQ_MSG(test, ch0_writes(f), 0, "row %d", i);
		KUNIT_EXPECT_MEMEQ_MSG(test, f->mem, before, f->mem_len,
				       "row %d", i);
		snprintf(warn, sizeof(warn),
			 v100 ? "channel 2: header gives number 1, ignored" :
				"channel 1: header gives number 2, ignored");
		KUNIT_EXPECT_EQ_MSG(test, test_log_lines(test, log, warn),
				    rows[i].n == 2 ? 1 : 0, "row %d", i);
		snprintf(warn, sizeof(warn),
			 "discovery failed (layout %s): -EIO", l->word);
		KUNIT_EXPECT_EQ_MSG(test, test_log_lines(test, log, warn),
				    fail ? 1 : 0, "row %d", i);
	}
}

/*
 * The requests one channel reset sends when the device confirms it at the
 * first poll, as ap_seq() writes them: CHANNEL_STATUS read, CHANNEL_RESET
 * written (in the 1.0.0 layout with CHANNEL_ENABLE @on), CHANNEL_STATUS
 * read; and in Errata 1 (3 Dec 2026) with @then, the switch on that follows it
 */
static void rs_seq(char *buf, size_t size, bool on, bool then)
{
	char sw[64];

	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0)) {
		snprintf(buf, size, "R%x/1 W%x:%02x R%x/1", OBMF_CH_STATUS,
			 OBMF_CH_CONTROL, on ? 3 : 2, OBMF_CH_STATUS);
		return;
	}
	ap_sw(sw, sizeof(sw), true);
	snprintf(buf, size, "R%x/2 W%x:0200 R%x/2%s%s", OBMF_CH_STATUS,
		 OBMF_CH_CONTROL, OBMF_CH_STATUS, then ? " " : "",
		 then ? sw : "");
}

/* ap_seq() of channel 1 from log record @from on equals @want */
static void rs_expect(struct kunit *test, struct obmf_fake *f, int from,
		      const char *want, const char *what)
{
	char got[256];

	ap_seq(f, 1, from, got, sizeof(got));
	KUNIT_EXPECT_STREQ_MSG(test, got, want, "%s", what);
}

/*
 * A channel reset after a lost answer, on the wire. Before the first
 * image the reset alone, nothing after it, and the first commit switches
 * the channel on. With the image on: in the 1.0.0 layout CHANNEL_RESET
 * with CHANNEL_ENABLE and nothing after it; in Errata 1 (3 Dec 2026)
 * CHANNEL_RESET alone, its RESET_DONE waited for, then the switch on again; the
 * device's next read is served from the image. One reset counted each
 * time; no write carries CHANNEL_RESET with APPLY_CONFIGURATION.
 */
static void obmf_test_rs_wire(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);
	struct obmf_channel *ch = chan(f, 1);
	struct fake_rec *r;
	char want[256];
	int from, i;
	u8 v;

	WRITE_ONCE(f->chreset_nr, 1);
	from = fake_nlog(f);
	md_lose_answer(f, 1);
	obmf_memdev_host_kunit_flush(ch->fdev);
	rs_seq(want, sizeof(want), false, false);
	rs_expect(test, f, from, want, "before the first image");
	KUNIT_EXPECT_FALSE(test, md_enabled(f, 1));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ch->may_be_on));
	md_load_on(f, 1, NULL, 0, 0xa1);
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));

	from = fake_nlog(f);
	md_lose_answer(f, 1);
	obmf_memdev_host_kunit_flush(ch->fdev);
	rs_seq(want, sizeof(want), true, true);
	rs_expect(test, f, from, want, "image on");
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ch->may_be_on));
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RESETS), 2);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_RESET_FAILED), 0);
	r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 4, 0xa1, MD_RD));
	for (i = 0; i < ch0_writes(f); i++) {
		v = md_write_val(f, i);
		KUNIT_EXPECT_FALSE_MSG(test,
				       v & OBMF_CH_CONTROL_RESET &&
					       v & OBMF_CH_CONTROL_APPLY,
				       "write %d", i);
	}
}

/*
 * Errata 1 (3 Dec 2026): a device whose persistent configuration has the
 * channel on comes back on from a reset before the first image: the record of
 * the switch follows its CHANNEL_ENABLED, so the first commit switches
 * the channel off before it puts the image in place, then on
 */
static void obmf_test_rs_persistent_on(struct kunit *test)
{
	static const bool swap[] = { false, true };
	struct obmf_fake *f;
	struct fake_rec *r;
	int from;

	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "Errata 1 layout only");
	f = md_create(test, &md_dflt);
	WRITE_ONCE(f->chreset_nr, 1);
	WRITE_ONCE(f->rs_on, true);
	md_lose_answer(f, 1);
	obmf_memdev_host_kunit_flush(chan(f, 1)->fdev);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_RESETS), 1);
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(chan(f, 1)->may_be_on));
	from = fake_nlog(f);
	md_load_on(f, 1, NULL, 0, 0xa1);
	ap_expect(test, f, from, swap, 2, "first commit");
	r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 4, 0xa1, MD_RD));
}

/* The reset write of channel 1 taken, its send failing: no answer */
static void rs_taken_ch0(struct obmf_fake *f, bool write, u32 addr, u8 val)
{
	if (write && addr == fake_ch_off(f, 1) + FAKE_CH_CONTROL)
		WRITE_ONCE(f->ch0_taken_ret,
			   val & OBMF_CH_CONTROL_RESET ? -ETIMEDOUT : 0);
}

/*
 * Errata 1 (3 Dec 2026): after a reset whose write the device may have taken,
 * the channel is switched on again whatever the reset's result. (a) The write
 * answered, RESET_DONE never set: the reset fails after its bound,
 * reported once, and the switch on follows; the channel's reset stays
 * failed (obmf/state needs_reset) until its next answer. (b) The write
 * taken, its answer lost: the same. (c) The reset failing at its first
 * read, channel 0 held: nothing written and nothing switched.
 */
static void obmf_test_rs_unconfirmed(struct kunit *test)
{
	struct obmf_channel *ch;
	struct obmf_fake *f;
	struct fake_rec *r;
	int w, held;

	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "Errata 1 layout only");
	f = md_create(test, &md_dflt);
	ch = chan(f, 1);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, md_held_off, f),
			0);
	md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->chreset_nr, 1);

	WRITE_ONCE(f->chreset_never, true);
	w = ch0_writes(f);
	md_lose_answer(f, 1);
	WRITE_ONCE(f->chreset_never, false);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_RESET_FAILED), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RESETS), 0);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 2);
	KUNIT_EXPECT_EQ(test, md_write_val(f, w), OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_TRUE(test, md_on_since(f, w));
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ch->may_be_on));
	KUNIT_EXPECT_TRUE(test, test_bit(1, f->core->reset_failed));
	r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_FALSE(test, test_bit(1, f->core->reset_failed));

	f->ch0_hook = rs_taken_ch0;
	w = ch0_writes(f);
	md_lose_answer(f, 1);
	f->ch0_hook = NULL;
	WRITE_ONCE(f->ch0_taken_ret, 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_RESET_FAILED), 2);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 2);
	KUNIT_EXPECT_EQ(test, md_write_val(f, w), OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_TRUE(test, md_on_since(f, w));
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);

	state_hold_ch0(test, f, 3 * OBMF_DEFAULT_TIMEOUT_MS, false);
	w = ch0_writes(f);
	md_lose_answer(f, 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_RESET_FAILED), 3);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w);
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ch->may_be_on));
	KUNIT_ASSERT_EQ(test,
			read_poll_timeout(state_held, held, !held, 1000,
					  FAKE_WAIT_MS * 1000, false, f->core),
			0);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w);
}

/*
 * Errata 1 (3 Dec 2026): a switch on after a reset that the device does not
 * take goes to the restore, which switches the channel on once the device
 * takes it
 */
static void obmf_test_rs_reswitch_failed(struct kunit *test)
{
	struct obmf_fake *f;
	int w, on;

	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "Errata 1 layout only");
	f = md_create(test, &md_dflt);
	md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->chreset_nr, 1);
	WRITE_ONCE(f->apply_refuse, true);
	w = ch0_writes(f);
	md_lose_answer(f, 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_RESETS), 1);
	KUNIT_EXPECT_EQ(test, md_write_val(f, w), OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_EQ(test, md_write_val(f, w + 1), FAKE_SW_ON);
	KUNIT_EXPECT_FALSE(test, md_enabled(f, 1));
	WRITE_ONCE(f->apply_refuse, false);
	KUNIT_EXPECT_EQ(test,
			read_poll_timeout(md_enabled, on, on, 10000,
					  FAKE_WAIT_MS * 1000, false, f, 1),
			0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_SWITCH_FAILED), 0);
}

/*
 * The reset write of channel 1 taken: the read after the one that shows
 * the reset done, the switch's first, fails as one of a suspended device
 */
static void rs_suspend_ch0(struct obmf_fake *f, bool write, u32 addr, u8 val)
{
	if (write && addr == fake_ch_off(f, 1) + FAKE_CH_CONTROL &&
	    val & OBMF_CH_CONTROL_RESET)
		WRITE_ONCE(f->read_fail_at, READ_ONCE(f->reads) + 2);
}

/*
 * Errata 1 (3 Dec 2026): a suspend after the device confirmed the reset and
 * before the switch on that follows it. The switch fails -EAGAIN and
 * goes to the restore, which switches the channel on with the image it
 * has; no switch failure is reported.
 */
static void obmf_test_rs_reswitch_suspended(struct kunit *test)
{
	struct obmf_fake *f;
	struct fake_rec *r;
	int w, on;

	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "Errata 1 layout only");
	f = md_create(test, &md_dflt);
	md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->chreset_nr, 1);
	WRITE_ONCE(f->read_fail_ret, -EAGAIN);
	f->ch0_hook = rs_suspend_ch0;
	w = ch0_writes(f);
	md_lose_answer(f, 1);
	f->ch0_hook = NULL;
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, 1), OBMF_CH_RESETS), 1);
	KUNIT_EXPECT_EQ(test, md_write_val(f, w), OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_EQ(test, READ_ONCE(f->read_failed), 1);
	KUNIT_EXPECT_EQ(test,
			read_poll_timeout(md_enabled, on, on, 10000,
					  FAKE_WAIT_MS * 1000, false, f, 1),
			0);
	KUNIT_EXPECT_EQ(test, md_write_val(f, w + 1), FAKE_SW_ON);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_SWITCH_FAILED), 0);
	r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 4, 0xa1, MD_RD));
}

/*
 * Errata 1 (3 Dec 2026): a channel reset while the host's own switch on is
 * still being applied. The text does not say whether the reset ends that
 * apply; while APPLY_CONFIGURATION still reads 1 it stays the host's:
 * the switch on after the reset is put off silently, counted in
 * own_apply_pending, the restore checks again, and once the apply
 * completes the channel is switched on with the image it has, no line
 * of another party's change and no failure reported.
 */
static void obmf_test_rs_own_apply(struct kunit *test)
{
	struct obmf_channel *ch;
	struct test_log *log;
	struct obmf_fake *f;
	struct fake_rec *r;
	int on;

	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "Errata 1 layout only");
	f = md_create(test, &md_dflt);
	ch = chan(f, 1);
	log = test_log_case(test, f->tp.dev);
	md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->apply_late, UINT_MAX);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(ch->fdev, true), -ETIMEDOUT);
	WRITE_ONCE(f->chreset_nr, 1);
	md_lose_answer(f, 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RESETS), 1);
	KUNIT_EXPECT_GE(test, ch_cnt(ch, OBMF_CH_OWN_APPLY_PENDING), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_SWITCH_DEFERRED), 0);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_FIRST), 0);
	KUNIT_EXPECT_FALSE(test, md_enabled(f, 1));

	scoped_guard(spinlock_irqsave, &f->lock) {
		f->apply_late = 0;
		f->late_left = 0;
	}
	ap_due(ch);
	KUNIT_EXPECT_EQ(test,
			read_poll_timeout(md_enabled, on, on, 10000,
					  FAKE_WAIT_MS * 1000, false, f, 1),
			0);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_SWITCH_DEFERRED), 0);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_FIRST), 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_SWITCH_FAILED), 0);
	r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 4, 0xa1, MD_RD));
}

/*
 * Errata 1 (3 Dec 2026): a lost answer while the device has the channel
 * disabled resets it all the same. A device that ignores a reset of a disabled
 * channel: the reset fails after its bound, reported once, the drop of
 * device requests ends, the channel's reset stays failed; the switch on
 * follows, and the channel's next answer ends the failure.
 */
static void obmf_test_rs_disabled(struct kunit *test)
{
	struct obmf_channel *ch;
	struct obmf_fake *f;
	struct fake_rec *r;
	int w;

	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "Errata 1 layout only");
	f = md_create(test, &md_dflt);
	ch = chan(f, 1);
	md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->chreset_nr, 1);
	WRITE_ONCE(f->rs_ignore_off, true);
	ap_st(f, 1, 0, OBMF_CH_STATUS_ENABLED);
	w = ch0_writes(f);
	md_lose_answer(f, 1);
	KUNIT_EXPECT_EQ(test, f->chresets, 0);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 2);
	KUNIT_EXPECT_EQ(test, md_write_val(f, w), OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_TRUE(test, md_on_since(f, w));
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_RESET_FAILED), 1);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ch->reset_drop));
	KUNIT_EXPECT_TRUE(test, test_bit(1, f->core->reset_failed));
	r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_FALSE(test, test_bit(1, f->core->reset_failed));
}

/* Channel 1 switched by the host, then found switched by the device */
static struct obmf_fake *rs_demoted(struct kunit *test)
{
	struct obmf_fake *f = md_create(test, &md_dflt);

	md_load_on(f, 1, NULL, 0, 0xa1);
	ap_st(f, 1, 0, OBMF_CH_STATUS_RUNTIME_SUPPORTED);
	md_load_on(f, 1, NULL, 0, 0xa2);
	KUNIT_ASSERT_TRUE(test, READ_ONCE(chan(f, 1)->dev_switched));
	WRITE_ONCE(f->chreset_nr, 1);
	return f;
}

/*
 * Errata 1 (3 Dec 2026): a memory device channel the device switches is reset
 * after a lost answer too, CHANNEL_RESET alone with nothing after it
 * while the reset leaves it so. (a) The reset reloads it on: the device's
 * next read is served. (b) A reset that left it off, the device then
 * switching it on itself, and a lost answer: reset all the same, the lost
 * answer showing it on. (c) A reset whose read shows the runtime
 * configuration available again: the host switches the channel from then
 * on, on again after the reset and off at the unbind.
 */
static void obmf_test_rs_dev_switched(struct kunit *test)
{
	struct obmf_channel *ch;
	struct obmf_fake *f;
	struct fake_rec *r;
	char want[256];
	int from, w;

	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "Errata 1 layout only");
	f = rs_demoted(test);
	ch = chan(f, 1);
	WRITE_ONCE(f->rs_on, true);
	from = fake_nlog(f);
	md_lose_answer(f, 1);
	obmf_memdev_host_kunit_flush(ch->fdev);
	rs_seq(want, sizeof(want), false, false);
	rs_expect(test, f, from, want, "(a)");
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ch->dev_switched));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ch->may_be_on));
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RESETS), 1);
	r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);
	KUNIT_EXPECT_NULL(test, memchr_inv(r->msg + 4, 0xa2, MD_RD));

	WRITE_ONCE(f->rs_on, false);
	md_lose_answer(f, 1);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ch->may_be_on));
	ap_st(f, 1, OBMF_CH_STATUS_ENABLED, 0);
	w = ch0_writes(f);
	md_lose_answer(f, 1);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 1);
	KUNIT_EXPECT_EQ(test, md_write_val(f, w), OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RESETS), 3);

	WRITE_ONCE(f->rs_runtime, 1);
	from = fake_nlog(f);
	md_lose_answer(f, 1);
	obmf_memdev_host_kunit_flush(ch->fdev);
	rs_seq(want, sizeof(want), false, true);
	rs_expect(test, f, from, want, "(c)");
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ch->dev_switched));
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEVICE_SWITCHED), 1);
	w = ch0_writes(f);
	device_release_driver(&ch->fdev->adev.dev);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 1);
	KUNIT_EXPECT_EQ(test, md_write_val(f, w), FAKE_SW_OFF);
	KUNIT_EXPECT_FALSE(test, md_enabled(f, 1));
}

/*
 * Errata 1 (3 Dec 2026): a reset the device confirms with its runtime
 * configuration not available makes the channel the device's: nothing is
 * written after the reset, not even a check, one line and one count. A
 * later reset that makes it available again gives the switching back to
 * the host, and the device taking it over again then is counted, not
 * logged again.
 */
static void obmf_test_rs_demote(struct kunit *test)
{
	struct obmf_channel *ch;
	struct test_log *log;
	struct obmf_fake *f;
	struct fake_rec *r;
	char want[256];
	int from, w;

	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "Errata 1 layout only");
	f = md_create(test, &md_dflt);
	ch = chan(f, 1);
	log = test_log_case(test, f->tp.dev);
	md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->chreset_nr, 1);
	WRITE_ONCE(f->rs_runtime, -1);
	WRITE_ONCE(f->rs_on, true);
	from = fake_nlog(f);
	md_lose_answer(f, 1);
	obmf_memdev_host_kunit_flush(ch->fdev);
	rs_seq(want, sizeof(want), false, false);
	rs_expect(test, f, from, want, "demoted by the reset");
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ch->dev_switched));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ch->may_be_on));
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEVICE_SWITCHED), 1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_DEMOTED), 1);
	r = md_req(f, OBMF_MEMDEV_READ, 0, MD_RD);
	KUNIT_EXPECT_EQ(test, md_status(r), OBMF_STATUS_SUCCESS);

	WRITE_ONCE(f->rs_runtime, 1);
	WRITE_ONCE(f->rs_on, false);
	w = ch0_writes(f);
	md_lose_answer(f, 1);
	obmf_memdev_host_kunit_flush(ch->fdev);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ch->dev_switched));
	KUNIT_EXPECT_TRUE(test, md_on_since(f, w));
	ap_st(f, 1, 0, OBMF_CH_STATUS_RUNTIME_SUPPORTED);
	w = ch0_writes(f);
	md_load_on(f, 1, NULL, 0, 0xa3);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ch->dev_switched));
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEVICE_SWITCHED), 2);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_DEMOTED), 1);
}

/*
 * Errata 1 (3 Dec 2026): a memory device channel discovery found switched by
 * the device (RUNTIME_CONFIG_SUPPORTED 0, CHANNEL_ENABLED 1): one line at
 * bind, nothing written at the commit. A reset that shows its runtime
 * configuration available gives it to the host: on again after the
 * reset. Found so again by a switch, it is counted, with no second line;
 * given back again by a reset, the unbind switches it off.
 */
static void obmf_test_rs_seeded(struct kunit *test)
{
	static const struct test_chan c[] = {
		{ OBMF_TYPE_MEMDEV, OBMF_ROLE_CONSUMER, "md", 516,
		  FAKE_OFF_RUNTIME, 16 },
	};
	struct obmf_channel *ch;
	struct test_log *log;
	struct obmf_fake *f;
	char want[256];
	int from, w;

	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "Errata 1 layout only");
	f = fake_create(test, FAKE_MAX_MSG, 0);
	fake_layout(f, c, 1);
	md_set_cfg(f, 1, &md_dflt);
	log = test_log_case(test, f->tp.dev);
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	ch = chan(f, 1);
	KUNIT_ASSERT_TRUE(test, md_bound(f));
	KUNIT_ASSERT_TRUE(test, READ_ONCE(ch->dev_switched));
	md_load_on(f, 1, NULL, 0, 0xa1);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), 0);
	WRITE_ONCE(f->chreset_nr, 1);
	WRITE_ONCE(f->rs_runtime, 1);
	from = fake_nlog(f);
	md_lose_answer(f, 1);
	obmf_memdev_host_kunit_flush(ch->fdev);
	rs_seq(want, sizeof(want), false, true);
	rs_expect(test, f, from, want, "given to the host");
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ch->dev_switched));
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));

	ap_st(f, 1, 0, OBMF_CH_STATUS_RUNTIME_SUPPORTED);
	w = ch0_writes(f);
	md_load_on(f, 1, NULL, 0, 0xa2);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ch->dev_switched));
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEVICE_SWITCHED), 2);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_DEMOTED), 1);

	md_lose_answer(f, 1);
	obmf_memdev_host_kunit_flush(ch->fdev);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ch->dev_switched));
	w = ch0_writes(f);
	device_release_driver(&ch->fdev->adev.dev);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 1);
	KUNIT_EXPECT_EQ(test, md_write_val(f, w), FAKE_SW_OFF);
	KUNIT_EXPECT_FALSE(test, md_enabled(f, 1));
}

/*
 * Errata 1 (3 Dec 2026): a reset not seen done only makes the host's records
 * more cautious, as its last read may come before the reset. (a) The device
 * may have the channel on (left so by an earlier binding, the publish's
 * switch off failed) and reads it off during a reset that times out: the
 * record stays set, so the first commit switches the channel off before
 * the image goes in. (b) A channel the device switches whose last read
 * shows the runtime configuration available stays the device's: nothing
 * is written after the reset.
 */
static void obmf_test_rs_failed_read(struct kunit *test)
{
	static const bool swap[] = { false, true };
	struct obmf_channel *ch;
	struct obmf_fake *f;
	struct device *dev;
	int from, w;

	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "Errata 1 layout only");
	f = md_create(test, &md_dflt);
	ch = chan(f, 1);
	dev = &ch->fdev->adev.dev;
	device_release_driver(dev);
	WRITE_ONCE(ch->may_be_on, true);
	WRITE_ONCE(f->ch0_write_ret, -EIO);
	KUNIT_ASSERT_EQ(test, device_attach(dev), 1);
	WRITE_ONCE(f->ch0_write_ret, 0);
	KUNIT_ASSERT_TRUE(test, READ_ONCE(ch->may_be_on));
	KUNIT_ASSERT_FALSE(test, md_enabled(f, 1));
	WRITE_ONCE(f->chreset_nr, 1);
	WRITE_ONCE(f->chreset_never, true);
	w = ch0_writes(f);
	md_lose_answer(f, 1);
	WRITE_ONCE(f->chreset_never, false);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_RESET_FAILED), 1);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ch->may_be_on));
	from = fake_nlog(f);
	md_load_on(f, 1, NULL, 0, 0xa1);
	ap_expect(test, f, from, swap, 2, "(a) first commit");

	f = rs_demoted(test);
	ch = chan(f, 1);
	WRITE_ONCE(f->chreset_never, true);
	WRITE_ONCE(f->rs_runtime, 1);
	w = ch0_writes(f);
	md_lose_answer(f, 1);
	obmf_memdev_host_kunit_flush(ch->fdev);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_RESET_FAILED), 1);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 1);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(ch->dev_switched));
}

/*
 * Errata 1 (3 Dec 2026): a reset ended by a state edge switches nothing. (a) A
 * suspend while it waits for RESET_DONE: nothing more before the suspend,
 * no restore queued; after the resume the reset runs again, whole, and
 * one switch on follows. (b) The device gone while it waits: nothing
 * written after the reset, nothing reported.
 */
static void obmf_test_rs_state_edge(struct kunit *test)
{
	struct test_log *log;
	struct obmf_channel *ch;
	struct obmf_fake *f;
	int w;

	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "Errata 1 layout only");
	f = md_create(test, &md_dflt);
	ch = chan(f, 1);
	md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->chreset_nr, 1);
	WRITE_ONCE(f->chreset_never, true);
	w = ch0_writes(f);
	md_lose_answer_nowait(f);
	KUNIT_ASSERT_EQ(test, obmf_core_quiesce(f->core), 0);
	KUNIT_EXPECT_FALSE(test, work_busy(&ch->reset_work));
	msleep(100);
	KUNIT_EXPECT_FALSE(test,
			   obmf_memdev_host_kunit_restore_pending(ch->fdev));
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 1);
	WRITE_ONCE(f->chreset_never, false);
	KUNIT_ASSERT_EQ(test, obmf_core_resume(f->core), 0);
	flush_workqueue(f->core->wq);
	flush_work(&ch->reset_work);
	obmf_memdev_host_kunit_flush(ch->fdev);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 3);
	KUNIT_EXPECT_EQ(test, md_write_val(f, w), OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_EQ(test, md_write_val(f, w + 1), OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_EQ(test, md_write_val(f, w + 2), FAKE_SW_ON);
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RESETS), 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_SWITCH_FAILED), 0);

	f = md_create(test, &md_dflt);
	log = md_log_text(test, f, "not switched");
	md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->chreset_nr, 1);
	WRITE_ONCE(f->chreset_never, true);
	w = ch0_writes(f);
	md_lose_answer_nowait(f);
	f->attached = false;
	fake_unbind(f);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 1);
	KUNIT_EXPECT_EQ(test, md_write_val(f, w), OBMF_CH_CONTROL_RESET);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "not switched"), 0);
}

/*
 * Errata 1 (3 Dec 2026): after a reset of the host's own that was not seen
 * done, CHANNEL_RESET still read 1 is taken for it, not for another party's
 * change. The switch on after it is put off with no line, counted apart,
 * and goes out once the device clears the bit; at the unbind the switch
 * off is put off the same way, with no line and no failure reported.
 */
static void obmf_test_rs_own_reset(struct kunit *test)
{
	struct obmf_channel *ch;
	struct test_log *log;
	struct obmf_fake *f;
	long own;
	bool ok;
	int w;

	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "Errata 1 layout only");
	f = md_create(test, &md_dflt);
	ch = chan(f, 1);
	log = test_log_case(test, f->tp.dev);
	md_load_on(f, 1, NULL, 0, 0xa1);
	WRITE_ONCE(f->chreset_nr, 1);
	WRITE_ONCE(f->rs_hold, true);
	w = ch0_writes(f);
	md_lose_answer(f, 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_RESET_FAILED), 1);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w + 1);
	KUNIT_EXPECT_GE(test, ch_cnt(ch, OBMF_CH_OWN_RESET_PENDING), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_SWITCH_DEFERRED), 0);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_FIRST), 0);
	WRITE_ONCE(f->rs_hold, false);
	ap_ctl(f, 1, 0, OBMF_CH_CONTROL_RESET);
	ap_due(ch);
	KUNIT_EXPECT_EQ(test,
			read_poll_timeout(md_on_since, ok, ok, 10000,
					  FAKE_WAIT_MS * 1000, false, f, w),
			0);
	KUNIT_EXPECT_TRUE(test, md_enabled(f, 1));
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_SWITCH_DEFERRED), 0);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_FIRST), 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_SWITCH_FAILED), 0);

	WRITE_ONCE(f->rs_hold, true);
	md_lose_answer(f, 1);
	own = ch_cnt(ch, OBMF_CH_OWN_RESET_PENDING);
	w = ch0_writes(f);
	device_release_driver(&ch->fdev->adev.dev);
	KUNIT_EXPECT_EQ(test, ch0_writes(f), w);
	KUNIT_EXPECT_GT(test, ch_cnt(ch, OBMF_CH_OWN_RESET_PENDING), own);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_UNBIND), 0);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_FIRST), 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_SWITCH_FAILED), 0);
}

/*
 * Errata 1 (3 Dec 2026): the put-off for the host's own reset backs off as a
 * deferral does, 200 ms doubling to 10 s, with no line at any time; a
 * call inside the interval sends nothing. The bit cleared, the next
 * switch goes out and ends it.
 */
static void obmf_test_rs_own_backoff(struct kunit *test)
{
	static const unsigned int ms[] = { 200,	 400,  800,   1600,
					   3200, 6400, 10000, 10000 };
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct obmf_channel *ch;
	struct obmf_test_fn *fn;
	struct test_log *log;
	unsigned int sends;
	u8 req[7];
	int i;

	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		kunit_skip(test, "Errata 1 layout only");
	fake_layout(f, memdev_chans, ARRAY_SIZE(memdev_chans));
	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	log = test_log_case(test, f->tp.dev);
	ch = chan(f, 2);
	fn = reset_fn(f, 2);
	memset(&chop, 0, sizeof(chop));
	WRITE_ONCE(f->chreset_nr, 2);
	WRITE_ONCE(f->rs_hold, true);
	memdev_read_req(req, OBMF_MEMDEV_READ, 0x10, 16);
	reset_fail_req(f, fn, 2, req, sizeof(req), -EIO);
	flush_work(&ch->reset_work);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_CH_RESET_FAILED), 1);
	for (i = 0; i < ARRAY_SIZE(ms); i++) {
		KUNIT_EXPECT_EQ(test, obmf_fdev_switch(&fn->fdev, true),
				-EAGAIN);
		KUNIT_EXPECT_EQ_MSG(test, ap_defer_ms(ch), ms[i], "check %d",
				    i);
		sends = READ_ONCE(f->sends);
		KUNIT_EXPECT_EQ(test, obmf_fdev_switch(&fn->fdev, true),
				-EAGAIN);
		KUNIT_EXPECT_EQ_MSG(test, READ_ONCE(f->sends), sends,
				    "check %d", i);
		ap_due(ch);
	}
	scoped_guard(mutex, &ch->ctl_lock)
		ch->defer_told -= msecs_to_jiffies(61 * MSEC_PER_SEC);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(&fn->fdev, true), -EAGAIN);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_OWN_RESET_PENDING),
			ARRAY_SIZE(ms) + 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_SWITCH_DEFERRED), 0);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_FIRST), 0);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, AP_STILL), 0);
	ap_ctl(f, 2, 0, OBMF_CH_CONTROL_RESET);
	ap_due(ch);
	KUNIT_EXPECT_EQ(test, obmf_fdev_switch(&fn->fdev, true), 0);
	KUNIT_EXPECT_EQ(test, ap_defer_ms(ch), 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_OWN_RESET_PENDING),
			ARRAY_SIZE(ms) + 1);
	fake_unbind(f);
}

static struct kunit_case obmf_memdev_host_cases[] = {
	KUNIT_CASE(obmf_test_md_cfg_refused),
	KUNIT_CASE(obmf_test_md_not_ready_then_data),
	KUNIT_CASE_SLOW(obmf_test_md_not_ready_quiet),
	KUNIT_CASE(obmf_test_md_sizes),
	KUNIT_CASE(obmf_test_md_max_read),
	KUNIT_CASE(obmf_test_md_resp_limit),
	KUNIT_CASE(obmf_test_md_commands),
	KUNIT_CASE(obmf_test_md_unbind_reads),
	KUNIT_CASE(obmf_test_md_mtd),
	KUNIT_CASE(obmf_test_md_erase),
	KUNIT_CASE(obmf_test_md_mtd_held),
	KUNIT_CASE(obmf_test_md_partition),
	KUNIT_CASE(obmf_test_md_mtd_fails),
	KUNIT_CASE(obmf_test_md_two_chans),
	KUNIT_CASE(obmf_test_md_rebind_one),
	KUNIT_CASE(obmf_test_md_names),
	KUNIT_CASE(obmf_test_md_name_held),
	KUNIT_CASE(obmf_test_md_no_name),
	KUNIT_CASE(obmf_test_md_commit_rules),
	KUNIT_CASE(obmf_test_md_recommit),
	KUNIT_CASE(obmf_test_md_swap_drains),
	KUNIT_CASE_SLOW(obmf_test_md_switch_retry),
	KUNIT_CASE_SLOW(obmf_test_md_on_unknown),
	KUNIT_CASE_SLOW(obmf_test_md_switch_answer_lost_held),
	KUNIT_CASE(obmf_test_md_left_on),
	KUNIT_CASE(obmf_test_md_unbind_fence),
	KUNIT_CASE(obmf_test_md_unplug_on),
	KUNIT_CASE(obmf_test_md_unbind_off_refused),
	KUNIT_CASE(obmf_test_md_unbind_off_enodev),
	KUNIT_CASE(obmf_test_md_unbind_off_ended),
	KUNIT_CASE(obmf_test_md_unbind_failed_on),
	KUNIT_CASE(obmf_test_md_unbind_driver_failed),
	KUNIT_CASE(obmf_test_md_commit_blocked_send),
	KUNIT_CASE_SLOW(obmf_test_md_commit_suspended),
	KUNIT_CASE_SLOW(obmf_test_md_ch_reset),
	KUNIT_CASE(obmf_test_md_ch_reset_stale),
	KUNIT_CASE_SLOW(obmf_test_md_ch_reset_commit_order),
	KUNIT_CASE(obmf_test_md_ch_reset_held_enable),
	KUNIT_CASE(obmf_test_md_ch_reset_switching_off),
	KUNIT_CASE(obmf_test_md_swap_committed),
	KUNIT_CASE(obmf_test_md_ch_reset_unbind_op),
	KUNIT_CASE_SLOW(obmf_test_md_ch_reset_failed_served),
	KUNIT_CASE_SLOW(obmf_test_md_state_reset_failed),
	KUNIT_CASE_SLOW(obmf_test_md_state_reset_ok),
	KUNIT_CASE_SLOW(obmf_test_md_state_held_over_reset),
	KUNIT_CASE_SLOW(obmf_test_md_state_reset_window),
	KUNIT_CASE_SLOW(obmf_test_md_ch_reset_fences),
	KUNIT_CASE_SLOW(obmf_test_md_ch_reset_rerun_drop),
	KUNIT_CASE(obmf_test_md_ch_reset_unplug_race),
	KUNIT_CASE(obmf_test_md_reset_restore),
	KUNIT_CASE(obmf_test_md_ch_reset_no_escalate),
	KUNIT_CASE_SLOW(obmf_test_md_ch_reset_stale_done),
	KUNIT_CASE(obmf_test_md_ch_reset_start_drop),
	KUNIT_CASE(obmf_test_md_ch_reset_queued_left),
	KUNIT_CASE(obmf_test_md_ch_reset_refused),
	KUNIT_CASE(obmf_test_md_ch_reset_coalesce_end),
	KUNIT_CASE(obmf_test_md_ch_reset_unbind_left),
	KUNIT_CASE(obmf_test_md_ch_reset_invalid_left),
	KUNIT_CASE(obmf_test_md_ch_reset_owed_left),
	KUNIT_CASE(obmf_test_md_no_image),
	KUNIT_CASE(obmf_test_layout_discover),
	KUNIT_CASE(obmf_test_layout_status_bits),
	KUNIT_CASE(obmf_test_apply_wire),
	KUNIT_CASE_SLOW(obmf_test_apply_quiet),
	KUNIT_CASE(obmf_test_apply_config_control),
	KUNIT_CASE(obmf_test_apply_confirm),
	KUNIT_CASE(obmf_test_apply_backoff),
	KUNIT_CASE(obmf_test_apply_backoff_two),
	KUNIT_CASE(obmf_test_apply_demote),
	KUNIT_CASE(obmf_test_apply_once),
	KUNIT_CASE(obmf_test_apply_unbind_reports),
	KUNIT_CASE(obmf_test_apply_poll_ended),
	KUNIT_CASE(obmf_test_apply_own),
	KUNIT_CASE(obmf_test_apply_own_off),
	KUNIT_CASE(obmf_test_rs_wire),
	KUNIT_CASE(obmf_test_rs_persistent_on),
	KUNIT_CASE_SLOW(obmf_test_rs_unconfirmed),
	KUNIT_CASE(obmf_test_rs_reswitch_failed),
	KUNIT_CASE(obmf_test_rs_reswitch_suspended),
	KUNIT_CASE(obmf_test_rs_own_apply),
	KUNIT_CASE_SLOW(obmf_test_rs_disabled),
	KUNIT_CASE(obmf_test_rs_dev_switched),
	KUNIT_CASE(obmf_test_rs_demote),
	KUNIT_CASE(obmf_test_rs_seeded),
	KUNIT_CASE_SLOW(obmf_test_rs_failed_read),
	KUNIT_CASE_SLOW(obmf_test_rs_state_edge),
	KUNIT_CASE_SLOW(obmf_test_rs_own_reset),
	KUNIT_CASE_SLOW(obmf_test_rs_own_backoff),
	KUNIT_CASE(obmf_test_layout_enable),
	KUNIT_CASE(obmf_test_layout_reset),
	KUNIT_CASE(obmf_test_layout_regs),
	KUNIT_CASE(obmf_test_layout_request_limit),
	KUNIT_CASE(obmf_test_layout_mixed),
	{}
};

static struct kunit_suite obmf_memdev_host_suite = {
	.name = "obmf-memdev-host",
	.suite_init = obmf_test_fn_suite_init,
	.suite_exit = obmf_test_fn_suite_exit,
	.test_cases = obmf_memdev_host_cases,
};

kunit_test_suite(obmf_memdev_host_suite);

#endif /* IS_BUILTIN(CONFIG_USB_OBMF_MEMDEV_HOST) */

/* The GPIO driver on the fake transport; only when built in */
#if IS_BUILTIN(CONFIG_GPIO_OBMF)

#define CH_GPIO_ONLY 1

/* A Table 77 entry; the fields not given 0 */
struct gt_line {
	u16 index;
	const char *name;
	u8 dir;
	u8 dflt;
	u8 drive;
	u8 bias;
};

/* Channel 1 only: GPIO, @limit bytes each way, @n lines in Table 76 form */
static struct obmf_fake *gt_create(struct kunit *test, u16 limit,
				   const struct gt_line *l, int n)
{
	const size_t esz = sizeof(struct obmf_gpio_cfg_entry);
	struct test_chan c = { OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER, "gpio",
			       limit, 0, OBMF_GPIO_COUNT_LEN + n * esz };
	struct obmf_fake *f = fake_create(test, FAKE_MAX_MSG, 0);
	struct obmf_gpio_cfg_entry *e;
	u8 *cfg;
	int i;

	fake_layout(f, &c, 1);
	cfg = f->mem + fake_ch_off(f, CH_GPIO_ONLY) + FAKE_CH_HDR_LEN;
	memset(cfg, 0, c.config_len);
	put_unaligned_le16(n, cfg);
	e = (struct obmf_gpio_cfg_entry *)(cfg + OBMF_GPIO_COUNT_LEN);
	for (i = 0; i < n; i++) {
		e[i].index = cpu_to_le16(l[i].index);
		if (l[i].name)
			memcpy(e[i].line.name, l[i].name,
			       min(strlen(l[i].name), sizeof(e[i].line.name)));
		e[i].line.direction = l[i].dir;
		e[i].line.default_output = l[i].dflt;
		e[i].line.drive = l[i].drive;
		e[i].line.bias = l[i].bias;
	}
	return f;
}

/* The configuration of channel 1, and its length in the header */
static u8 *gt_cfg(struct obmf_fake *f, u32 len)
{
	u8 *h = f->mem + fake_ch_off(f, CH_GPIO_ONLY);

	put_unaligned_le32(len, h + FAKE_CH_CONFIG_SIZE);
	return h + FAKE_CH_HDR_LEN;
}

static int gt_match(struct gpio_chip *gc, const void *data)
{
	return gc->parent == data;
}

KUNIT_DEFINE_ACTION_WRAPPER(gt_put_gdev, gpio_device_put,
			    struct gpio_device *);

/* Bind; the chip the GPIO driver registered on channel 1, or NULL */
static struct gpio_chip *gt_bind(struct obmf_fake *f)
{
	struct kunit *test = f->test;
	struct gpio_device *gdev;
	struct obmf_channel *ch;

	KUNIT_ASSERT_EQ(test, fake_bind(f), 0);
	KUNIT_ASSERT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);
	ch = chan(f, CH_GPIO_ONLY);
	KUNIT_ASSERT_NOT_NULL(test, ch->fdev);
	gdev = gpio_device_find(&ch->fdev->adev.dev, gt_match);
	if (!gdev)
		return NULL;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, gt_put_gdev, gdev),
			0);
	return gpio_device_get_chip(gdev);
}

KUNIT_DEFINE_ACTION_WRAPPER(gt_free_desc, gpiochip_free_own_desc,
			    struct gpio_desc *);

static struct gpio_desc *gt_desc(struct kunit *test, struct gpio_chip *gc,
				 unsigned int hw, enum gpiod_flags flags)
{
	struct gpio_desc *d;

	d = gpiochip_request_own_desc(gc, hw, "kunit",
				      GPIO_LOOKUP_FLAGS_DEFAULT, flags);
	if (!IS_ERR(d))
		KUNIT_ASSERT_EQ(test,
				kunit_add_action_or_reset(test, gt_free_desc, d),
				0);
	return d;
}

/* A reply of the echo and @n entries */
static void gt_reply(struct obmf_fake *f, u8 status, const u16 *ent, int n)
{
	struct fake_step s = {
		.how = FAKE_INLINE,
		.channel = -1,
		.echo = true,
		.status = status,
		.plen = 2 * n,
	};
	int i;

	for (i = 0; i < n; i++)
		put_unaligned_le16(ent[i], s.payload + 2 * i);
	fake_push(f, &s);
}

/* The payload of request @nth (from 0) on channel 1 */
static const u8 *gt_sent(struct obmf_fake *f, int nth, size_t *len)
{
	int i = -1;

	do
		i = fake_find(f, i + 1, FAKE_SEND, CH_GPIO_ONLY, 0);
	while (i >= 0 && nth--);
	KUNIT_ASSERT_GE(f->test, i, 0);
	*len = f->log[i].len - OBMF_HDR_LEN;
	return f->log[i].msg + OBMF_HDR_LEN;
}

static int gt_sends(struct obmf_fake *f)
{
	return fake_count(f, FAKE_SEND, CH_GPIO_ONLY, 0);
}

/*
 * gpiod_set_value_cansleep() and the chip's set() and set_multiple()
 * with their result. Before v6.17 they return void, and a case that
 * checks the result is skipped.
 */
static int gt_set_value(struct kunit *test, struct gpio_desc *desc, int value)
{
#ifdef OBMF_COMPAT_GPIO_SET_VOID
	kunit_skip(test, "gpiod_set_value() returns void on this kernel");
	return 0;
#else
	return gpiod_set_value_cansleep(desc, value);
#endif
}

static int gt_set(struct kunit *test, struct gpio_chip *gc, unsigned int hw,
		  int value)
{
#ifdef OBMF_COMPAT_GPIO_SET_VOID
	kunit_skip(test, "set() returns void on this kernel");
	return 0;
#else
	return gc->set(gc, hw, value);
#endif
}

static int gt_set_multiple(struct kunit *test, struct gpio_chip *gc,
			   unsigned long *mask, unsigned long *bits)
{
#ifdef OBMF_COMPAT_GPIO_SET_VOID
	kunit_skip(test, "set_multiple() returns void on this kernel");
	return 0;
#else
	return gc->set_multiple(gc, mask, bits);
#endif
}

#define GT_FULL_NAME "line-name-of-thirty-two-bytes-xx"

/*
 * Table 77: a line per listed index, the others holes; a direction,
 * default output, drive or bias out of range leaves the line out. A name
 * fills the 32 bytes without a NUL or is left out when it has a control
 * character. Nothing is sent at probe.
 */
static void obmf_test_gpio_lines(struct kunit *test)
{
	static const struct gt_line l[] = {
		{ 0, "in0", 1 },
		{ 1, "out1", 0, 1 },
		{ 3, GT_FULL_NAME, 0, 0, 1 },
		{ 4, "dir3", 3 },
		{ 5, "bad\tname", 1, 0, 2, 2 },
		{ 6, "bias3", 1, 0, 0, 3 },
		{ 7, "dflt3", 0, 3 },
		{ 8, "drive3", 0, 0, 3 },
	};
	struct obmf_fake *f = gt_create(test, 516, l, ARRAY_SIZE(l));
	struct gpio_chip *gc = gt_bind(f);
	static const bool valid[] = { 1, 1, 0, 1, 0, 1 };
	int i;

	KUNIT_ASSERT_NOT_NULL(test, gc);
	KUNIT_EXPECT_EQ(test, gc->ngpio, 6);
	KUNIT_EXPECT_TRUE(test, gc->can_sleep);
	KUNIT_EXPECT_STREQ(test, gc->label, "obmf-test_gpio");
	for (i = 0; i < ARRAY_SIZE(valid); i++)
		KUNIT_EXPECT_EQ_MSG(test, gpiochip_line_is_valid(gc, i),
				    valid[i], "line %d", i);
	KUNIT_ASSERT_NOT_NULL(test, gc->names);
	KUNIT_EXPECT_STREQ(test, gc->names[0], "in0");
	KUNIT_EXPECT_STREQ(test, gc->names[1], "out1");
	KUNIT_EXPECT_NULL(test, gc->names[2]);
	KUNIT_EXPECT_STREQ(test, gc->names[3], GT_FULL_NAME);
	KUNIT_EXPECT_NULL(test, gc->names[5]);
	KUNIT_EXPECT_EQ(test, gc->get_direction(gc, 0), GPIO_LINE_DIRECTION_IN);
	KUNIT_EXPECT_EQ(test, gc->get_direction(gc, 1),
			GPIO_LINE_DIRECTION_OUT);
	KUNIT_EXPECT_EQ(test, gc->get_direction(gc, 3),
			GPIO_LINE_DIRECTION_OUT);
	KUNIT_EXPECT_EQ(test, gc->get_direction(gc, 5), GPIO_LINE_DIRECTION_IN);
	KUNIT_EXPECT_EQ(test, PTR_ERR(gt_desc(test, gc, 2, GPIOD_ASIS)),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, gt_sends(f), 0);
}

/*
 * Get Values reads an input line; an output reads back the value last
 * set, from GPIO_DEFAULT_OUTPUT before any Set, with nothing sent. Set
 * Values carries the line and its value; a Set of an input is refused
 * before the wire.
 */
static void obmf_test_gpio_get_set(struct kunit *test)
{
	static const struct gt_line l[] = {
		{ 0, "in", 1 },
		{ 1, "out", 0, 1 },
	};
	static const u8 get[] = { OBMF_GPIO_GET_VALUES, 0x00, 0x00 };
	static const u8 set[] = { OBMF_GPIO_SET_VALUES, 0x01, 0x00 };
	struct obmf_fake *f = gt_create(test, 516, l, ARRAY_SIZE(l));
	struct gpio_chip *gc = gt_bind(f);
	struct gpio_desc *in, *out;
	const u8 *p;
	size_t len;

	KUNIT_ASSERT_NOT_NULL(test, gc);
	in = gt_desc(test, gc, 0, GPIOD_ASIS);
	out = gt_desc(test, gc, 1, GPIOD_ASIS);
	KUNIT_ASSERT_FALSE(test, IS_ERR(in));
	KUNIT_ASSERT_FALSE(test, IS_ERR(out));

	gt_reply(f, 0, (const u16[]){ 0x1000 }, 1);
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(in), 1);
	p = gt_sent(f, 0, &len);
	KUNIT_ASSERT_EQ(test, len, sizeof(get));
	KUNIT_EXPECT_MEMEQ(test, p, get, sizeof(get));
	gt_reply(f, 0, (const u16[]){ 0x0000 }, 1);
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(in), 0);

	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(out), 1);
	KUNIT_EXPECT_EQ(test, gt_sends(f), 2);
	gt_reply(f, 0, NULL, 0);
	KUNIT_EXPECT_EQ(test, gt_set_value(test, out, 0), 0);
	p = gt_sent(f, 2, &len);
	KUNIT_ASSERT_EQ(test, len, sizeof(set));
	KUNIT_EXPECT_MEMEQ(test, p, set, sizeof(set));
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(out), 0);

	KUNIT_EXPECT_EQ(test, gt_set(test, gc, 0, 1), -EPERM);
	KUNIT_EXPECT_EQ(test, gt_sends(f), 3);
}

/*
 * A Set the device refuses keeps the value last set; each Table 17 GPIO
 * status gives its errno, Errata 1's 0x43 -EIO; a Get or Set that times
 * out gives -ETIMEDOUT
 */
static void obmf_test_gpio_refused(struct kunit *test)
{
	static const struct gt_line l[] = {
		{ 0, "in", 1 },
		{ 1, "out", 0, 1 },
	};
	struct obmf_fake *f = gt_create(test, 516, l, ARRAY_SIZE(l));
	struct gpio_chip *gc = gt_bind(f);
	struct gpio_desc *in, *out;

	KUNIT_ASSERT_NOT_NULL(test, gc);
	in = gt_desc(test, gc, 0, GPIOD_ASIS);
	out = gt_desc(test, gc, 1, GPIOD_ASIS);
	KUNIT_ASSERT_FALSE(test, IS_ERR(in));
	KUNIT_ASSERT_FALSE(test, IS_ERR(out));

	gt_reply(f, OBMF_STATUS_GPIO_INVALID_OPERATION, NULL, 0);
	KUNIT_EXPECT_EQ(test, gt_set_value(test, out, 0), -EPERM);
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(out), 1);
	gt_reply(f, OBMF_STATUS_GPIO_INDEX_UNSUPPORTED, NULL, 0);
	KUNIT_EXPECT_EQ(test, gt_set_value(test, out, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(out), 1);
	gt_reply(f, OBMF_STATUS_GPIO_INDEX_UNSUPPORTED, NULL, 0);
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(in), -EINVAL);
	gt_reply(f, OBMF_STATUS_GPIO_IRQ_UNSUPPORTED, NULL, 0);
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(in), -EOPNOTSUPP);
	gt_reply(f, 0x43, NULL, 0);
	KUNIT_EXPECT_EQ(test, gt_set_value(test, out, 0), -EIO);
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(out), 1);

	fake_push(f, &(struct fake_step){ .how = FAKE_NEVER, .channel = -1 });
	KUNIT_EXPECT_EQ(test, gt_set_value(test, out, 0), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(out), 1);
	KUNIT_EXPECT_EQ(test, gt_sends(f), 6);
}

/*
 * A timeout status (Table 4 0x02) on a Get, a change of direction or a
 * Set reaches gpiolib's users as -ETIMEDOUT, as no answer does, and the
 * output keeps the value last set. Set returns void before v6.17, so
 * there only the change of direction checks a Set.
 */
static void obmf_test_gpio_timeout_status(struct kunit *test)
{
	static const struct gt_line l[] = {
		{ 0, "in", 1 },
		{ 1, "out", 0, 1 },
	};
	struct obmf_fake *f = gt_create(test, 516, l, ARRAY_SIZE(l));
	struct gpio_chip *gc = gt_bind(f);
	unsigned long mask = BIT(0), bits = 0;
	struct gpio_desc *in, *out;
	int sends = 3;

	KUNIT_ASSERT_NOT_NULL(test, gc);
	in = gt_desc(test, gc, 0, GPIOD_ASIS);
	out = gt_desc(test, gc, 1, GPIOD_ASIS);
	KUNIT_ASSERT_FALSE(test, IS_ERR(in));
	KUNIT_ASSERT_FALSE(test, IS_ERR(out));

	gt_reply(f, OBMF_STATUS_TIMEOUT, NULL, 0);
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(in), -ETIMEDOUT);
	gt_reply(f, OBMF_STATUS_TIMEOUT, NULL, 0);
	KUNIT_EXPECT_EQ(test, gc->get_multiple(gc, &mask, &bits), -ETIMEDOUT);
	gt_reply(f, OBMF_STATUS_TIMEOUT, NULL, 0);
	KUNIT_EXPECT_EQ(test, gpiod_direction_output(out, 0), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(out), 1);
#ifndef OBMF_COMPAT_GPIO_SET_VOID
	mask = BIT(1);
	gt_reply(f, OBMF_STATUS_TIMEOUT, NULL, 0);
	KUNIT_EXPECT_EQ(test, gpiod_set_value_cansleep(out, 0), -ETIMEDOUT);
	gt_reply(f, OBMF_STATUS_TIMEOUT, NULL, 0);
	KUNIT_EXPECT_EQ(test, gc->set_multiple(gc, &mask, &bits), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(out), 1);
	sends += 2;
#endif
	KUNIT_EXPECT_EQ(test, gt_sends(f), sends);
}

/*
 * Inside the driver a timeout status stays -ETIME: the core returns it,
 * and the failed Set's report carries it, while the GPIO user gets
 * -ETIMEDOUT
 */
static void obmf_test_gpio_timeout_report(struct kunit *test)
{
	static const struct gt_line l[] = { { 0, "out", 0, 1 } };
	struct obmf_fake *f = gt_create(test, 516, l, ARRAY_SIZE(l));
	struct gpio_chip *gc = gt_bind(f);
	struct gpio_desc *out;
	struct er_ctx *x;

	KUNIT_ASSERT_NOT_NULL(test, gc);
	test->priv = kunit_kzalloc(test, sizeof(*x), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, test->priv);
	x = er_start(test);
	out = gt_desc(test, gc, 0, GPIOD_ASIS);
	KUNIT_ASSERT_FALSE(test, IS_ERR(out));

	gt_reply(f, OBMF_STATUS_TIMEOUT, NULL, 0);
	KUNIT_EXPECT_EQ(test, er_req(chan(f, CH_GPIO_ONLY), 0), -ETIME);
	KUNIT_EXPECT_EQ(test, x->n, 0);

	gt_reply(f, OBMF_STATUS_TIMEOUT, NULL, 0);
	KUNIT_EXPECT_EQ(test, gpiod_direction_output(out, 0), -ETIMEDOUT);
	KUNIT_ASSERT_EQ(test, x->n, 1);
	KUNIT_EXPECT_EQ(test, x->rec[0].ev, OBMF_EV_GPIO_SET);
	KUNIT_EXPECT_EQ(test, x->rec[0].ch, CH_GPIO_ONLY);
	KUNIT_EXPECT_EQ(test, x->rec[0].a, 0);
	KUNIT_EXPECT_EQ(test, x->rec[0].b, -ETIME);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_GPIO_SET), 1);
}

/*
 * A Set the device takes is no event. One that fails, here busy, is one
 * event of its channel with the line and the errno, or line -1 for a Set
 * of several lines. A Set of an input, refused here or by the device
 * (-EPERM), and one that finds the device gone (-ENODEV) or that the
 * unplug ends (-ESHUTDOWN) are none.
 */
static void obmf_test_gpio_set_report(struct kunit *test)
{
	static const struct gt_line l[] = {
		{ 0, "in", 1 },
		{ 1, "out", 0, 1 },
	};
	struct obmf_fake *f = gt_create(test, 516, l, ARRAY_SIZE(l));
	struct gpio_chip *gc = gt_bind(f);
	struct fake_step gone = { .send_ret = -ENODEV };
	struct fake_step ended = { .send_ret = -ESHUTDOWN };
	unsigned long mask = BIT(1), bits = 0;
	struct er_ctx *x;

	KUNIT_ASSERT_NOT_NULL(test, gc);
	test->priv = kunit_kzalloc(test, sizeof(*x), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, test->priv);
	x = er_start(test);

	gt_reply(f, 0, NULL, 0);
	KUNIT_EXPECT_EQ(test, gt_set(test, gc, 1, 1), 0);
	gt_reply(f, 0, NULL, 0);
	KUNIT_EXPECT_EQ(test, gt_set_multiple(test, gc, &mask, &bits), 0);
	KUNIT_EXPECT_EQ(test, x->n, 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_GPIO_SET), 0);

	gt_reply(f, OBMF_STATUS_BUSY, NULL, 0);
	KUNIT_EXPECT_EQ(test, gt_set(test, gc, 1, 0), -EBUSY);
	gt_reply(f, OBMF_STATUS_BUSY, NULL, 0);
	KUNIT_EXPECT_EQ(test, gt_set_multiple(test, gc, &mask, &bits), -EBUSY);
	KUNIT_ASSERT_EQ(test, x->n, 2);
	KUNIT_EXPECT_EQ(test, x->rec[0].ev, OBMF_EV_GPIO_SET);
	KUNIT_EXPECT_EQ(test, x->rec[0].ch, CH_GPIO_ONLY);
	KUNIT_EXPECT_EQ(test, x->rec[0].a, 1);
	KUNIT_EXPECT_EQ(test, x->rec[0].b, -EBUSY);
	KUNIT_EXPECT_EQ(test, x->rec[1].ev, OBMF_EV_GPIO_SET);
	KUNIT_EXPECT_EQ(test, x->rec[1].a, -1);
	KUNIT_EXPECT_EQ(test, x->rec[1].b, -EBUSY);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_GPIO_SET), 2);

	KUNIT_EXPECT_EQ(test, gt_set(test, gc, 0, 1), -EPERM);
	mask = BIT(0) | BIT(1);
	KUNIT_EXPECT_EQ(test, gt_set_multiple(test, gc, &mask, &bits), -EPERM);
	mask = BIT(1);
	gt_reply(f, OBMF_STATUS_GPIO_INVALID_OPERATION, NULL, 0);
	KUNIT_EXPECT_EQ(test, gt_set(test, gc, 1, 0), -EPERM);
	gt_reply(f, OBMF_STATUS_GPIO_INVALID_OPERATION, NULL, 0);
	KUNIT_EXPECT_EQ(test, gt_set_multiple(test, gc, &mask, &bits), -EPERM);
	fake_push(f, &gone);
	KUNIT_EXPECT_EQ(test, gt_set(test, gc, 1, 0), -ENODEV);
	fake_push(f, &gone);
	KUNIT_EXPECT_EQ(test, gt_set_multiple(test, gc, &mask, &bits), -ENODEV);
	fake_push(f, &ended);
	KUNIT_EXPECT_EQ(test, gt_set(test, gc, 1, 0), -ESHUTDOWN);
	fake_push(f, &ended);
	KUNIT_EXPECT_EQ(test, gt_set_multiple(test, gc, &mask, &bits),
			-ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, x->n, 2);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_GPIO_SET), 2);
	KUNIT_EXPECT_EQ(test, gt_sends(f), 10);
}

/*
 * An output reads the value last set only while the device
 * works: suspended, a Get of it alone or with other outputs is -EAGAIN;
 * after the fatal stop -EIO. Nothing is sent.
 */
static void obmf_test_gpio_failed_get(struct kunit *test)
{
	static const struct gt_line l[] = {
		{ 0, "out-0", 0, 1 },
		{ 1, "out-1", 0, 0 },
	};
	struct obmf_fake *f = gt_create(test, 516, l, ARRAY_SIZE(l));
	struct gpio_chip *gc = gt_bind(f);
	unsigned long mask = BIT(0) | BIT(1), bits = 0;

	KUNIT_ASSERT_NOT_NULL(test, gc);
	KUNIT_EXPECT_EQ(test, gc->get(gc, 0), 1);
	KUNIT_EXPECT_EQ(test, gc->get_multiple(gc, &mask, &bits), 0);
	KUNIT_EXPECT_EQ(test, bits, BIT(0));

	KUNIT_ASSERT_EQ(test, obmf_core_quiesce(f->core), 0);
	KUNIT_EXPECT_EQ(test, gc->get(gc, 0), -EAGAIN);
	KUNIT_EXPECT_EQ(test, gc->get_multiple(gc, &mask, &bits), -EAGAIN);
	KUNIT_ASSERT_EQ(test, obmf_core_resume(f->core), 0);
	KUNIT_EXPECT_EQ(test, gc->get(gc, 1), 0);

	obmf_core_fatal(f->core, -EPROTO);
	KUNIT_EXPECT_EQ(test, gc->get(gc, 0), -EIO);
	KUNIT_EXPECT_EQ(test, gc->get(gc, 1), -EIO);
	KUNIT_EXPECT_EQ(test, gc->get_multiple(gc, &mask, &bits), -EIO);
	mask = BIT(1);
	KUNIT_EXPECT_EQ(test, gc->get_multiple(gc, &mask, &bits), -EIO);
	KUNIT_EXPECT_EQ(test, gt_sends(f), 0);
}

/*
 * Table 19: a Get answered with another line, a line beyond the chip, a
 * value above 1, too few entries or the wrong echo is -EPROTO and a
 * protocol error. Entries after the ones asked for are not read, in a
 * Get or a Set.
 */
static void obmf_test_gpio_bad_reply(struct kunit *test)
{
	static const struct gt_line l[] = {
		{ 0, "in", 1 },
		{ 1, "out", 0, 1 },
	};
	struct obmf_fake *f = gt_create(test, 516, l, ARRAY_SIZE(l));
	struct gpio_chip *gc = gt_bind(f);
	struct obmf_channel *ch = chan(f, CH_GPIO_ONLY);
	struct fake_step s = {
		.how = FAKE_INLINE,
		.channel = -1,
		.plen = 3,
		.payload = { OBMF_GPIO_SET_VALUES, 0x00, 0x10 },
	};
	struct gpio_desc *in, *out;

	KUNIT_ASSERT_NOT_NULL(test, gc);
	in = gt_desc(test, gc, 0, GPIOD_ASIS);
	out = gt_desc(test, gc, 1, GPIOD_ASIS);
	KUNIT_ASSERT_FALSE(test, IS_ERR(in));
	KUNIT_ASSERT_FALSE(test, IS_ERR(out));

	gt_reply(f, 0, (const u16[]){ 0x1001 }, 1);
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(in), -EPROTO);
	gt_reply(f, 0, (const u16[]){ 0x0040 }, 1);
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(in), -EPROTO);
	gt_reply(f, 0, (const u16[]){ 0x0fff }, 1);
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(in), -EPROTO);
	gt_reply(f, 0, (const u16[]){ 0x2000 }, 1);
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(in), -EPROTO);
	gt_reply(f, 0, (const u16[]){ 0x1000, 0x1000 }, 2);
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(in), 1);
	gt_reply(f, 0, NULL, 0);
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(in), -EPROTO);
	fake_push(f, &s);
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(in), -EPROTO);
	gt_reply(f, 0, (const u16[]){ 0x0001 }, 1);
	KUNIT_EXPECT_EQ(test, gt_set_value(test, out, 0), 0);
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(out), 0);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_PROTOCOL_ERRORS), 6);
	gt_reply(f, 0, (const u16[]){ 0x1000 }, 1);
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(in), 1);
}

/*
 * The direction is fixed: asking an output for input or an input for
 * output is -EINVAL with nothing sent; an output's own direction sets its
 * value
 */
static void obmf_test_gpio_direction(struct kunit *test)
{
	static const struct gt_line l[] = {
		{ 0, "in", 1 },
		{ 1, "out", 0, 0 },
	};
	static const u8 set[] = { OBMF_GPIO_SET_VALUES, 0x01, 0x10 };
	struct obmf_fake *f = gt_create(test, 516, l, ARRAY_SIZE(l));
	struct gpio_chip *gc = gt_bind(f);
	struct gpio_desc *in, *out;
	const u8 *p;
	size_t len;

	KUNIT_ASSERT_NOT_NULL(test, gc);
	KUNIT_EXPECT_EQ(test, PTR_ERR(gt_desc(test, gc, 0, GPIOD_OUT_LOW)),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, PTR_ERR(gt_desc(test, gc, 1, GPIOD_IN)),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, gt_sends(f), 0);

	in = gt_desc(test, gc, 0, GPIOD_IN);
	KUNIT_ASSERT_FALSE(test, IS_ERR(in));
	KUNIT_EXPECT_EQ(test, gt_sends(f), 0);
	gt_reply(f, 0, NULL, 0);
	out = gt_desc(test, gc, 1, GPIOD_OUT_HIGH);
	KUNIT_ASSERT_FALSE(test, IS_ERR(out));
	p = gt_sent(f, 0, &len);
	KUNIT_ASSERT_EQ(test, len, sizeof(set));
	KUNIT_EXPECT_MEMEQ(test, p, set, sizeof(set));
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(out), 1);
}

/*
 * Three lines a message (a limit of 11 in the 1.0.0 layout, which counts
 * the header; 7 in Errata 1). A Get of inputs and outputs reads
 * the inputs only, split 3 + 2, the entries in any order; a Set carries
 * the masked lines only, split 3 + 1. A failed second message keeps the
 * values of the first. A reply that repeats a line or names one not asked
 * for is -EPROTO, and the next Get is matched afresh.
 */
static void obmf_test_gpio_multiple(struct kunit *test)
{
	static const struct gt_line l[] = {
		{ 0, "i0", 1 }, { 1, "i1", 1 }, { 2, "i2", 1 },
		{ 3, "i3", 1 }, { 4, "i4", 1 }, { 5, "o5", 0, 1 },
		{ 6, "o6", 0, 0 }, { 7, "o7", 0, 1 }, { 8, "o8", 0, 0 },
	};
	static const u8 get0[] = { OBMF_GPIO_GET_VALUES, 0x00, 0x00, 0x01,
				   0x00, 0x02, 0x00 };
	static const u8 get1[] = { OBMF_GPIO_GET_VALUES, 0x03, 0x00, 0x04,
				   0x00 };
	static const u8 set0[] = { OBMF_GPIO_SET_VALUES, 0x05, 0x00, 0x06,
				   0x10, 0x07, 0x00 };
	static const u8 set1[] = { OBMF_GPIO_SET_VALUES, 0x08, 0x10 };
	static const u8 set2[] = { OBMF_GPIO_SET_VALUES, 0x05, 0x10, 0x07,
				   0x10 };
	struct obmf_fake *f =
		gt_create(test, FAKE_LIMIT_HDR + 7, l, ARRAY_SIZE(l));
	struct gpio_chip *gc = gt_bind(f);
	unsigned long mask, bits;
	const u8 *p;
	size_t len;

	KUNIT_ASSERT_NOT_NULL(test, gc);
	KUNIT_ASSERT_EQ(test, chan(f, CH_GPIO_ONLY)->info.quirks.gpio_per_get,
			3);

	gt_reply(f, 0, (const u16[]){ 0x1002, 0x0000, 0x1001 }, 3);
	gt_reply(f, 0, (const u16[]){ 0x1004, 0x0003 }, 2);
	mask = 0x7f;
	bits = BIT(7);
	KUNIT_EXPECT_EQ(test, gc->get_multiple(gc, &mask, &bits), 0);
	KUNIT_EXPECT_EQ(test, bits, BIT(7) | BIT(5) | BIT(4) | BIT(2) | BIT(1));
	KUNIT_ASSERT_EQ(test, gt_sends(f), 2);
	p = gt_sent(f, 0, &len);
	KUNIT_ASSERT_EQ(test, len, sizeof(get0));
	KUNIT_EXPECT_MEMEQ(test, p, get0, sizeof(get0));
	p = gt_sent(f, 1, &len);
	KUNIT_ASSERT_EQ(test, len, sizeof(get1));
	KUNIT_EXPECT_MEMEQ(test, p, get1, sizeof(get1));

	gt_reply(f, 0, NULL, 0);
	gt_reply(f, 0, NULL, 0);
	mask = 0x1e0;
	bits = BIT(8) | BIT(6);
	KUNIT_EXPECT_EQ(test, gt_set_multiple(test, gc, &mask, &bits), 0);
	KUNIT_ASSERT_EQ(test, gt_sends(f), 4);
	p = gt_sent(f, 2, &len);
	KUNIT_ASSERT_EQ(test, len, sizeof(set0));
	KUNIT_EXPECT_MEMEQ(test, p, set0, sizeof(set0));
	p = gt_sent(f, 3, &len);
	KUNIT_ASSERT_EQ(test, len, sizeof(set1));
	KUNIT_EXPECT_MEMEQ(test, p, set1, sizeof(set1));

	gt_reply(f, 0, NULL, 0);
	mask = BIT(7) | BIT(5);
	bits = BIT(7) | BIT(5);
	KUNIT_EXPECT_EQ(test, gt_set_multiple(test, gc, &mask, &bits), 0);
	KUNIT_ASSERT_EQ(test, gt_sends(f), 5);
	p = gt_sent(f, 4, &len);
	KUNIT_ASSERT_EQ(test, len, sizeof(set2));
	KUNIT_EXPECT_MEMEQ(test, p, set2, sizeof(set2));

	gt_reply(f, 0, NULL, 0);
	gt_reply(f, OBMF_STATUS_GPIO_INVALID_OPERATION, NULL, 0);
	mask = 0x1e0;
	bits = 0;
	KUNIT_EXPECT_EQ(test, gt_set_multiple(test, gc, &mask, &bits), -EPERM);
	KUNIT_EXPECT_EQ(test, gt_sends(f), 7);
	bits = 0;
	KUNIT_EXPECT_EQ(test, gc->get_multiple(gc, &mask, &bits), 0);
	KUNIT_EXPECT_EQ(test, bits, BIT(8));

	mask = BIT(5) | BIT(0);
	KUNIT_EXPECT_EQ(test, gt_set_multiple(test, gc, &mask, &bits), -EPERM);
	KUNIT_EXPECT_EQ(test, gt_sends(f), 7);

	mask = 0x3;
	gt_reply(f, 0, (const u16[]){ 0x0000, 0x0000 }, 2);
	KUNIT_EXPECT_EQ(test, gc->get_multiple(gc, &mask, &bits), -EPROTO);
	gt_reply(f, 0, (const u16[]){ 0x0000, 0x0002 }, 2);
	KUNIT_EXPECT_EQ(test, gc->get_multiple(gc, &mask, &bits), -EPROTO);
	gt_reply(f, 0, (const u16[]){ 0x0001, 0x1000 }, 2);
	bits = 0;
	KUNIT_EXPECT_EQ(test, gc->get_multiple(gc, &mask, &bits), 0);
	KUNIT_EXPECT_EQ(test, bits, BIT(0));
	KUNIT_EXPECT_EQ(test, gt_sends(f), 10);
}

/* Bind @f; the GPIO driver must not take the channel */
static void gt_refused(struct kunit *test, struct obmf_fake *f,
		       const char *what)
{
	KUNIT_EXPECT_NULL_MSG(test, gt_bind(f), "%s", what);
	KUNIT_EXPECT_NULL_MSG(test, chan(f, CH_GPIO_ONLY)->fdev->adev.dev.driver,
			      "%s", what);
	KUNIT_EXPECT_EQ_MSG(test, gt_sends(f), 0, "%s", what);
}

/*
 * Table 76: a configuration shorter than GPIO_COUNT, a count above 4096
 * or longer than the data, an index listed twice (also under the
 * reserved bits [15:12], which are not read), no line, or no line in
 * range refuses the channel; so does a capacity of no line. Expected:
 * "configuration data too short", "GPIO_COUNT 4097 above 4096",
 * "configuration data too short for 2 lines", "GPIO_INDEX 0 listed
 * twice", "GPIO_INDEX 1 listed twice", "1 lines out of range, left out",
 * "channel limits 1/1 too small".
 */
static void obmf_test_gpio_config(struct kunit *test)
{
	struct gpio_chip *gc;
	static const struct gt_line l[] = {
		{ 0, "a", 1 },
		{ 1, "b", 0 },
	};
	static const struct gt_line twice[] = {
		{ 0, "a", 1 },
		{ 1, "b", 0 },
		{ 1, "c", 1 },
	};
	static const struct gt_line range[] = {
		{ 0, "a", 3 },
	};
	struct obmf_fake *f;
	u8 *cfg;

	f = gt_create(test, 516, l, 0);
	gt_cfg(f, 0);
	gt_refused(test, f, "config_size 0");

	f = gt_create(test, 516, l, 0);
	gt_cfg(f, 1);
	gt_refused(test, f, "config_size 1");

	f = gt_create(test, 516, l, 0);
	gt_refused(test, f, "GPIO_COUNT 0");

	f = gt_create(test, 516, l, ARRAY_SIZE(l));
	put_unaligned_le16(OBMF_GPIO_LINES + 1, gt_cfg(f, 2 + 2 * 50));
	gt_refused(test, f, "GPIO_COUNT 4097");

	f = gt_create(test, 516, l, ARRAY_SIZE(l));
	gt_cfg(f, 2 + 50 + 49);
	gt_refused(test, f, "short table");

	f = gt_create(test, 516, l, ARRAY_SIZE(l));
	cfg = gt_cfg(f, 2 + 2 * 50);
	put_unaligned_le16(0x1001, cfg + 2 + 50);
	gc = gt_bind(f);
	KUNIT_ASSERT_NOT_NULL(test, gc);
	KUNIT_EXPECT_EQ(test, gc->ngpio, 2);
	KUNIT_EXPECT_STREQ(test, gc->names[1], "b");

	f = gt_create(test, 516, l, ARRAY_SIZE(l));
	cfg = gt_cfg(f, 2 + 2 * 50);
	put_unaligned_le16(0x1000, cfg + 2 + 50);
	gt_refused(test, f, "index 0 twice under the reserved bits");

	f = gt_create(test, 516, twice, ARRAY_SIZE(twice));
	gt_refused(test, f, "index listed twice");

	f = gt_create(test, 516, range, ARRAY_SIZE(range));
	gt_refused(test, f, "no line in range");

	f = gt_create(test, FAKE_LIMIT_HDR + 1, l, ARRAY_SIZE(l));
	gt_refused(test, f, "capacity 0");
	KUNIT_EXPECT_EQ(test, chan(f, CH_GPIO_ONLY)->info.quirks.gpio_per_get,
			0);
}

/*
 * OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026), Issue 2, in either layout: a Disabled
 * line (GPIO_DIRECTION 0x02) is a hole, left out without the out-of-range
 * warning; a High impedance default output (GPIO_DEFAULT_OUTPUT 0x02)
 * gives an output line whose value is 0 until set, and an input line
 * that ignores it; the value 3 of either is out of range: "2 lines out
 * of range, left out", the Disabled line not counted. A configuration of
 * Disabled lines alone has no line.
 */
static void obmf_test_gpio_issue2(struct kunit *test)
{
	static const struct gt_line l[] = {
		{ 0, "in", 1 },	       { 1, "off", 2 }, { 2, "hiz", 0, 2 },
		{ 3, "in-hiz", 1, 2 }, { 4, "bad", 3 }, { 5, "bad-out", 0, 3 },
	};
	static const char two[] = "2 lines out of range, left out";
	static const struct gt_line off[] = {
		{ 0, "off", 2 },
		{ 1, "off2", 2, 1 },
	};
	struct test_log *log;
	struct gpio_chip *gc;
	struct gpio_desc *d;
	struct obmf_fake *f;

	f = gt_create(test, 516, l, ARRAY_SIZE(l));
	log = test_log_case(test, f->tp.dev);
	scoped_guard(raw_spinlock_irqsave, &log->lock)
		strscpy(log->dev2, "out of range");
	gc = gt_bind(f);
	KUNIT_ASSERT_NOT_NULL(test, gc);
	KUNIT_EXPECT_EQ(test, gc->ngpio, 4);
	KUNIT_EXPECT_TRUE(test, gpiochip_line_is_valid(gc, 0));
	KUNIT_EXPECT_FALSE(test, gpiochip_line_is_valid(gc, 1));
	KUNIT_EXPECT_TRUE(test, gpiochip_line_is_valid(gc, 2));
	KUNIT_EXPECT_TRUE(test, gpiochip_line_is_valid(gc, 3));
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "out of range"), 1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, two), 1);
	d = gt_desc(test, gc, 2, GPIOD_ASIS);
	KUNIT_ASSERT_FALSE(test, IS_ERR(d));
	KUNIT_EXPECT_EQ(test, gpiod_get_direction(d), GPIO_LINE_DIRECTION_OUT);
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(d), 0);
	d = gt_desc(test, gc, 3, GPIOD_ASIS);
	KUNIT_ASSERT_FALSE(test, IS_ERR(d));
	KUNIT_EXPECT_EQ(test, gpiod_get_direction(d), GPIO_LINE_DIRECTION_IN);
	KUNIT_EXPECT_EQ(test, gt_sends(f), 0);

	f = gt_create(test, 516, off, ARRAY_SIZE(off));
	gt_refused(test, f, "Disabled lines alone");
}

/* A Get run from a work item, so the test can unbind while it waits */
struct gt_get {
	struct work_struct work;
	struct gpio_desc *desc;
	int ret;
	struct completion done;
};

static void gt_get_work(struct work_struct *w)
{
	struct gt_get *g = container_of(w, struct gt_get, work);

	g->ret = gpiod_get_value_cansleep(g->desc);
	complete(&g->done);
}

static void gt_get_flush(void *data)
{
	struct gt_get *g = data;

	flush_work(&g->work);
}

static struct gt_get *gt_get_start(struct obmf_fake *f, struct gpio_desc *d)
{
	struct kunit *test = f->test;
	struct gt_get *g;

	g = kunit_kzalloc(test, sizeof(*g), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, g);
	g->desc = d;
	init_completion(&g->done);
	INIT_WORK(&g->work, gt_get_work);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, gt_get_flush, g),
			0);
	queue_work(f->callwq, &g->work);
	return g;
}

/*
 * Unbind with a line held and a Get in flight: the Get ends when it times
 * out; the held line then reads -ENODEV with nothing sent, and is freed
 * after the chip is gone
 */
static void obmf_test_gpio_unbind(struct kunit *test)
{
	static const struct gt_line l[] = {
		{ 0, "in", 1 },
		{ 1, "out", 0, 1 },
	};
	struct obmf_fake *f = gt_create(test, 516, l, ARRAY_SIZE(l));
	struct gpio_chip *gc = gt_bind(f);
	struct gpio_desc *in;
	unsigned int sends;
	struct gt_get *g;

	KUNIT_ASSERT_NOT_NULL(test, gc);
	in = gt_desc(test, gc, 0, GPIOD_ASIS);
	KUNIT_ASSERT_FALSE(test, IS_ERR(in));

	fake_push(f, &(struct fake_step){ .how = FAKE_NEVER, .channel = -1 });
	sends = f->sends;
	g = gt_get_start(f, in);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, sends + 1));
	fake_unbind(f);
	KUNIT_ASSERT_TRUE(test, test_wait(&g->done));
	KUNIT_EXPECT_EQ(test, g->ret, -ETIMEDOUT);

	sends = gt_sends(f);
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(in), -ENODEV);
	KUNIT_EXPECT_EQ(test, gt_sends(f), sends);
	kunit_release_action(test, gt_free_desc, in);
}

/*
 * The chip label keeps the channel name: a 32-byte device name is cut so
 * that "<device name>_gpio" fits the 31 bytes the GPIO uAPI reports
 */
static void obmf_test_gpio_label(struct kunit *test)
{
	static const struct gt_line l[] = { { 0, "in", 1 } };
	struct obmf_fake *f = gt_create(test, 516, l, ARRAY_SIZE(l));
	struct gpio_chip *gc;

	memcpy(f->mem + 6, "0123456789abcdef0123456789abcdef", 32);
	gc = gt_bind(f);
	KUNIT_ASSERT_NOT_NULL(test, gc);
	KUNIT_EXPECT_STREQ(test, gc->label, "0123456789abcdef0123456789_gpio");
	KUNIT_EXPECT_EQ(test, gt_sends(f), 0);
}

static int gt_answers(struct obmf_fake *f)
{
	return fake_count(f, FAKE_SEND, CH_GPIO_ONLY, 1);
}

/* A consumer's interrupt of a line; with @f, the answers sent at its call */
struct gt_irq {
	atomic_t calls;
	int irq;
	struct obmf_fake *f;
	int answers;
};

static irqreturn_t gt_irq_hard(int irq, void *data)
{
	return IRQ_HANDLED;
}

static irqreturn_t gt_irq_thread(int irq, void *data)
{
	struct gt_irq *g = data;

	if (g->f)
		g->answers = gt_answers(g->f);
	atomic_inc(&g->calls);
	return IRQ_HANDLED;
}

static void gt_free_irq(void *data)
{
	struct gt_irq *g = data;

	free_irq(g->irq, g);
}

/* Request the threaded interrupt of @d with the trigger in @flags */
static int gt_irq_request(struct kunit *test, struct gpio_desc *d,
			  unsigned long flags, struct gt_irq **gp)
{
	struct gt_irq *g = kunit_kzalloc(test, sizeof(*g), GFP_KERNEL);
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, g);
	*gp = g;
	g->irq = gpiod_to_irq(d);
	KUNIT_ASSERT_GT(test, g->irq, 0);
	ret = request_threaded_irq(g->irq, NULL, gt_irq_thread,
				   IRQF_ONESHOT | flags, "kunit", g);
	if (!ret)
		KUNIT_ASSERT_EQ(test,
				kunit_add_action_or_reset(test, gt_free_irq, g),
				0);
	return ret;
}

/* Inject GPIO command @cmd with @n entries and deliver it */
static void gt_dreq(struct obmf_fake *f, u8 cmd, const u16 *ent, int n)
{
	u8 req[1 + 2 * 4];
	int i;

	req[0] = cmd;
	for (i = 0; i < n; i++)
		put_unaligned_le16(ent[i], req + 1 + 2 * i);
	fake_inject(f, CH_GPIO_ONLY, 0, req, 1 + 2 * n);
	flush_workqueue(f->core->wq);
}

/* The last answer on channel 1: @status and the echo of @cmd */
static void gt_answer(struct obmf_fake *f, u8 status, u8 cmd, const char *what)
{
	struct fake_rec *r = last_answer(f, CH_GPIO_ONLY);

	KUNIT_EXPECT_EQ_MSG(f->test, r->msg[1], OBMF_HDR_RQRESP | status, "%s",
			    what);
	KUNIT_EXPECT_EQ_MSG(f->test, r->len, OBMF_HDR_LEN + 1, "%s", what);
	KUNIT_EXPECT_EQ_MSG(f->test, r->msg[4], cmd, "%s", what);
}

/*
 * Table 18: an input's edge interrupt is configured with Set Interrupt
 * Config only when the irq core syncs: rising when requested, both edges
 * on a new type, disable when an unlazy disable masks it, both again on
 * enable, disable when freed. gpiolib sees the line as an enabled
 * interrupt only while it is unmasked. A level type, an output line, a
 * hole or a request with no thread handler is refused with nothing sent.
 */
static void obmf_test_gpio_irq_request(struct kunit *test)
{
	static const struct gt_line l[] = {
		{ 0, "in0", 1 },
		{ 1, "out1", 0, 1 },
		{ 3, "in3", 1 },
	};
	static const u8 want[][3] = {
		{ OBMF_GPIO_SET_INTERRUPT_CONFIG, 0x00, 0x30 },
		{ OBMF_GPIO_SET_INTERRUPT_CONFIG, 0x00, 0x50 },
		{ OBMF_GPIO_SET_INTERRUPT_CONFIG, 0x00, 0x00 },
		{ OBMF_GPIO_SET_INTERRUPT_CONFIG, 0x00, 0x50 },
		{ OBMF_GPIO_SET_INTERRUPT_CONFIG, 0x03, 0x40 },
		{ OBMF_GPIO_SET_INTERRUPT_CONFIG, 0x00, 0x00 },
	};
	struct obmf_fake *f = gt_create(test, 516, l, ARRAY_SIZE(l));
	struct gpio_chip *gc = gt_bind(f);
	struct gpio_desc *in0, *out1, *in3;
	struct gt_irq *a, *b;
	const u8 *p;
	size_t len;
	int i, irq, ret;

	KUNIT_ASSERT_NOT_NULL(test, gc);
	f->dflt.plen = 0;
	in0 = gt_desc(test, gc, 0, GPIOD_IN);
	out1 = gt_desc(test, gc, 1, GPIOD_ASIS);
	in3 = gt_desc(test, gc, 3, GPIOD_IN);
	KUNIT_ASSERT_FALSE(test, IS_ERR(in0));
	KUNIT_ASSERT_FALSE(test, IS_ERR(out1));
	KUNIT_ASSERT_FALSE(test, IS_ERR(in3));

	KUNIT_EXPECT_EQ(test, gc->to_irq(gc, 2), -ENXIO);
	KUNIT_EXPECT_EQ(test,
			gt_irq_request(test, out1, IRQF_TRIGGER_RISING, &b),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, gt_irq_request(test, in3, IRQF_TRIGGER_HIGH, &b),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, gt_irq_request(test, in3, IRQF_TRIGGER_LOW, &b),
			-EINVAL);
	irq = gpiod_to_irq(in3);
	KUNIT_ASSERT_GT(test, irq, 0);
	ret = request_irq(irq, gt_irq_hard, IRQF_TRIGGER_RISING, "kunit", NULL);
	if (!ret)
		free_irq(irq, NULL);
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);
	KUNIT_EXPECT_EQ(test, gt_sends(f), 0);

	KUNIT_ASSERT_EQ(test,
			gt_irq_request(test, in0, IRQF_TRIGGER_RISING, &a), 0);
	KUNIT_EXPECT_EQ(test, gt_sends(f), 1);
	KUNIT_EXPECT_EQ(test, gpiod_direction_output(in0, 0), -EIO);
	KUNIT_EXPECT_EQ(test, irq_set_irq_type(a->irq, IRQ_TYPE_EDGE_BOTH), 0);
	KUNIT_EXPECT_EQ(test, irq_set_irq_type(a->irq, IRQ_TYPE_LEVEL_HIGH),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, gt_sends(f), 2);
	irq_set_status_flags(a->irq, IRQ_DISABLE_UNLAZY);
	disable_irq(a->irq);
	KUNIT_EXPECT_EQ(test, gpiod_direction_output(in0, 0), -EINVAL);
	enable_irq(a->irq);
	KUNIT_EXPECT_EQ(test, gpiod_direction_output(in0, 0), -EIO);
	KUNIT_ASSERT_EQ(test,
			gt_irq_request(test, in3, IRQF_TRIGGER_FALLING, &b), 0);
	kunit_release_action(test, gt_free_irq, a);
	KUNIT_EXPECT_EQ(test, gpiod_direction_output(in0, 0), -EINVAL);

	KUNIT_ASSERT_EQ(test, gt_sends(f), ARRAY_SIZE(want));
	for (i = 0; i < ARRAY_SIZE(want); i++) {
		p = gt_sent(f, i, &len);
		KUNIT_ASSERT_EQ(test, len, sizeof(want[i]));
		KUNIT_EXPECT_MEMEQ_MSG(test, p, want[i], sizeof(want[i]),
				       "send %d", i);
	}
}

/*
 * Table 18: an Interrupt Notify is answered success before it runs the
 * handler of each line it lists, the last line (n - 1) too; a Datagram
 * runs them with no answer. A line at or past the chip (n, 64: the word
 * after the chip's bitmap, so that a missing bound is seen under KASAN,
 * 4095), a hole, an odd length or no entry makes the request malformed:
 * answered invalid, a Datagram not at all, and none of its lines handled.
 * The data bits, reserved, are not read. A line with no interrupt
 * requested, or one freed, is counted in gpio_irq_unused. Another command
 * gets the core's answer.
 */
static void obmf_test_gpio_irq_notify(struct kunit *test)
{
	static const struct gt_line l[] = {
		{ 0, "in0", 1 },
		{ 1, "out1", 0, 1 },
		{ 3, "in3", 1 },
	};
	static const struct {
		const char *what;
		u8 len;
		u8 req[5];
	} bad[] = {
		{ "line n", 3, { OBMF_GPIO_INTERRUPT_NOTIFY, 0x04, 0x00 } },
		{ "line 64", 3, { OBMF_GPIO_INTERRUPT_NOTIFY, 0x40, 0x00 } },
		{ "line 4095", 3, { OBMF_GPIO_INTERRUPT_NOTIFY, 0xff, 0x0f } },
		{ "hole", 3, { OBMF_GPIO_INTERRUPT_NOTIFY, 0x02, 0x00 } },
		{ "line 0, line n",
		  5,
		  { OBMF_GPIO_INTERRUPT_NOTIFY, 0x00, 0x00, 0x04, 0x00 } },
		{ "line n, line 0",
		  5,
		  { OBMF_GPIO_INTERRUPT_NOTIFY, 0x04, 0x00, 0x00, 0x00 } },
		{ "odd length", 4, { OBMF_GPIO_INTERRUPT_NOTIFY, 0x00, 0x00 } },
		{ "no entry", 1, { OBMF_GPIO_INTERRUPT_NOTIFY } },
	};
	static const u8 dgram[] = { OBMF_GPIO_INTERRUPT_NOTIFY_DATAGRAM, 0x04,
				    0x00 };
	static const u8 other[] = { OBMF_GPIO_SET_INTERRUPT_CONFIG, 0x00,
				    0x30 };
	struct obmf_fake *f = gt_create(test, 516, l, ARRAY_SIZE(l));
	struct gpio_chip *gc = gt_bind(f);
	struct obmf_channel *ch = chan(f, CH_GPIO_ONLY);
	struct gpio_desc *in0, *in3;
	struct gt_irq *a, *b;
	long bad0;
	int i;

	KUNIT_ASSERT_NOT_NULL(test, gc);
	f->dflt.plen = 0;
	in0 = gt_desc(test, gc, 0, GPIOD_IN);
	in3 = gt_desc(test, gc, 3, GPIOD_IN);
	KUNIT_ASSERT_FALSE(test, IS_ERR(in0));
	KUNIT_ASSERT_FALSE(test, IS_ERR(in3));
	KUNIT_ASSERT_EQ(test,
			gt_irq_request(test, in0, IRQF_TRIGGER_RISING, &a), 0);
	KUNIT_ASSERT_EQ(test,
			gt_irq_request(test, in3, IRQF_TRIGGER_RISING, &b), 0);
	b->f = f;

	gt_dreq(f, OBMF_GPIO_INTERRUPT_NOTIFY, (const u16[]){ 0x0003 }, 1);
	gt_answer(f, OBMF_STATUS_SUCCESS, OBMF_GPIO_INTERRUPT_NOTIFY, "n - 1");
	KUNIT_EXPECT_EQ(test, atomic_read(&b->calls), 1);
	KUNIT_EXPECT_EQ(test, b->answers, 1);
	gt_dreq(f, OBMF_GPIO_INTERRUPT_NOTIFY, (const u16[]){ 0x0000, 0x0003 },
		2);
	KUNIT_EXPECT_EQ(test, atomic_read(&a->calls), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&b->calls), 2);
	gt_dreq(f, OBMF_GPIO_INTERRUPT_NOTIFY_DATAGRAM, (const u16[]){ 0x0000 },
		1);
	KUNIT_EXPECT_EQ(test, atomic_read(&a->calls), 2);
	KUNIT_EXPECT_EQ(test, gt_answers(f), 2);

	bad0 = if_cnt(f->core, OBMF_IF_RX_MALFORMED);
	for (i = 0; i < ARRAY_SIZE(bad); i++) {
		fake_inject(f, CH_GPIO_ONLY, 0, bad[i].req, bad[i].len);
		flush_workqueue(f->core->wq);
		KUNIT_EXPECT_EQ_MSG(test, gt_answers(f), 3 + i, "%s",
				    bad[i].what);
		gt_answer(f, OBMF_STATUS_INVALID, OBMF_GPIO_INTERRUPT_NOTIFY,
			  bad[i].what);
	}
	fake_inject(f, CH_GPIO_ONLY, 0, dgram, sizeof(dgram));
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, gt_answers(f), 2 + ARRAY_SIZE(bad));
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_RX_MALFORMED),
			bad0 + ARRAY_SIZE(bad) + 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_BAD_DREQ),
			ARRAY_SIZE(bad) + 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&a->calls), 2);
	KUNIT_EXPECT_EQ(test, atomic_read(&b->calls), 2);

	gt_dreq(f, OBMF_GPIO_INTERRUPT_NOTIFY, (const u16[]){ 0x1000 }, 1);
	gt_answer(f, OBMF_STATUS_SUCCESS, OBMF_GPIO_INTERRUPT_NOTIFY, "data 1");
	KUNIT_EXPECT_EQ(test, atomic_read(&a->calls), 3);

	gt_dreq(f, OBMF_GPIO_INTERRUPT_NOTIFY, (const u16[]){ 0x0001 }, 1);
	gt_answer(f, OBMF_STATUS_SUCCESS, OBMF_GPIO_INTERRUPT_NOTIFY, "output");
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_GPIO_IRQ_UNUSED), 1);
	kunit_release_action(test, gt_free_irq, b);
	gt_dreq(f, OBMF_GPIO_INTERRUPT_NOTIFY, (const u16[]){ 0x0003 }, 1);
	gt_answer(f, OBMF_STATUS_SUCCESS, OBMF_GPIO_INTERRUPT_NOTIFY, "freed");
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_GPIO_IRQ_UNUSED), 2);
	KUNIT_EXPECT_EQ(test, atomic_read(&b->calls), 2);

	fake_inject(f, CH_GPIO_ONLY, 0, other, sizeof(other));
	flush_workqueue(f->core->wq);
	gt_answer(f, OBMF_STATUS_INVALID, OBMF_GPIO_SET_INTERRUPT_CONFIG,
		  "other");
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_DEFAULT_ANSWERS), 1);
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_RX_MALFORMED),
			bad0 + ARRAY_SIZE(bad) + 1);
}

/*
 * OBMF-ICP over USB 1.0, 6: what comes on the notification pipe. An
 * Interrupt Notify runs the line's handler and is answered, a Datagram
 * runs it with no answer, as from bulk IN. A response is dropped: the
 * channel sees no late response, and it is no received message.
 */
static void obmf_test_gpio_notify_pipe(struct kunit *test)
{
	static const struct gt_line l[] = { { 0, "in0", 1 } };
	static const u8 notify[] = { OBMF_GPIO_INTERRUPT_NOTIFY, 0x00, 0x00 };
	static const u8 dgram[] = { OBMF_GPIO_INTERRUPT_NOTIFY_DATAGRAM, 0x00,
				    0x00 };
	static const u8 resp[] = { OBMF_GPIO_INTERRUPT_NOTIFY };
	struct obmf_fake *f = gt_create(test, 516, l, ARRAY_SIZE(l));
	struct gpio_chip *gc = gt_bind(f);
	struct obmf_channel *ch = chan(f, CH_GPIO_ONLY);
	struct gpio_desc *in0;
	struct gt_irq *a;
	u8 msg[FAKE_KEEP];
	long rx;

	KUNIT_ASSERT_NOT_NULL(test, gc);
	f->dflt.plen = 0;
	in0 = gt_desc(test, gc, 0, GPIOD_IN);
	KUNIT_ASSERT_FALSE(test, IS_ERR(in0));
	KUNIT_ASSERT_EQ(test,
			gt_irq_request(test, in0, IRQF_TRIGGER_RISING, &a), 0);

	rx = if_cnt(f->core, OBMF_IF_RX_MESSAGES);
	obmf_core_rx_notify(f->core, msg,
			    fake_msg(msg, CH_GPIO_ONLY, 0, notify,
				     sizeof(notify)));
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, atomic_read(&a->calls), 1);
	KUNIT_EXPECT_EQ(test, gt_answers(f), 1);
	gt_answer(f, OBMF_STATUS_SUCCESS, OBMF_GPIO_INTERRUPT_NOTIFY, "notify");

	obmf_core_rx_notify(f->core, msg,
			    fake_msg(msg, CH_GPIO_ONLY, 0, dgram,
				     sizeof(dgram)));
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, atomic_read(&a->calls), 2);
	KUNIT_EXPECT_EQ(test, gt_answers(f), 1);
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_RX_MESSAGES), rx + 2);

	obmf_core_rx_notify(f->core, msg,
			    fake_msg(msg, CH_GPIO_ONLY, OBMF_HDR_RQRESP, resp,
				     sizeof(resp)));
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_NOTIFY_RESPONSE), 1);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_RX_LATE), 0);
	KUNIT_EXPECT_EQ(test, if_cnt(f->core, OBMF_IF_RX_MESSAGES), rx + 2);
	KUNIT_EXPECT_EQ(test, atomic_read(&a->calls), 2);
	KUNIT_EXPECT_EQ(test, gt_answers(f), 1);
}

/*
 * OBMF-ICP 1.0.0, 5.4.1: a device with an Interrupt IN endpoint sends
 * its GPIO Interrupt Notify there. One that the USB transport reads from
 * that endpoint runs the line's handler and is answered on the channel,
 * as one from bulk IN; a Datagram runs it with no answer.
 */
static void obmf_test_gpio_int_endpoint(struct kunit *test)
{
	static const struct gt_line l[] = { { 0, "in0", 1 } };
	static const u8 notify[] = { OBMF_GPIO_INTERRUPT_NOTIFY, 0x00, 0x00 };
	static const u8 dgram[] = { OBMF_GPIO_INTERRUPT_NOTIFY_DATAGRAM, 0x00,
				    0x00 };
	struct obmf_fake *f = gt_create(test, 516, l, ARRAY_SIZE(l));
	struct gpio_chip *gc = gt_bind(f);
	struct gpio_desc *in0;
	struct gt_irq *a;
	u8 msg[FAKE_KEEP];

	KUNIT_ASSERT_NOT_NULL(test, gc);
	f->dflt.plen = 0;
	in0 = gt_desc(test, gc, 0, GPIOD_IN);
	KUNIT_ASSERT_FALSE(test, IS_ERR(in0));
	KUNIT_ASSERT_EQ(test,
			gt_irq_request(test, in0, IRQF_TRIGGER_RISING, &a), 0);

	obmf_usb_kunit_int_rx(test, f->core, msg,
			      fake_msg(msg, CH_GPIO_ONLY, 0, notify,
				       sizeof(notify)));
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, atomic_read(&a->calls), 1);
	KUNIT_EXPECT_EQ(test, gt_answers(f), 1);
	gt_answer(f, OBMF_STATUS_SUCCESS, OBMF_GPIO_INTERRUPT_NOTIFY, "notify");

	obmf_usb_kunit_int_rx(test, f->core, msg,
			      fake_msg(msg, CH_GPIO_ONLY, 0, dgram,
				       sizeof(dgram)));
	flush_workqueue(f->core->wq);
	KUNIT_EXPECT_EQ(test, atomic_read(&a->calls), 2);
	KUNIT_EXPECT_EQ(test, gt_answers(f), 1);
}

/*
 * A Get that finds the device gone fails -ENODEV, one the unplug ends
 * -ESHUTDOWN, for one line and for several; neither is an event
 */
static void obmf_test_gpio_get_gone(struct kunit *test)
{
	static const struct gt_line l[] = { { 0, "in0", 1 }, { 1, "in1", 1 } };
	static const int gone[] = { -ENODEV, -ESHUTDOWN };
	struct obmf_fake *f = gt_create(test, 516, l, ARRAY_SIZE(l));
	struct gpio_chip *gc = gt_bind(f);
	unsigned long mask = BIT(0) | BIT(1), bits = 0;
	struct fake_step s = {};
	struct gpio_desc *in0;
	struct er_ctx *x;
	int i;

	KUNIT_ASSERT_NOT_NULL(test, gc);
	test->priv = kunit_kzalloc(test, sizeof(*x), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, test->priv);
	x = er_start(test);
	in0 = gt_desc(test, gc, 0, GPIOD_IN);
	KUNIT_ASSERT_FALSE(test, IS_ERR(in0));
	for (i = 0; i < ARRAY_SIZE(gone); i++) {
		s.send_ret = gone[i];
		fake_push(f, &s);
		KUNIT_EXPECT_EQ_MSG(test, gpiod_get_value_cansleep(in0),
				    gone[i], "errno %d", gone[i]);
		fake_push(f, &s);
		KUNIT_EXPECT_EQ_MSG(test, gc->get_multiple(gc, &mask, &bits),
				    gone[i], "errno %d", gone[i]);
	}
	KUNIT_EXPECT_EQ(test, x->n, 0);
}

/*
 * A Set Interrupt Config the device refuses, here busy, is an event with
 * the line and the errno; the request still succeeds, but the line is not
 * armed and its edge is counted unused. The next sync sends it again. One
 * that finds the device gone (-ENODEV), or that the unplug ends
 * (-ESHUTDOWN), is no event and keeps the trigger the device has. A
 * disable the device refuses as the interrupt is freed
 * is an event once and not sent again; the line's edges are counted
 * unused, and the next request sends its trigger.
 */
static void obmf_test_gpio_irq_failed(struct kunit *test)
{
	static const struct gt_line l[] = { { 0, "in0", 1 } };
	static const u8 off[] = { OBMF_GPIO_SET_INTERRUPT_CONFIG, 0x00, 0x00 };
	static const u8 rising[] = { OBMF_GPIO_SET_INTERRUPT_CONFIG, 0x00,
				     OBMF_GPIO_IRQ_RISING << 4 };
	struct obmf_fake *f = gt_create(test, 516, l, ARRAY_SIZE(l));
	struct gpio_chip *gc = gt_bind(f);
	struct fake_step gone = { .send_ret = -ENODEV };
	struct fake_step ended = { .send_ret = -ESHUTDOWN };
	struct gpio_desc *in0;
	struct er_ctx *x;
	struct gt_irq *a;
	const u8 *p;
	size_t len;
	int sends;

	KUNIT_ASSERT_NOT_NULL(test, gc);
	f->dflt.plen = 0;
	test->priv = kunit_kzalloc(test, sizeof(*x), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, test->priv);
	x = er_start(test);
	in0 = gt_desc(test, gc, 0, GPIOD_IN);
	KUNIT_ASSERT_FALSE(test, IS_ERR(in0));

	gt_reply(f, OBMF_STATUS_BUSY, NULL, 0);
	KUNIT_ASSERT_EQ(test,
			gt_irq_request(test, in0, IRQF_TRIGGER_RISING, &a), 0);
	KUNIT_ASSERT_EQ(test, x->n, 1);
	KUNIT_EXPECT_EQ(test, x->rec[0].ev, OBMF_EV_GPIO_IRQ);
	KUNIT_EXPECT_EQ(test, x->rec[0].ch, CH_GPIO_ONLY);
	KUNIT_EXPECT_EQ(test, x->rec[0].a, 0);
	KUNIT_EXPECT_EQ(test, x->rec[0].b, -EBUSY);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_GPIO_IRQ), 1);
	gt_dreq(f, OBMF_GPIO_INTERRUPT_NOTIFY, (const u16[]){ 0x0000 }, 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&a->calls), 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_GPIO_IRQ_UNUSED), 1);

	KUNIT_EXPECT_EQ(test, irq_set_irq_type(a->irq, IRQ_TYPE_EDGE_RISING),
			0);
	KUNIT_EXPECT_EQ(test, gt_sends(f), 2);
	gt_dreq(f, OBMF_GPIO_INTERRUPT_NOTIFY, (const u16[]){ 0x0000 }, 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&a->calls), 1);

	fake_push(f, &gone);
	KUNIT_EXPECT_EQ(test, irq_set_irq_type(a->irq, IRQ_TYPE_EDGE_BOTH), 0);
	KUNIT_EXPECT_EQ(test, x->n, 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_GPIO_IRQ), 1);
	gt_dreq(f, OBMF_GPIO_INTERRUPT_NOTIFY, (const u16[]){ 0x0000 }, 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&a->calls), 2);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_GPIO_IRQ_UNUSED), 1);
	sends = gt_sends(f);
	fake_push(f, &ended);
	KUNIT_EXPECT_EQ(test, irq_set_irq_type(a->irq, IRQ_TYPE_EDGE_FALLING),
			0);
	KUNIT_EXPECT_EQ(test, gt_sends(f), sends + 1);
	KUNIT_EXPECT_EQ(test, x->n, 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_GPIO_IRQ), 1);

	/* A refused disable is not sent again at free_irq()'s second sync */
	sends = gt_sends(f);
	gt_reply(f, OBMF_STATUS_BUSY, NULL, 0);
	kunit_release_action(test, gt_free_irq, a);
	KUNIT_EXPECT_EQ(test, gt_sends(f), sends + 1);
	p = gt_sent(f, sends, &len);
	KUNIT_EXPECT_EQ(test, len, sizeof(off));
	KUNIT_EXPECT_MEMEQ(test, p, off, sizeof(off));
	KUNIT_ASSERT_EQ(test, x->n, 2);
	KUNIT_EXPECT_EQ(test, x->rec[1].ev, OBMF_EV_GPIO_IRQ);
	KUNIT_EXPECT_EQ(test, x->rec[1].b, -EBUSY);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_GPIO_IRQ), 2);
	gt_dreq(f, OBMF_GPIO_INTERRUPT_NOTIFY, (const u16[]){ 0x0000 }, 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_GPIO_IRQ_UNUSED), 2);

	/* The next request sends its trigger, whatever the device took */
	KUNIT_ASSERT_EQ(test,
			gt_irq_request(test, in0, IRQF_TRIGGER_RISING, &a), 0);
	KUNIT_EXPECT_EQ(test, gt_sends(f), sends + 2);
	p = gt_sent(f, sends + 1, &len);
	KUNIT_EXPECT_EQ(test, len, sizeof(rising));
	KUNIT_EXPECT_MEMEQ(test, p, rising, sizeof(rising));
	gt_dreq(f, OBMF_GPIO_INTERRUPT_NOTIFY, (const u16[]){ 0x0000 }, 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&a->calls), 1);
	KUNIT_EXPECT_EQ(test, x->n, 2);
}

/* The errno of the last Set Interrupt Config event recorded, 0 if none */
static long gt_irq_err(struct er_ctx *x)
{
	unsigned int i = min(x->n, ER_RECS);

	while (i--)
		if (x->rec[i].ev == OBMF_EV_GPIO_IRQ)
			return x->rec[i].b;
	return 0;
}

/*
 * A Set Interrupt Config with no usable answer, malformed or late, may
 * have been taken: an event with the errno, the line armed, and the next
 * sync sends the line's trigger whatever it is. So the same rising is
 * sent again after a malformed answer, the change back to rising is sent
 * after a falling whose answer came late, and so is the same falling
 * after another late one.
 */
static void obmf_test_gpio_irq_lost(struct kunit *test)
{
	static const struct gt_line l[] = { { 0, "in0", 1 } };
	static const u8 rising[] = { OBMF_GPIO_SET_INTERRUPT_CONFIG, 0x00,
				     OBMF_GPIO_IRQ_RISING << 4 };
	static const u8 falling[] = { OBMF_GPIO_SET_INTERRUPT_CONFIG, 0x00,
				      OBMF_GPIO_IRQ_FALLING << 4 };
	struct obmf_fake *f = gt_create(test, 516, l, ARRAY_SIZE(l));
	struct gpio_chip *gc = gt_bind(f);
	struct fake_step bad = { .how = FAKE_INLINE, .channel = -1 };
	struct fake_step late = {
		.how = FAKE_TIMER,
		.delay_ms = OBMF_DEFAULT_TIMEOUT_MS + 200,
		.channel = -1,
		.echo = true,
	};
	struct gpio_desc *in0;
	struct er_ctx *x;
	struct gt_irq *a;
	const u8 *p;
	size_t len;

	KUNIT_ASSERT_NOT_NULL(test, gc);
	f->dflt.plen = 0;
	test->priv = kunit_kzalloc(test, sizeof(*x), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, test->priv);
	x = er_start(test);
	in0 = gt_desc(test, gc, 0, GPIOD_IN);
	KUNIT_ASSERT_FALSE(test, IS_ERR(in0));

	/* Success with no echo: malformed */
	fake_push(f, &bad);
	KUNIT_ASSERT_EQ(test,
			gt_irq_request(test, in0, IRQF_TRIGGER_RISING, &a), 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_GPIO_IRQ), 1);
	KUNIT_EXPECT_EQ(test, gt_irq_err(x), -EPROTO);
	gt_dreq(f, OBMF_GPIO_INTERRUPT_NOTIFY, (const u16[]){ 0x0000 }, 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&a->calls), 1);
	KUNIT_EXPECT_EQ(test, irq_set_irq_type(a->irq, IRQ_TYPE_EDGE_RISING),
			0);
	KUNIT_ASSERT_EQ(test, gt_sends(f), 2);
	p = gt_sent(f, 1, &len);
	KUNIT_EXPECT_EQ(test, len, sizeof(rising));
	KUNIT_EXPECT_MEMEQ(test, p, rising, sizeof(rising));

	/* The device takes falling; its answer comes after the wait */
	fake_push(f, &late);
	KUNIT_EXPECT_EQ(test, irq_set_irq_type(a->irq, IRQ_TYPE_EDGE_FALLING),
			0);
	KUNIT_EXPECT_EQ(test, gt_sends(f), 3);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_GPIO_IRQ), 2);
	KUNIT_EXPECT_EQ(test, gt_irq_err(x), -ETIMEDOUT);
	gt_dreq(f, OBMF_GPIO_INTERRUPT_NOTIFY, (const u16[]){ 0x0000 }, 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&a->calls), 2);
	KUNIT_EXPECT_EQ(test, irq_set_irq_type(a->irq, IRQ_TYPE_EDGE_RISING),
			0);
	KUNIT_ASSERT_EQ(test, gt_sends(f), 4);
	p = gt_sent(f, 2, &len);
	KUNIT_EXPECT_EQ(test, len, sizeof(falling));
	KUNIT_EXPECT_MEMEQ(test, p, falling, sizeof(falling));
	p = gt_sent(f, 3, &len);
	KUNIT_EXPECT_EQ(test, len, sizeof(rising));
	KUNIT_EXPECT_MEMEQ(test, p, rising, sizeof(rising));
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, CH_GPIO_ONLY), OBMF_CH_RX_LATE),
			1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_GPIO_IRQ), 2);

	/* Falling answered late again, then the same falling */
	fake_push(f, &late);
	KUNIT_EXPECT_EQ(test, irq_set_irq_type(a->irq, IRQ_TYPE_EDGE_FALLING),
			0);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_GPIO_IRQ), 3);
	KUNIT_EXPECT_EQ(test, irq_set_irq_type(a->irq, IRQ_TYPE_EDGE_FALLING),
			0);
	KUNIT_ASSERT_EQ(test, gt_sends(f), 6);
	p = gt_sent(f, 5, &len);
	KUNIT_EXPECT_EQ(test, len, sizeof(falling));
	KUNIT_EXPECT_MEMEQ(test, p, falling, sizeof(falling));
	KUNIT_EXPECT_EQ(test, ch_cnt(chan(f, CH_GPIO_ONLY), OBMF_CH_RX_LATE),
			2);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_GPIO_IRQ), 3);
}

/*
 * Unbind with an interrupt requested: the device requests stop first, the
 * chip frees the interrupt as it goes, and the consumer's free_irq()
 * afterwards finds nothing left
 */
static void obmf_test_gpio_irq_unbind(struct kunit *test)
{
	static const struct gt_line l[] = { { 0, "in0", 1 } };
	struct obmf_fake *f = gt_create(test, 516, l, ARRAY_SIZE(l));
	struct gpio_chip *gc = gt_bind(f);
	struct gpio_desc *in0;
	struct gt_irq *a;

	KUNIT_ASSERT_NOT_NULL(test, gc);
	f->dflt.plen = 0;
	in0 = gt_desc(test, gc, 0, GPIOD_IN);
	KUNIT_ASSERT_FALSE(test, IS_ERR(in0));
	KUNIT_ASSERT_EQ(test,
			gt_irq_request(test, in0, IRQF_TRIGGER_RISING, &a), 0);
	gt_dreq(f, OBMF_GPIO_INTERRUPT_NOTIFY, (const u16[]){ 0x0000 }, 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&a->calls), 1);

	fake_unbind(f);
	KUNIT_EXPECT_NULL(test, irq_get_irq_data(a->irq));
	kunit_release_action(test, gt_free_irq, a);
	kunit_release_action(test, gt_free_desc, in0);
	KUNIT_EXPECT_EQ(test, atomic_read(&a->calls), 1);
}

/*
 * A USB reset or a reset-resume unbinds the interface and binds it again,
 * here with the device gone for the disable sent as the chip goes. The
 * new chip has nothing armed: an edge is counted unused until the
 * consumer requests the line again, which sends Set Interrupt Config with
 * the trigger again; a Notify then runs the new handler only.
 */
static void obmf_test_gpio_irq_rebind(struct kunit *test)
{
	static const struct gt_line l[] = { { 0, "in0", 1 } };
	static const u8 rising[] = { OBMF_GPIO_SET_INTERRUPT_CONFIG, 0x00,
				     0x30 };
	struct obmf_fake *f = gt_create(test, 516, l, ARRAY_SIZE(l));
	struct gpio_chip *gc = gt_bind(f);
	struct gpio_desc *in0;
	struct gt_irq *a, *b;
	const u8 *p;
	size_t len;
	int sends;

	KUNIT_ASSERT_NOT_NULL(test, gc);
	f->dflt.plen = 0;
	in0 = gt_desc(test, gc, 0, GPIOD_IN);
	KUNIT_ASSERT_FALSE(test, IS_ERR(in0));
	KUNIT_ASSERT_EQ(test,
			gt_irq_request(test, in0, IRQF_TRIGGER_RISING, &a), 0);
	KUNIT_ASSERT_EQ(test, gt_sends(f), 1);
	gt_dreq(f, OBMF_GPIO_INTERRUPT_NOTIFY, (const u16[]){ 0x0000 }, 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&a->calls), 1);

	f->dflt.send_ret = -ENODEV;
	fake_unbind(f);
	f->dflt.send_ret = 0;
	kunit_release_action(test, gt_free_irq, a);
	kunit_release_action(test, gt_free_desc, in0);

	gc = gt_bind(f);
	KUNIT_ASSERT_NOT_NULL(test, gc);
	sends = gt_sends(f);
	gt_dreq(f, OBMF_GPIO_INTERRUPT_NOTIFY, (const u16[]){ 0x0000 }, 1);
	gt_answer(f, OBMF_STATUS_SUCCESS, OBMF_GPIO_INTERRUPT_NOTIFY,
		  "not armed");
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_GPIO_IRQ_UNUSED), 1);

	in0 = gt_desc(test, gc, 0, GPIOD_IN);
	KUNIT_ASSERT_FALSE(test, IS_ERR(in0));
	KUNIT_ASSERT_EQ(test,
			gt_irq_request(test, in0, IRQF_TRIGGER_RISING, &b), 0);
	KUNIT_ASSERT_EQ(test, gt_sends(f), sends + 1);
	p = gt_sent(f, sends, &len);
	KUNIT_ASSERT_EQ(test, len, sizeof(rising));
	KUNIT_EXPECT_MEMEQ(test, p, rising, sizeof(rising));
	gt_dreq(f, OBMF_GPIO_INTERRUPT_NOTIFY, (const u16[]){ 0x0000 }, 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&b->calls), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&a->calls), 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_GPIO_IRQ_UNUSED), 1);
}

/* A consumer's Get on another thread, with its time and when it ended */
struct gt_ub {
	struct work_struct work;
	struct gpio_desc *desc;
	int ret;
	s64 ms;
	ktime_t end;
	struct completion done;
};

static void gt_ub_work(struct work_struct *w)
{
	struct gt_ub *g = container_of(w, struct gt_ub, work);
	ktime_t t = ktime_get();

	g->ret = gpiod_get_value_cansleep(g->desc);
	g->end = ktime_get();
	g->ms = ktime_ms_delta(g->end, t);
	complete(&g->done);
}

static void gt_ub_flush(void *data)
{
	struct gt_ub *g = data;

	flush_work(&g->work);
}

static struct gt_ub *gt_ub_start(struct obmf_fake *f, struct gpio_desc *d)
{
	struct kunit *test = f->test;
	struct gt_ub *g;

	g = kunit_kzalloc(test, sizeof(*g), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, g);
	g->desc = d;
	init_completion(&g->done);
	INIT_WORK(&g->work, gt_ub_work);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, gt_ub_flush, g),
			0);
	queue_work(f->callwq, &g->work);
	return g;
}

/*
 * The requests on channel 1 from the @from-th on, sent while the device
 * is silent: the first only. The Set Interrupt Config disable as the chip
 * goes, the channel held for the first one's late reply, fails -EBUSY
 * within its own wait, not sent, once, not again at the second bus sync
 * of free_irq(); @end comes within the first one's wait and that wait.
 * Returns their number.
 */
static int gt_silent_bounds(struct obmf_fake *f, int from, ktime_t end)
{
	struct kunit *test = f->test;
	int i = -1, k = 0, n = 0;
	ktime_t first = 0;

	while ((i = fake_find(f, i + 1, FAKE_SEND, CH_GPIO_ONLY, 0)) >= 0) {
		if (k++ < from)
			continue;
		if (!n++)
			first = f->log[i].t;
	}
	KUNIT_EXPECT_EQ(test, n, 1);
	if (n)
		KUNIT_EXPECT_LT(test, ktime_ms_delta(end, first), UB_REQ_MS);
	return n;
}

/*
 * The driver unbound while the device has stopped answering, a
 * consumer's Get in flight and an interrupt requested: the Get times out
 * on its own wait. The Set Interrupt Config that disables the line as the
 * chip goes, the channel held for the Get's late reply, fails -EBUSY
 * within its own wait, not sent, and is reported, once. The unbind
 * returns after those bounded waits, the core stays live, the held line
 * then reads -ENODEV with nothing sent, and, once the late reply came,
 * the next binding is answered.
 */
static void obmf_test_gpio_unbind_silent(struct kunit *test)
{
	static const struct gt_line l[] = {
		{ 0, "in0", 1 },
		{ 1, "in1", 1 },
	};
	struct obmf_fake *f = gt_create(test, 516, l, ARRAY_SIZE(l));
	struct gpio_chip *gc = gt_bind(f);
	struct obmf_channel *ch = chan(f, CH_GPIO_ONLY);
	struct gpio_desc *in0, *in1;
	unsigned int all;
	struct device *dev;
	struct gt_irq *a;
	struct gt_ub *g;
	ktime_t t, end;
	int sends, n;
	long ev;

	KUNIT_ASSERT_NOT_NULL(test, gc);
	dev = &ch->fdev->adev.dev;
	f->dflt.plen = 0;
	in0 = gt_desc(test, gc, 0, GPIOD_IN);
	in1 = gt_desc(test, gc, 1, GPIOD_IN);
	KUNIT_ASSERT_FALSE(test, IS_ERR(in0));
	KUNIT_ASSERT_FALSE(test, IS_ERR(in1));
	KUNIT_ASSERT_EQ(test,
			gt_irq_request(test, in0, IRQF_TRIGGER_RISING, &a), 0);
	ev = ev_cnt(f->core, OBMF_EV_GPIO_IRQ);

	WRITE_ONCE(f->silent_ch, CH_GPIO_ONLY);
	sends = gt_sends(f);
	all = READ_ONCE(f->sends);
	g = gt_ub_start(f, in1);
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, all + 1));
	t = ktime_get();
	device_release_driver(dev);
	end = ktime_get();
	KUNIT_ASSERT_TRUE(test, test_wait(&g->done));
	KUNIT_EXPECT_NULL(test, dev->driver);
	KUNIT_EXPECT_EQ(test, g->ret, -ETIMEDOUT);
	KUNIT_EXPECT_LT(test, g->ms, UB_REQ_MS);
	n = gt_silent_bounds(f, sends, end);
	KUNIT_EXPECT_LT(test, ktime_ms_delta(end, g->end),
			OBMF_DEFAULT_TIMEOUT_MS + 300);
	KUNIT_EXPECT_LT(test, ktime_ms_delta(end, t), UB_REQ_MS);
	KUNIT_EXPECT_EQ(test, ch_cnt(ch, OBMF_CH_HELD_REFUSED), 1);
	KUNIT_EXPECT_EQ(test, ev_cnt(f->core, OBMF_EV_GPIO_IRQ), ev + 1);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);

	/* Nothing goes out after the unbind */
	KUNIT_EXPECT_EQ(test, gpiod_get_value_cansleep(in1), -ENODEV);
	msleep(100);
	KUNIT_EXPECT_EQ(test, gt_sends(f), sends + n);
	KUNIT_EXPECT_NULL(test, irq_get_irq_data(a->irq));
	kunit_release_action(test, gt_free_irq, a);
	kunit_release_action(test, gt_free_desc, in0);
	kunit_release_action(test, gt_free_desc, in1);

	WRITE_ONCE(f->silent_ch, 0);
	fake_inject(f, CH_GPIO_ONLY, OBMF_HDR_RQRESP, (u8[]){ 0x00 }, 1);
	KUNIT_EXPECT_FALSE(test, ch->slot.held);
	KUNIT_ASSERT_EQ(test, device_attach(dev), 1);
	KUNIT_EXPECT_EQ(test, obmf_fdev_errno(ch->fdev), 0);
}

/* A consumer's handler that reads @desc, with its time and when it ended */
struct gt_hread {
	struct gpio_desc *desc;
	atomic_t calls;
	int irq;
	int ret;
	s64 ms;
	ktime_t end;
};

static irqreturn_t gt_hread_thread(int irq, void *data)
{
	struct gt_hread *h = data;
	ktime_t t = ktime_get();

	h->ret = gpiod_get_value_cansleep(h->desc);
	h->end = ktime_get();
	h->ms = ktime_ms_delta(h->end, t);
	atomic_inc(&h->calls);
	return IRQ_HANDLED;
}

static void gt_hread_free(void *data)
{
	struct gt_hread *h = data;

	free_irq(h->irq, h);
}

/*
 * The driver unbound while a consumer's interrupt handler reads a line
 * from a device that has stopped answering: the handler runs inside the
 * device request, so the unbind's first step waits for it. The Notify is
 * answered, the handler's Get times out on its own wait, and the disable
 * as the chip goes, once, fails -EBUSY within its own wait, the channel
 * held for the Get's late reply, so the unbind returns after those
 * bounded waits; the core stays live and nothing is sent after.
 */
static void obmf_test_gpio_unbind_silent_handler(struct kunit *test)
{
	static const struct gt_line l[] = {
		{ 0, "in0", 1 },
		{ 1, "in1", 1 },
	};
	static const u8 notify[] = { OBMF_GPIO_INTERRUPT_NOTIFY, 0x00, 0x00 };
	struct obmf_fake *f = gt_create(test, 516, l, ARRAY_SIZE(l));
	struct gpio_chip *gc = gt_bind(f);
	struct obmf_channel *ch = chan(f, CH_GPIO_ONLY);
	struct gpio_desc *in0, *in1;
	int sends, answers, ret, n;
	struct gt_hread *h;
	struct device *dev;
	unsigned int all;
	ktime_t t, end;

	KUNIT_ASSERT_NOT_NULL(test, gc);
	dev = &ch->fdev->adev.dev;
	f->dflt.plen = 0;
	in0 = gt_desc(test, gc, 0, GPIOD_IN);
	in1 = gt_desc(test, gc, 1, GPIOD_IN);
	KUNIT_ASSERT_FALSE(test, IS_ERR(in0));
	KUNIT_ASSERT_FALSE(test, IS_ERR(in1));
	h = kunit_kzalloc(test, sizeof(*h), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, h);
	h->desc = in1;
	h->irq = gpiod_to_irq(in0);
	KUNIT_ASSERT_GT(test, h->irq, 0);
	ret = request_threaded_irq(h->irq, NULL, gt_hread_thread,
				   IRQF_ONESHOT | IRQF_TRIGGER_RISING, "kunit",
				   h);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, gt_hread_free, h),
			0);

	WRITE_ONCE(f->silent_ch, CH_GPIO_ONLY);
	sends = gt_sends(f);
	answers = gt_answers(f);
	all = READ_ONCE(f->sends);
	fake_inject(f, CH_GPIO_ONLY, 0, notify, sizeof(notify));
	/* The answer, then the handler's Get */
	KUNIT_ASSERT_TRUE(test, fake_wait_sends(f, all + 2));
	t = ktime_get();
	device_release_driver(dev);
	end = ktime_get();
	KUNIT_EXPECT_NULL(test, dev->driver);
	KUNIT_EXPECT_EQ(test, gt_answers(f), answers + 1);
	KUNIT_ASSERT_EQ(test, atomic_read(&h->calls), 1);
	KUNIT_EXPECT_EQ(test, h->ret, -ETIMEDOUT);
	KUNIT_EXPECT_LT(test, h->ms, UB_REQ_MS);
	KUNIT_EXPECT_LE(test, ktime_compare(h->end, end), 0);
	n = gt_silent_bounds(f, sends, end);
	KUNIT_EXPECT_LT(test, ktime_ms_delta(end, h->end),
			OBMF_DEFAULT_TIMEOUT_MS + 300);
	KUNIT_EXPECT_LT(test, ktime_ms_delta(end, t), UB_REQ_MS);
	KUNIT_EXPECT_EQ(test, obmf_core_state(f->core), OBMF_LIVE);

	flush_workqueue(f->core->wq);
	msleep(100);
	KUNIT_EXPECT_EQ(test, gt_sends(f), sends + n);
	KUNIT_EXPECT_EQ(test, atomic_read(&h->calls), 1);
	kunit_release_action(test, gt_hread_free, h);
	kunit_release_action(test, gt_free_desc, in0);
	kunit_release_action(test, gt_free_desc, in1);
}

static struct kunit_case obmf_gpio_cases[] = {
	KUNIT_CASE(obmf_test_gpio_lines),
	KUNIT_CASE(obmf_test_gpio_get_set),
	KUNIT_CASE(obmf_test_gpio_refused),
	KUNIT_CASE(obmf_test_gpio_timeout_status),
	KUNIT_CASE(obmf_test_gpio_timeout_report),
	KUNIT_CASE(obmf_test_gpio_set_report),
	KUNIT_CASE(obmf_test_gpio_get_gone),
	KUNIT_CASE(obmf_test_gpio_failed_get),
	KUNIT_CASE(obmf_test_gpio_bad_reply),
	KUNIT_CASE(obmf_test_gpio_direction),
	KUNIT_CASE(obmf_test_gpio_multiple),
	KUNIT_CASE(obmf_test_gpio_config),
	KUNIT_CASE(obmf_test_gpio_issue2),
	KUNIT_CASE(obmf_test_gpio_unbind),
	KUNIT_CASE(obmf_test_gpio_label),
	KUNIT_CASE(obmf_test_gpio_irq_request),
	KUNIT_CASE(obmf_test_gpio_irq_notify),
	KUNIT_CASE(obmf_test_gpio_notify_pipe),
	KUNIT_CASE(obmf_test_gpio_int_endpoint),
	KUNIT_CASE(obmf_test_gpio_irq_failed),
	KUNIT_CASE_SLOW(obmf_test_gpio_irq_lost),
	KUNIT_CASE(obmf_test_gpio_irq_unbind),
	KUNIT_CASE(obmf_test_gpio_irq_rebind),
	KUNIT_CASE_SLOW(obmf_test_gpio_unbind_silent),
	KUNIT_CASE_SLOW(obmf_test_gpio_unbind_silent_handler),
	{}
};

static struct kunit_suite obmf_gpio_suite = {
	.name = "obmf-gpio",
	.suite_init = obmf_test_fn_suite_init,
	.suite_exit = obmf_test_fn_suite_exit,
	.test_cases = obmf_gpio_cases,
};

kunit_test_suite(obmf_gpio_suite);

#endif /* IS_BUILTIN(CONFIG_GPIO_OBMF) */

#if IS_BUILTIN(CONFIG_USB_OBMF_MMIO)

#include <linux/fs.h>
#include <linux/kthread.h>
#include <linux/sched/signal.h>

/* The fake window's memory; an address beyond it wraps */
#define MW_MEM SZ_8K
#define MW_LOG 64
/* The chunk of the default window, both ways */
#define MW_C 64

/* mw_fake.fail_status: no answer, or a transport failure */
#define MW_NO_ANSWER 0x100
#define MW_FATAL 0x101

/*
 * The core's wait for an answer the fake holds (mw_fake.hold_at): longer
 * than all a case waits between the hold and mw_release() (at most two
 * waits of FAKE_WAIT_MS and mw_call_wait_asleep()'s 200 ms), so that
 * the held call never times out first; a wait that runs out fails the
 * case at its own assertion
 */
#define MW_HOLD_MS (4 * FAKE_WAIT_MS)

/* mw_fake.bad: one byte short, or a head that does not echo */
#define MW_SHORT 1
#define MW_ECHO 2

/* One transaction the fake's window took; @lng for a Long one */
struct mw_rec {
	bool write;
	bool lng;
	u64 addr;
	u16 len;
};

/*
 * The window of the fake's MMIO channel 1, as a device answers it: the
 * address is absolute, memory index address - base. Transaction
 * @fail_at (from 1) gets @fail_status, no answer or a transport failure
 * instead; @delay_ms delays each answer from a work item. The answer of
 * transaction @hold_at is kept in @held until mw_release().
 */
struct mw_fake {
	struct obmf_fake *f;
	u32 base;
	u8 mem[MW_MEM];
	bool no_head;
	int bad;
	unsigned int fail_at;
	int fail_status;
	unsigned int delay_ms;
	unsigned int hold_at;
	spinlock_t lock; /* log, n, held_len */
	wait_queue_head_t wq;
	struct mw_rec log[MW_LOG];
	unsigned int n;
	u8 held[FAKE_MSG];
	size_t held_len;
	/* the sends when an unbind told the call to stop */
	unsigned int gone_sends;
	bool gone_seen;
};

static u8 mw_byte(u32 i)
{
	return (u8)(i * 7 + 3);
}

static int mw_send(struct obmf_fake *f, const u8 *msg, size_t len)
{
	struct mw_fake *w = f->ch_priv;
	const u8 *p = msg + OBMF_HDR_LEN;
	bool lng = p[0] >= OBMF_MMIO_LONG_READ;
	bool write = p[0] == OBMF_MMIO_SHORT_WRITE ||
		     p[0] == OBMF_MMIO_LONG_WRITE;
	/* the read length or the data, after the address */
	size_t at = lng ? 10 : 6;
	u64 addr = lng ? get_unaligned_le64(p + 2) : get_unaligned_le32(p + 2);
	size_t n, plen = 0, i;
	u8 out[FAKE_MSG];
	int status = 0;
	unsigned int k;

	KUNIT_EXPECT_LE(f->test, p[0], OBMF_MMIO_LONG_WRITE);
	KUNIT_EXPECT_EQ(f->test, p[1], 0);
	if (!write)
		KUNIT_EXPECT_EQ(f->test, len - OBMF_HDR_LEN, at + 2);
	n = write ? len - OBMF_HDR_LEN - at : get_unaligned_le16(p + at);
	scoped_guard(spinlock_irqsave, &w->lock) {
		k = ++w->n;
		if (k <= MW_LOG)
			w->log[k - 1] = (struct mw_rec){ write, lng, addr, n };
	}
	wake_up(&w->wq);
	if (k == w->fail_at) {
		if (w->fail_status == MW_NO_ANSWER)
			return 0;
		if (w->fail_status == MW_FATAL) {
			obmf_core_fatal(f->core, -EIO);
			return 0;
		}
		status = w->fail_status;
	}
	if (!status && write)
		for (i = 0; i < n; i++)
			w->mem[(addr - w->base + i) % MW_MEM] = p[at + i];
	out[0] = msg[0];
	out[1] = OBMF_HDR_RQRESP | status;
	if (!w->no_head || status) {
		out[OBMF_HDR_LEN] = p[0] ^ (w->bad == MW_ECHO);
		out[OBMF_HDR_LEN + 1] = 0;
		plen = 2;
	}
	if (!status && !write) {
		if (WARN_ON(OBMF_HDR_LEN + plen + n > sizeof(out)))
			return -EINVAL;
		for (i = 0; i < n; i++)
			out[OBMF_HDR_LEN + plen + i] =
				w->mem[(addr - w->base + i) % MW_MEM];
		plen += n;
		if (w->bad == MW_SHORT)
			plen--;
	}
	put_unaligned_le16(plen, out + 2);
	if (k == w->hold_at) {
		scoped_guard(spinlock_irqsave, &w->lock) {
			memcpy(w->held, out, OBMF_HDR_LEN + plen);
			w->held_len = OBMF_HDR_LEN + plen;
		}
		wake_up(&w->wq);
		return 0;
	}
	fake_deliver(f, w->delay_ms ? FAKE_WORK : FAKE_INLINE, w->delay_ms, out,
		     OBMF_HDR_LEN + plen);
	return 0;
}

/* The fake's transactions so far */
static unsigned int mw_sends(struct mw_fake *w)
{
	guard(spinlock_irqsave)(&w->lock);
	return w->n;
}

static struct mw_rec mw_at(struct mw_fake *w, unsigned int k)
{
	guard(spinlock_irqsave)(&w->lock);
	return k < min_t(unsigned int, w->n, MW_LOG) ? w->log[k] :
						       (struct mw_rec){};
}

/* Waits until the fake took @n transactions */
static bool mw_wait_sends(struct mw_fake *w, unsigned int n)
{
	return wait_event_timeout(w->wq, mw_sends(w) >= n,
				  msecs_to_jiffies(FAKE_WAIT_MS));
}

static size_t mw_held(struct mw_fake *w)
{
	guard(spinlock_irqsave)(&w->lock);
	return w->held_len;
}

/* Waits until the fake holds the answer of transaction @hold_at */
static bool mw_wait_held(struct mw_fake *w)
{
	return wait_event_timeout(w->wq, mw_held(w),
				  msecs_to_jiffies(FAKE_WAIT_MS));
}

/* Sends the held answer */
static void mw_release(struct mw_fake *w)
{
	fake_deliver(w->f, FAKE_WORK, 0, w->held, mw_held(w));
}

/*
 * What channel 1 declares: Table 75 (@cfg_len bytes of it), the payload
 * limits (@resp: MAX_RESPONSE_PAYLOAD_SIZE when not 0, else @req too),
 * the role, and MMIO_STATUS as @spec flips it from MMIO_WINDOW_READY
 */
struct mw_cfg {
	u32 base;
	u32 size;
	u16 max_read;
	u16 max_write;
	u16 req;
	u16 resp;
	u32 cfg_len;
	u8 role;
	u8 spec;
};

static const struct mw_cfg mw_dflt = {
	.base = 0x1000,
	.size = 0x1000,
	.max_read = MW_C,
	.max_write = MW_C,
	.req = 512,
	.cfg_len = sizeof(struct obmf_mmio_cfg),
};

/* A fake with an MMIO channel 1 as @c declares it, not bound yet */
static struct mw_fake *mw_new(struct kunit *test, const struct mw_cfg *c)
{
	struct test_chan ch = {
		.type = OBMF_TYPE_MMIO,
		.role = c->role,
		.name = "win",
		.limit = c->req + FAKE_LIMIT_HDR,
		.resp_limit = c->resp ? c->resp + FAKE_LIMIT_HDR : 0,
		.config_len = c->cfg_len,
	};
	struct obmf_mmio_cfg cfg = {
		.max_mmio_read_size = cpu_to_le16(c->max_read),
		.max_mmio_write_size = cpu_to_le16(c->max_write),
		.mmio_window_base_address = cpu_to_le32(c->base),
		.mmio_window_size = cpu_to_le32(c->size),
	};
	struct mw_fake *w = kunit_kzalloc(test, sizeof(*w), GFP_KERNEL);
	u32 i;
	u8 *h;

	KUNIT_ASSERT_NOT_NULL(test, w);
	w->f = fake_create(test, FAKE_MAX_MSG, 0);
	w->base = c->base;
	spin_lock_init(&w->lock);
	init_waitqueue_head(&w->wq);
	for (i = 0; i < MW_MEM; i++)
		w->mem[i] = mw_byte(i);
	fake_layout(w->f, &ch, 1);
	h = w->f->mem + fake_ch_off(w->f, 1);
	memcpy(h + FAKE_CH_HDR_LEN, &cfg,
	       min_t(size_t, c->cfg_len, sizeof(cfg)));
	h[FAKE_CH_SPEC_STATUS] = OBMF_MMIO_WINDOW_READY ^ c->spec;
	w->f->ch_priv = w;
	w->f->ch_hook = mw_send;
	return w;
}

static struct obmf_fdev *mw_fdev(struct mw_fake *w)
{
	return chan(w->f, 1)->fdev;
}

static bool mw_bound(struct mw_fake *w)
{
	return mw_fdev(w) && mw_fdev(w)->adev.dev.driver;
}

/* Discovery done; whether the driver bound is the case's to check */
static void mw_bind(struct kunit *test, struct mw_fake *w)
{
	KUNIT_ASSERT_EQ(test, fake_bind(w->f), 0);
	KUNIT_ASSERT_NOT_NULL(test, mw_fdev(w));
}

/* A fake as @c declares, the driver bound */
static struct mw_fake *mw_create(struct kunit *test, const struct mw_cfg *c)
{
	struct mw_fake *w = mw_new(test, c);

	mw_bind(test, w);
	KUNIT_ASSERT_TRUE(test, mw_bound(w));
	return w;
}

static void mw_close_action(void *data)
{
	obmf_mmio_kunit_close(data);
}

/* A file of the window, closed at the end of the case if not before */
static struct obmf_mmio_file *mw_open(struct kunit *test, struct mw_fake *w)
{
	struct obmf_mmio_file *mf = obmf_mmio_kunit_open(mw_fdev(w));
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, mf);
	ret = kunit_add_action_or_reset(test, mw_close_action, mf);
	KUNIT_ASSERT_EQ(test, ret, 0);
	return mf;
}

static void mw_close(struct kunit *test, struct obmf_mmio_file *mf)
{
	kunit_release_action(test, mw_close_action, mf);
}

static ssize_t mw_read(struct obmf_mmio_file *mf, void *buf, size_t len,
		       loff_t *pos)
{
	return obmf_mmio_kunit_rw(mf, false, buf, len, pos);
}

static ssize_t mw_write(struct obmf_mmio_file *mf, void *buf, size_t len,
			loff_t *pos)
{
	return obmf_mmio_kunit_rw(mf, true, buf, len, pos);
}

/* Transaction @k (from 0) was as given, Long from 4 GiB on */
static void mw_expect(struct kunit *test, struct mw_fake *w, unsigned int k,
		      bool write, u64 addr, u16 len)
{
	struct mw_rec r = mw_at(w, k);

	KUNIT_EXPECT_EQ_MSG(test, r.write, write, "transaction %u", k);
	KUNIT_EXPECT_EQ_MSG(test, r.lng, addr >= SZ_4G, "transaction %u", k);
	KUNIT_EXPECT_EQ_MSG(test, r.addr, addr, "transaction %u", k);
	KUNIT_EXPECT_EQ_MSG(test, r.len, len, "transaction %u", k);
}

/* @len bytes of @buf are the window's from device address @addr */
static void mw_expect_data(struct kunit *test, struct mw_fake *w, const u8 *buf,
			   u64 addr, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++)
		if (buf[i] != w->mem[(addr - w->base + i) % MW_MEM])
			break;
	KUNIT_EXPECT_EQ(test, i, len);
}

/*
 * A produced MMIO channel gets the driver, its window and a node; a
 * consumed one gets no device; a configuration that is short or a size
 * of 0 is refused at probe. A window past 4 GiB binds.
 */
static void obmf_mmio_test_bind(struct kunit *test)
{
	struct mw_cfg c = mw_dflt;
	size_t rd, wr;
	struct mw_fake *w;
	u32 base, size;
	umode_t mode;

	w = mw_create(test, &c);
	KUNIT_ASSERT_TRUE(test, obmf_mmio_kunit_window(mw_fdev(w), &base, &size,
						       &rd, &wr, &mode));
	KUNIT_EXPECT_EQ(test, base, 0x1000);
	KUNIT_EXPECT_EQ(test, size, 0x1000);
	KUNIT_EXPECT_EQ(test, rd, MW_C);
	KUNIT_EXPECT_EQ(test, wr, MW_C);
	KUNIT_EXPECT_EQ(test, mode, 0600);
	KUNIT_EXPECT_PTR_EQ(test, mw_fdev(w)->info, &chan(w->f, 1)->info);
	KUNIT_ASSERT_TRUE(test,
			  obmf_mmio_kunit_long_chunks(mw_fdev(w), &rd, &wr));
	KUNIT_EXPECT_EQ(test, rd, 0);
	KUNIT_EXPECT_EQ(test, wr, 0);

	/* The last byte at 2^32 - 1 is in reach of a Short transaction */
	c.base = 0xfffff000;
	w = mw_create(test, &c);
	KUNIT_ASSERT_TRUE(test, obmf_mmio_kunit_window(mw_fdev(w), &base, &size,
						       &rd, &wr, &mode));
	KUNIT_EXPECT_EQ(test, base, 0xfffff000);

	/* Controls */
	c = mw_dflt;
	c.role = OBMF_ROLE_CONSUMER;
	w = mw_new(test, &c);
	KUNIT_ASSERT_EQ(test, fake_bind(w->f), 0);
	KUNIT_EXPECT_NULL(test, mw_fdev(w));

	c = mw_dflt;
	c.cfg_len = sizeof(struct obmf_mmio_cfg) - 1;
	w = mw_new(test, &c);
	mw_bind(test, w);
	KUNIT_EXPECT_FALSE(test, mw_bound(w));

	c = mw_dflt;
	c.size = 0;
	w = mw_new(test, &c);
	mw_bind(test, w);
	KUNIT_EXPECT_FALSE(test, mw_bound(w));

	c = mw_dflt;
	c.base = 0xfffff000;
	c.size = 0x1001;
	w = mw_create(test, &c);
	KUNIT_ASSERT_TRUE(test,
			  obmf_mmio_kunit_long_chunks(mw_fdev(w), &rd, &wr));
	KUNIT_EXPECT_EQ(test, rd, MW_C);
	KUNIT_EXPECT_EQ(test, wr, MW_C);
	KUNIT_EXPECT_EQ(test, mw_sends(w), 0);
}

/* A call of @len bytes at @pos on a fresh window at @base; its sends */
static unsigned int mw_split(struct kunit *test, bool write, u32 base,
			     loff_t pos, size_t len)
{
	struct mw_cfg c = mw_dflt;
	struct obmf_mmio_file *mf;
	struct mw_fake *w;
	loff_t at = pos;
	u8 *buf;

	c.base = base;
	w = mw_create(test, &c);
	mf = mw_open(test, w);
	buf = kunit_kzalloc(test, len, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	memset(buf, 0xc3, len);
	if (write) {
		KUNIT_EXPECT_EQ(test, mw_write(mf, buf, len, &at),
				(ssize_t)len);
		KUNIT_EXPECT_EQ(test, w->mem[pos % MW_MEM], 0xc3);
		KUNIT_EXPECT_EQ(test, w->mem[(pos + len - 1) % MW_MEM], 0xc3);
		KUNIT_EXPECT_EQ(test, w->mem[(pos + len) % MW_MEM],
				mw_byte(pos + len));
	} else {
		KUNIT_EXPECT_EQ(test, mw_read(mf, buf, len, &at), (ssize_t)len);
		mw_expect_data(test, w, buf, base + pos, len);
	}
	KUNIT_EXPECT_EQ(test, at, pos + (loff_t)len);
	return mw_sends(w);
}

/*
 * 3 chunks and 5 bytes from an 8-aligned address are 4 transactions;
 * from an unaligned one the first ends at an 8-aligned address
 */
static void mw_split_dir(struct kunit *test, bool write)
{
	struct mw_cfg c = mw_dflt;
	struct obmf_mmio_file *mf;
	u8 buf[3 * MW_C + 5];
	struct mw_fake *w;
	loff_t pos = 0;

	memset(buf, 0xa5, sizeof(buf));
	w = mw_create(test, &c);
	mf = mw_open(test, w);
	KUNIT_EXPECT_EQ(test,
			obmf_mmio_kunit_rw(mf, write, buf, sizeof(buf), &pos),
			(ssize_t)sizeof(buf));
	KUNIT_ASSERT_EQ(test, mw_sends(w), 4);
	mw_expect(test, w, 0, write, 0x1000, MW_C);
	mw_expect(test, w, 1, write, 0x1040, MW_C);
	mw_expect(test, w, 2, write, 0x1080, MW_C);
	mw_expect(test, w, 3, write, 0x10c0, 5);

	c.base = 0x1003;
	w = mw_create(test, &c);
	mf = mw_open(test, w);
	pos = 2;
	KUNIT_EXPECT_EQ(test,
			obmf_mmio_kunit_rw(mf, write, buf, sizeof(buf), &pos),
			(ssize_t)sizeof(buf));
	KUNIT_EXPECT_EQ(test, pos, (loff_t)(2 + sizeof(buf)));
	if (!write)
		mw_expect_data(test, w, buf, 0x1005, sizeof(buf));
	KUNIT_ASSERT_EQ(test, mw_sends(w), 4);
	mw_expect(test, w, 0, write, 0x1005, 0x3b);
	mw_expect(test, w, 1, write, 0x1040, MW_C);
	mw_expect(test, w, 2, write, 0x1080, MW_C);
	mw_expect(test, w, 3, write, 0x10c0, 10);

	/* Controls: one chunk is one transaction, one byte more is two */
	KUNIT_EXPECT_EQ(test, mw_split(test, write, 0x1000, 0, MW_C - 1), 1);
	KUNIT_EXPECT_EQ(test, mw_split(test, write, 0x1000, 0, MW_C), 1);
	KUNIT_EXPECT_EQ(test, mw_split(test, write, 0x1000, 0, MW_C + 1), 2);
	KUNIT_EXPECT_EQ(test, mw_split(test, write, 0x1003, 2, 3 * MW_C + 5),
			4);
}

static void obmf_mmio_test_split_read(struct kunit *test)
{
	mw_split_dir(test, false);
}

/* The same for writes; a call of 0 bytes sends nothing, either way */
static void obmf_mmio_test_split_write(struct kunit *test)
{
	struct obmf_mmio_file *mf;
	struct mw_fake *w;
	loff_t pos = 8;
	u8 b = 0;

	mw_split_dir(test, true);

	w = mw_create(test, &mw_dflt);
	mf = mw_open(test, w);
	KUNIT_EXPECT_EQ(test, mw_write(mf, &b, 0, &pos), 0);
	KUNIT_EXPECT_EQ(test, mw_read(mf, &b, 0, &pos), 0);
	KUNIT_EXPECT_EQ(test, pos, 8);
	KUNIT_EXPECT_EQ(test, mw_sends(w), 0);
}

/* A call of 21 bytes at device address @at on a window whose chunk is 7 */
static void mw_small(struct kunit *test, u32 at, bool wr)
{
	struct obmf_mmio_file *mf;
	struct mw_cfg c = mw_dflt;
	struct mw_fake *w;
	u8 buf[21] = {};
	loff_t pos = 0;
	ssize_t ret;
	int k;

	c.base = at;
	c.max_read = 7;
	c.max_write = 7;
	w = mw_create(test, &c);
	mf = mw_open(test, w);
	ret = obmf_mmio_kunit_rw(mf, wr, buf, sizeof(buf), &pos);
	KUNIT_ASSERT_EQ_MSG(test, ret, (ssize_t)sizeof(buf),
			    "base %#x write %d", at, wr);
	KUNIT_ASSERT_EQ(test, mw_sends(w), 3);
	for (k = 0; k < 3; k++)
		mw_expect(test, w, k, wr, at + 7 * k, 7);
}

/*
 * A chunk below 8 bytes (MAX 7) aligns nothing: a call of 3 chunks is 3
 * transactions of 7 bytes from its start, aligned or not. The stop check
 * is armed after 50 transactions, so that a split that does not advance
 * ends the call in place of looping; the unaligned start goes first,
 * since there such a split has made progress and reaches the check.
 */
static void obmf_mmio_test_small_chunk(struct kunit *test)
{
	obmf_mmio_kunit_stop_after(test, 50);
	mw_small(test, 0x1001, false);
	mw_small(test, 0x1001, true);
	mw_small(test, 0x1000, false);
	mw_small(test, 0x1000, true);
}

/*
 * The chunk from MAX_MMIO_*_SIZE against the response limit P, with a
 * request limit of 64: at most the limit less what the request or the
 * response head takes, a multiple of 8 from 8 up; 0 turns that
 * direction off, and the node's mode with it. Then the request limit R
 * (P 200, MAX 64): a Short Read request takes 8 bytes, a Short Write
 * request 6 and the data.
 */
static void obmf_mmio_test_limits(struct kunit *test)
{
	static const u16 max[] = { 0, 1, 7, 8, 9, 65535 };
	static const u16 resp[] = { 2, 3, 10, 200 };
	static const size_t rd[][ARRAY_SIZE(max)] = {
		{ 0, 0, 0, 0, 0, 0 },
		{ 0, 1, 1, 1, 1, 1 },
		{ 0, 1, 7, 8, 8, 8 },
		{ 0, 1, 7, 8, 8, 192 },
	};
	static const size_t wr[ARRAY_SIZE(max)] = { 0, 1, 7, 8, 8, 56 };
	static const struct {
		u16 req;
		size_t rd, wr;
	} rq[] = {
		{ 5, 0, 0 },
		{ 6, 0, 0 },
		{ 7, 0, 1 },
		{ 8, 64, 2 },
	};
	struct mw_cfg c = mw_dflt;
	size_t r, wc;
	struct mw_fake *w;
	u32 base, size;
	umode_t mode;
	int i, j;
	bool ok;

	c.req = 64;
	for (i = 0; i < ARRAY_SIZE(resp); i++) {
		for (j = 0; j < ARRAY_SIZE(max); j++) {
			c.resp = resp[i];
			c.max_read = max[j];
			c.max_write = max[j];
			w = mw_new(test, &c);
			mw_bind(test, w);
			if (!rd[i][j] && !wr[j]) {
				KUNIT_EXPECT_FALSE_MSG(test, mw_bound(w),
						       "P %u MAX %u", resp[i],
						       max[j]);
				continue;
			}
			KUNIT_ASSERT_TRUE_MSG(test, mw_bound(w), "P %u MAX %u",
					      resp[i], max[j]);
			ok = obmf_mmio_kunit_window(mw_fdev(w), &base, &size,
						    &r, &wc, &mode);
			KUNIT_ASSERT_TRUE(test, ok);
			KUNIT_EXPECT_EQ_MSG(test, r, rd[i][j], "P %u MAX %u",
					    resp[i], max[j]);
			KUNIT_EXPECT_EQ_MSG(test, wc, wr[j], "P %u MAX %u",
					    resp[i], max[j]);
			KUNIT_EXPECT_EQ_MSG(test, mode,
					    (rd[i][j] ? 0400 : 0) |
						    (wr[j] ? 0200 : 0),
					    "P %u MAX %u", resp[i], max[j]);
		}
	}

	c.resp = 200;
	c.max_read = MW_C;
	c.max_write = MW_C;
	for (i = 0; i < ARRAY_SIZE(rq); i++) {
		c.req = rq[i].req;
		w = mw_new(test, &c);
		mw_bind(test, w);
		if (!rq[i].rd && !rq[i].wr) {
			KUNIT_EXPECT_FALSE_MSG(test, mw_bound(w), "R %u",
					       rq[i].req);
			continue;
		}
		KUNIT_ASSERT_TRUE_MSG(test, mw_bound(w), "R %u", rq[i].req);
		ok = obmf_mmio_kunit_window(mw_fdev(w), &base, &size, &r, &wc,
					    &mode);
		KUNIT_ASSERT_TRUE(test, ok);
		KUNIT_EXPECT_EQ_MSG(test, r, rq[i].rd, "R %u", rq[i].req);
		KUNIT_EXPECT_EQ_MSG(test, wc, rq[i].wr, "R %u", rq[i].req);
		KUNIT_EXPECT_EQ_MSG(test, mode,
				    (rq[i].rd ? 0400 : 0) |
					    (rq[i].wr ? 0200 : 0),
				    "R %u", rq[i].req);
	}

	/* A direction off: -EPERM that way only, nothing sent */
	c = mw_dflt;
	c.max_read = 0;
	w = mw_create(test, &c);
	{
		struct obmf_mmio_file *mf = mw_open(test, w);
		loff_t pos = 0;
		u8 b[8] = {};

		KUNIT_EXPECT_EQ(test, mw_read(mf, b, 8, &pos), -EPERM);
		KUNIT_EXPECT_EQ(test, mw_sends(w), 0);
		KUNIT_EXPECT_EQ(test, mw_write(mf, b, 8, &pos), 8);
		KUNIT_EXPECT_EQ(test, mw_sends(w), 1);
	}
}

/*
 * A device that sends the head and one that does not give the same
 * data; the second is reported once. A response one byte short, or a
 * head that does not echo the transaction, is -EPROTO.
 */
static void obmf_mmio_test_head_forms(struct kunit *test)
{
	struct obmf_mmio_file *mf, *mf2;
	struct mw_fake *w, *w2;
	u8 a[16], b[16];
	loff_t pos = 0;

	w = mw_create(test, &mw_dflt);
	mf = mw_open(test, w);
	KUNIT_EXPECT_EQ(test, mw_read(mf, a, sizeof(a), &pos), 16);
	pos = 0;
	KUNIT_EXPECT_EQ(test, mw_write(mf, a, 8, &pos), 8);
	KUNIT_EXPECT_EQ(test, ev_cnt(w->f->core, OBMF_EV_MMIO_NO_HEAD), 0);

	w2 = mw_create(test, &mw_dflt);
	w2->no_head = true;
	mf2 = mw_open(test, w2);
	pos = 0;
	KUNIT_EXPECT_EQ(test, mw_read(mf2, b, sizeof(b), &pos), 16);
	KUNIT_EXPECT_MEMEQ(test, a, b, sizeof(a));
	pos = 0;
	KUNIT_EXPECT_EQ(test, mw_write(mf2, b, 8, &pos), 8);
	KUNIT_EXPECT_EQ(test, mw_read(mf2, b, 8, &pos), 8);
	KUNIT_EXPECT_EQ(test, ev_cnt(w2->f->core, OBMF_EV_MMIO_NO_HEAD), 1);

	/* Controls */
	w->bad = MW_SHORT;
	pos = 0;
	KUNIT_EXPECT_EQ(test, mw_read(mf, a, 8, &pos), -EPROTO);
	KUNIT_EXPECT_EQ(test, pos, 0);
	w->bad = MW_ECHO;
	KUNIT_EXPECT_EQ(test, mw_read(mf, a, 8, &pos), -EPROTO);
	w->bad = 0;
	KUNIT_EXPECT_EQ(test, mw_read(mf, a, 8, &pos), 8);
	KUNIT_EXPECT_EQ(test, ev_cnt(w->f->core, OBMF_EV_MMIO_NO_HEAD), 0);
}

/*
 * Transaction 3 of a 5-chunk call answered @status: the call returns 2
 * chunks; the next call on that file returns @err and sends nothing; the
 * one after it sends again
 */
static void mw_partial(struct kunit *test, bool write, int status, int err)
{
	struct obmf_mmio_file *mf;
	u8 buf[5 * MW_C] = {};
	struct mw_fake *w;
	loff_t pos = 0;
	ssize_t ret;

	w = mw_create(test, &mw_dflt);
	mf = mw_open(test, w);
	w->fail_at = 3;
	w->fail_status = status;
	ret = obmf_mmio_kunit_rw(mf, write, buf, sizeof(buf), &pos);
	KUNIT_EXPECT_EQ_MSG(test, ret, 2 * MW_C, "status %#x", status);
	KUNIT_EXPECT_EQ(test, pos, 2 * MW_C);
	KUNIT_EXPECT_EQ(test, mw_sends(w), 3);
	KUNIT_EXPECT_EQ(test, ev_cnt(w->f->core, OBMF_EV_MMIO_PARTIAL), 1);
	ret = obmf_mmio_kunit_rw(mf, write, buf, MW_C, &pos);
	KUNIT_EXPECT_EQ_MSG(test, ret, err, "status %#x", status);
	KUNIT_EXPECT_EQ(test, mw_sends(w), 3);
	KUNIT_EXPECT_EQ(test, pos, 2 * MW_C);
	if (status == MW_NO_ANSWER)
		return;
	KUNIT_EXPECT_EQ(test, obmf_mmio_kunit_rw(mf, write, buf, MW_C, &pos),
			MW_C);
	KUNIT_EXPECT_EQ(test, mw_sends(w), 4);
	mw_expect(test, w, 3, write, 0x1000 + 2 * MW_C, MW_C);
}

static void obmf_mmio_test_partial(struct kunit *test)
{
	static const struct {
		int status;
		int err;
	} sweep[] = {
		{ 0x40, -EINVAL }, { 0x41, -EACCES },	{ 0x03, -EBUSY },
		{ 0x02, -ETIME },  { 0x06, -EMSGSIZE }, { 0x01, -EIO },
		{ 0x05, -ECHRNG },
	};
	struct obmf_mmio_file *mf, *mf2;
	u8 buf[5 * MW_C];
	struct mw_fake *w;
	loff_t pos = 0;
	int i;

	for (i = 0; i < ARRAY_SIZE(sweep); i++)
		mw_partial(test, false, sweep[i].status, sweep[i].err);
	mw_partial(test, true, 0x40, -EINVAL);

	/*
	 * A kept error no call took is the flush's, once; a call of 0 bytes
	 * leaves it; another file of the window does not see it
	 */
	w = mw_create(test, &mw_dflt);
	mf = mw_open(test, w);
	mf2 = mw_open(test, w);
	w->fail_at = 2;
	w->fail_status = 0x41;
	KUNIT_EXPECT_EQ(test, mw_read(mf, buf, 2 * MW_C, &pos), MW_C);
	KUNIT_EXPECT_EQ(test, mw_read(mf, buf, 0, &pos), 0);
	pos = 0;
	KUNIT_EXPECT_EQ(test, mw_read(mf2, buf, 8, &pos), 8);
	KUNIT_EXPECT_EQ(test, mw_sends(w), 3);
	KUNIT_EXPECT_EQ(test, obmf_mmio_kunit_flush(mf2), 0);
	KUNIT_EXPECT_EQ(test, obmf_mmio_kunit_flush(mf), -EACCES);
	KUNIT_EXPECT_EQ(test, obmf_mmio_kunit_flush(mf), 0);
	KUNIT_EXPECT_EQ(test, mw_read(mf, buf, 8, &pos), 8);

	/*
	 * Control: the first transaction refused is the call's errno, the
	 * offset kept, nothing kept and nothing counted
	 */
	w = mw_create(test, &mw_dflt);
	mf = mw_open(test, w);
	w->fail_at = 1;
	w->fail_status = 0x40;
	pos = 0;
	KUNIT_EXPECT_EQ(test, mw_read(mf, buf, sizeof(buf), &pos), -EINVAL);
	KUNIT_EXPECT_EQ(test, pos, 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(w->f->core, OBMF_EV_MMIO_PARTIAL), 0);
	KUNIT_EXPECT_EQ(test, mw_read(mf, buf, 8, &pos), 8);
	KUNIT_EXPECT_EQ(test, obmf_mmio_kunit_flush(mf), 0);
	KUNIT_EXPECT_EQ(test, mw_sends(w), 2);
}

/*
 * The third transaction gets no answer: -ETIMEDOUT kept after 2 chunks;
 * the next call takes it and sends nothing (the core holds the channel
 * for the answer it is owed, so no call after that is made here)
 */
static void obmf_mmio_test_partial_no_answer(struct kunit *test)
{
	mw_partial(test, false, MW_NO_ANSWER, -ETIMEDOUT);
}

/* A window of @size at @base; a read of @len at @pos returns @ret */
static void mw_end_read(struct kunit *test, u32 base, u32 size, loff_t pos,
			size_t len, ssize_t ret)
{
	struct mw_cfg c = mw_dflt;
	struct obmf_mmio_file *mf;
	struct mw_fake *w;
	u8 buf[16];

	c.base = base;
	c.size = size;
	w = mw_create(test, &c);
	mf = mw_open(test, w);
	KUNIT_EXPECT_EQ_MSG(test, mw_read(mf, buf, len, &pos), ret,
			    "base %#x size %#x", base, size);
	KUNIT_EXPECT_EQ(test, mw_sends(w), ret > 0);
	if (ret > 0) {
		mw_expect(test, w, 0, false, base + pos - ret, ret);
		mw_expect_data(test, w, buf, base + pos - ret, ret);
	}
}

/*
 * The window's end: a read at it returns 0, one across it is cut; a
 * write at it is -ENOSPC, one across it is cut. Windows of 1 byte, of
 * 0xffffffff bytes, one that ends at 2^32 and two that end past it,
 * whose last bytes take a Long transaction.
 */
static void obmf_mmio_test_window_end(struct kunit *test)
{
	struct mw_cfg c = mw_dflt;
	struct obmf_mmio_file *mf;
	struct mw_fake *w;
	loff_t pos;
	u8 buf[16];

	c.size = 0x100;
	w = mw_create(test, &c);
	mf = mw_open(test, w);
	pos = 0x100;
	KUNIT_EXPECT_EQ(test, mw_read(mf, buf, 8, &pos), 0);
	KUNIT_EXPECT_EQ(test, mw_write(mf, buf, 8, &pos), -ENOSPC);
	pos = 0x200;
	KUNIT_EXPECT_EQ(test, mw_read(mf, buf, 8, &pos), 0);
	KUNIT_EXPECT_EQ(test, mw_sends(w), 0);
	pos = -1;
	KUNIT_EXPECT_EQ(test, mw_read(mf, buf, 8, &pos), -EINVAL);
	pos = 0xf8;
	KUNIT_EXPECT_EQ(test, mw_read(mf, buf, 16, &pos), 8);
	KUNIT_EXPECT_EQ(test, pos, 0x100);
	pos = 0xf8;
	KUNIT_EXPECT_EQ(test, mw_write(mf, buf, 16, &pos), 8);
	KUNIT_EXPECT_EQ(test, pos, 0x100);
	KUNIT_ASSERT_EQ(test, mw_sends(w), 2);
	mw_expect(test, w, 0, false, 0x10f8, 8);
	mw_expect(test, w, 1, true, 0x10f8, 8);

	/* Control: the last byte alone is one transaction at it */
	mw_end_read(test, 0x1000, 0x100, 0xff, 1, 1);
	mw_end_read(test, 0x1000, 1, 0, 4, 1);
	mw_end_read(test, 0x1000, 1, 1, 4, 0);
	mw_end_read(test, 0, 0xffffffff, 0xfffffff8, 8, 7);
	mw_end_read(test, 0, 0xffffffff, 0xffffffff, 8, 0);
	mw_end_read(test, 0xfffff000, 0x1000, 0xff8, 16, 8);
	mw_end_read(test, 0xfffff000, 0x1001, 0x1000, 4, 1);
	mw_end_read(test, 0xffffffff, 0xffffffff, 0xfffffff8, 8, 7);
}

static void mw_fput_action(void *data)
{
	obmf_mmio_kunit_fput(data);
}

/* The node's attributes for a window of @size at @base */
static void mw_attrs(struct kunit *test, u32 base, u32 size, const char *b,
		     const char *sz)
{
	struct mw_cfg c = mw_dflt;
	struct device *dev;
	struct mw_fake *w;

	c.base = base;
	c.size = size;
	w = mw_create(test, &c);
	dev = obmf_mmio_kunit_dev(mw_fdev(w));
	KUNIT_ASSERT_NOT_NULL(test, dev);
	sysfs_check(test, dev, dev->groups, "window_base", b);
	sysfs_check(test, dev, dev->groups, "window_size", sz);
}

/*
 * The node: window_base as %#x prints it (0x0 for 0), window_size in
 * decimal; llseek on a file of the window as the ABI file says: SEEK_SET,
 * SEEK_CUR and SEEK_END within the window and to its end; past the end,
 * before 0 and another whence -EINVAL, the offset kept
 */
static void obmf_mmio_test_node(struct kunit *test)
{
	struct mw_cfg c = mw_dflt;
	struct mw_fake *w;
	struct file *file;
	int ret;

	mw_attrs(test, 0x1000, 0x1000, "0x1000\n", "4096\n");
	mw_attrs(test, 0, 0xffffffff, "0x0\n", "4294967295\n");
	mw_attrs(test, 0xfffff000, 0x1000, "0xfffff000\n", "4096\n");

	c.size = 0x100;
	w = mw_create(test, &c);
	file = obmf_mmio_kunit_file(mw_fdev(w));
	KUNIT_ASSERT_FALSE(test, IS_ERR(file));
	ret = kunit_add_action_or_reset(test, mw_fput_action, file);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, vfs_llseek(file, 0x10, SEEK_SET), 0x10);
	KUNIT_EXPECT_EQ(test, vfs_llseek(file, 8, SEEK_CUR), 0x18);
	KUNIT_EXPECT_EQ(test, vfs_llseek(file, 0, SEEK_CUR), 0x18);
	KUNIT_EXPECT_EQ(test, vfs_llseek(file, -8, SEEK_CUR), 0x10);
	KUNIT_EXPECT_EQ(test, vfs_llseek(file, 0, SEEK_END), 0x100);
	KUNIT_EXPECT_EQ(test, vfs_llseek(file, -1, SEEK_END), 0xff);
	KUNIT_EXPECT_EQ(test, vfs_llseek(file, 0x100, SEEK_SET), 0x100);

	/* Controls: out of the window, the offset stays */
	KUNIT_EXPECT_EQ(test, vfs_llseek(file, 0x101, SEEK_SET), -EINVAL);
	KUNIT_EXPECT_EQ(test, vfs_llseek(file, 1, SEEK_END), -EINVAL);
	KUNIT_EXPECT_EQ(test, vfs_llseek(file, 1, SEEK_CUR), -EINVAL);
	KUNIT_EXPECT_EQ(test, vfs_llseek(file, -1, SEEK_SET), -EINVAL);
	KUNIT_EXPECT_EQ(test, vfs_llseek(file, 0, SEEK_DATA), -EINVAL);
	KUNIT_EXPECT_EQ(test, file->f_pos, 0x100);
	KUNIT_EXPECT_EQ(test, mw_sends(w), 0);
}

/*
 * The driver unbinds while a file is open: a call returns -ENODEV and
 * sends nothing, a kept error too; the last close frees the window
 */
static void obmf_mmio_test_unbind_open(struct kunit *test)
{
	struct obmf_mmio_file *mf;
	struct mw_fake *w;
	u8 buf[2 * MW_C];
	loff_t pos = 0;

	w = mw_create(test, &mw_dflt);
	mf = mw_open(test, w);
	/* Control: the same read before the unbind */
	KUNIT_EXPECT_EQ(test, mw_read(mf, buf, 8, &pos), 8);
	w->fail_at = 3;
	w->fail_status = 0x40;
	KUNIT_EXPECT_EQ(test, mw_read(mf, buf, 2 * MW_C, &pos), MW_C);
	KUNIT_EXPECT_EQ(test, mw_sends(w), 3);

	device_release_driver(&mw_fdev(w)->adev.dev);
	KUNIT_EXPECT_FALSE(test, mw_bound(w));
	KUNIT_EXPECT_NULL(test, obmf_mmio_kunit_open(mw_fdev(w)));
	pos = 0;
	KUNIT_EXPECT_EQ(test, mw_read(mf, buf, 8, &pos), -ENODEV);
	KUNIT_EXPECT_EQ(test, mw_write(mf, buf, 8, &pos), -ENODEV);
	KUNIT_EXPECT_EQ(test, obmf_mmio_kunit_flush(mf), 0);
	KUNIT_EXPECT_EQ(test, mw_sends(w), 3);
	mw_close(test, mf);
}

/* One call from a thread of its own */
struct mw_call {
	struct obmf_mmio_file *mf;
	bool write;
	size_t len;
	loff_t pos;
	ssize_t ret;
	u8 *buf;
	struct task_struct *task;
	/* the thread runs, and takes SIGKILL if @sig */
	struct completion ready;
	/* complete_all(): mw_call_done() and mw_call_end() each wait on it */
	struct completion done;
	bool sig;
};

static int mw_call_fn(void *data)
{
	struct mw_call *c = data;

	if (c->sig)
		allow_signal(SIGKILL);
	complete(&c->ready);
	c->ret = obmf_mmio_kunit_rw(c->mf, c->write, c->buf, c->len, &c->pos);
	complete_all(&c->done);
	return 0;
}

static void mw_call_stop(void *data)
{
	struct mw_call *c = data;

	kthread_stop(c->task);
	put_task_struct(c->task);
}

/* A call of @len bytes at @pos on @mf, its thread not woken yet */
static struct mw_call *mw_call_new(struct kunit *test,
				   struct obmf_mmio_file *mf, bool write,
				   size_t len, loff_t pos)
{
	struct mw_call *c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, c);
	c->buf = kunit_kzalloc(test, len, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, c->buf);
	c->mf = mf;
	c->write = write;
	c->len = len;
	c->pos = pos;
	init_completion(&c->ready);
	init_completion(&c->done);
	c->task = kthread_create(mw_call_fn, c, "obmf-mmio-call");
	KUNIT_ASSERT_FALSE(test, IS_ERR(c->task));
	/* Held so that kthread_stop() may come after the thread returned */
	get_task_struct(c->task);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, mw_call_stop, c),
			0);
	return c;
}

/* Starts a call of @len bytes at @pos on @mf */
static struct mw_call *mw_call_start(struct kunit *test,
				     struct obmf_mmio_file *mf, bool write,
				     size_t len, loff_t pos)
{
	struct mw_call *c = mw_call_new(test, mf, write, len, pos);

	wake_up_process(c->task);
	return c;
}

/* Whether the call ended within FAKE_WAIT_MS */
static bool mw_call_done(struct mw_call *c)
{
	return wait_for_completion_timeout(&c->done,
					   msecs_to_jiffies(FAKE_WAIT_MS));
}

static ssize_t mw_call_end(struct kunit *test, struct mw_call *c)
{
	unsigned long left;

	left = wait_for_completion_timeout(&c->done,
					   msecs_to_jiffies(FAKE_WAIT_MS));
	KUNIT_ASSERT_NE(test, left, 0);
	return c->ret;
}

/*
 * Waits until the call's thread runs (SIGKILL allowed if it asked for
 * it), then, for at most 200 ms, until it sleeps, which it does first on
 * the call lock when another call holds it. A thread still running after
 * that finds the signal pending when it reaches the lock: the same errno.
 */
static void mw_call_wait_asleep(struct kunit *test, struct mw_call *c)
{
	unsigned long left, end;

	left = wait_for_completion_timeout(&c->ready,
					   msecs_to_jiffies(FAKE_WAIT_MS));
	KUNIT_ASSERT_NE(test, left, 0);
	end = jiffies + msecs_to_jiffies(200);
	while (task_is_running(c->task) && time_before(jiffies, end))
		usleep_range(500, 1000);
}

/*
 * A close does not wait for a call. File A's call of 3 chunks waits for
 * the answer of its second transaction, which the fake holds; meanwhile
 * the flush of file B gives B's kept error and the flush of A gives 0,
 * while a read on B started before them still waits for the call lock
 * (the control: the lock is held). The read then sends: the flush took
 * B's error. A's third transaction is refused after A's flush: A's next
 * call returns that error once, and nothing is sent. The read's thread
 * exists before the hold, so that only bounded waits run inside it.
 */
static void obmf_mmio_test_flush_during_call(struct kunit *test)
{
	struct obmf_mmio_file *a, *b;
	struct mw_call *call, *other;
	struct mw_fake *w;
	u8 buf[2 * MW_C];
	loff_t pos = 0;

	w = mw_create(test, &mw_dflt);
	a = mw_open(test, w);
	b = mw_open(test, w);
	w->fail_at = 2;
	w->fail_status = 0x41;
	KUNIT_ASSERT_EQ(test, mw_read(b, buf, 2 * MW_C, &pos), MW_C);

	w->hold_at = 4;
	w->fail_at = 5;
	w->fail_status = 0x40;
	w->f->tp.resp_timeout_floor_ms = MW_HOLD_MS;
	other = mw_call_new(test, b, false, 8, MW_C);
	call = mw_call_start(test, a, false, 3 * MW_C, 0);
	KUNIT_ASSERT_TRUE(test, mw_wait_held(w));
	wake_up_process(other->task);
	mw_call_wait_asleep(test, other);
	KUNIT_EXPECT_EQ(test, obmf_mmio_kunit_flush(b), -EACCES);
	KUNIT_EXPECT_EQ(test, obmf_mmio_kunit_flush(a), 0);
	KUNIT_EXPECT_FALSE(test, completion_done(&call->done));
	KUNIT_EXPECT_FALSE(test, completion_done(&other->done));
	KUNIT_EXPECT_EQ(test, mw_sends(w), 4);
	mw_release(w);
	KUNIT_EXPECT_EQ(test, mw_call_end(test, call), 2 * MW_C);
	KUNIT_EXPECT_EQ(test, mw_call_end(test, other), 8);
	KUNIT_EXPECT_EQ(test, mw_sends(w), 6);
	mw_expect(test, w, 5, false, 0x1000 + MW_C, 8);

	pos = 2 * MW_C;
	KUNIT_EXPECT_EQ(test, mw_read(a, buf, 8, &pos), -EINVAL);
	KUNIT_EXPECT_EQ(test, obmf_mmio_kunit_flush(a), 0);
	KUNIT_EXPECT_EQ(test, obmf_mmio_kunit_flush(b), 0);
	KUNIT_EXPECT_EQ(test, mw_sends(w), 6);
	KUNIT_EXPECT_EQ(test, ev_cnt(w->f->core, OBMF_EV_MMIO_PARTIAL), 2);
}

static void mw_note_gone(void *arg)
{
	struct mw_fake *w = arg;

	w->gone_sends = mw_sends(w);
	w->gone_seen = true;
}

/*
 * A read of 20 chunks, each answer 20 ms late, while the driver unbinds
 * after 3 sends: the call ends with whole chunks done, fewer than 20,
 * keeps nothing and counts nothing, and nothing is sent after it
 * returned. With @hook, the sends are also counted when the unbind tells
 * the call to stop: at most one more goes after that.
 */
static void mw_unbind_in_flight(struct kunit *test, bool hook)
{
	struct obmf_mmio_file *mf;
	struct mw_call *call;
	struct mw_fake *w;
	unsigned int n;
	ssize_t ret;

	w = mw_create(test, &mw_dflt);
	w->delay_ms = 20;
	mf = mw_open(test, w);
	if (hook)
		obmf_mmio_kunit_on_gone(test, mw_note_gone, w);
	call = mw_call_start(test, mf, false, 20 * MW_C, 0);
	KUNIT_ASSERT_TRUE(test, mw_wait_sends(w, 3));
	device_release_driver(&mw_fdev(w)->adev.dev);
	KUNIT_EXPECT_FALSE(test, mw_bound(w));
	ret = mw_call_end(test, call);
	n = mw_sends(w);
	if (hook) {
		KUNIT_ASSERT_TRUE(test, w->gone_seen);
		KUNIT_EXPECT_LE(test, n, w->gone_sends + 1);
	}
	KUNIT_EXPECT_GE(test, ret, 2 * MW_C);
	KUNIT_EXPECT_LT(test, ret, 20 * MW_C);
	KUNIT_EXPECT_EQ(test, ret % MW_C, 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(w->f->core, OBMF_EV_MMIO_PARTIAL), 0);
	KUNIT_EXPECT_EQ(test, obmf_mmio_kunit_flush(mf), 0);
	KUNIT_EXPECT_EQ(test, mw_read(mf, call->buf, 8, &call->pos), -ENODEV);
	KUNIT_EXPECT_EQ(test, mw_sends(w), n);
}

/*
 * An unbind during a call stops it before its next transaction; the
 * second run counts the sends from the moment the unbind tells it to
 */
static void obmf_mmio_test_unbind_in_flight(struct kunit *test)
{
	struct obmf_mmio_file *mf;
	struct mw_call *call;
	struct mw_fake *w;

	/* Control: without an unbind all 20 go */
	w = mw_create(test, &mw_dflt);
	w->delay_ms = 20;
	mf = mw_open(test, w);
	call = mw_call_start(test, mf, false, 20 * MW_C, 0);
	KUNIT_EXPECT_EQ(test, mw_call_end(test, call), 20 * MW_C);
	KUNIT_EXPECT_EQ(test, mw_sends(w), 20);

	mw_unbind_in_flight(test, false);
	mw_unbind_in_flight(test, true);
}

/*
 * The device goes during a call: the transaction in flight fails, the
 * call returns -ENODEV, the device goes. Its control, a plain timeout
 * -ETIMEDOUT, is obmf_mmio_test_partial_no_answer.
 */
static void obmf_mmio_test_unplug(struct kunit *test)
{
	struct obmf_mmio_file *mf;
	struct mw_call *call;
	struct mw_fake *w;
	loff_t pos = 0;

	w = mw_create(test, &mw_dflt);
	mf = mw_open(test, w);
	w->fail_at = 1;
	w->fail_status = MW_NO_ANSWER;
	call = mw_call_start(test, mf, false, 3 * MW_C, 0);
	KUNIT_ASSERT_TRUE(test, mw_wait_sends(w, 1));
	w->f->attached = false;
	fake_unbind(w->f);
	KUNIT_EXPECT_EQ(test, mw_call_end(test, call), -ENODEV);
	KUNIT_EXPECT_EQ(test, mw_sends(w), 1);
	KUNIT_EXPECT_EQ(test, mw_read(mf, call->buf, 8, &pos), -ENODEV);
	KUNIT_EXPECT_EQ(test, obmf_mmio_kunit_flush(mf), 0);
}

/*
 * A read and a write of 4 chunks each from two files, in two threads:
 * each call's transactions are one run in the fake's log
 */
static void obmf_mmio_test_two_openers(struct kunit *test)
{
	struct mw_call *rd, *wr;
	struct mw_fake *w;
	unsigned int k, nr = 0, nw = 0, runs = 1;

	w = mw_create(test, &mw_dflt);
	w->delay_ms = 5;
	rd = mw_call_start(test, mw_open(test, w), false, 4 * MW_C, 0);
	wr = mw_call_start(test, mw_open(test, w), true, 4 * MW_C, 0x200);
	KUNIT_EXPECT_EQ(test, mw_call_end(test, rd), 4 * MW_C);
	KUNIT_EXPECT_EQ(test, mw_call_end(test, wr), 4 * MW_C);
	KUNIT_ASSERT_EQ(test, mw_sends(w), 8);
	for (k = 1; k < 8; k++)
		runs += mw_at(w, k).write != mw_at(w, k - 1).write;
	KUNIT_EXPECT_EQ(test, runs, 2);
	for (k = 0; k < 8; k++) {
		struct mw_rec r = mw_at(w, k);

		KUNIT_EXPECT_EQ(test, r.addr,
				r.write ? 0x1200 + nw++ * MW_C :
					  0x1000 + nr++ * MW_C);
	}

	/* Control: one caller alone, the same sequence */
	w = mw_create(test, &mw_dflt);
	rd = mw_call_start(test, mw_open(test, w), false, 4 * MW_C, 0);
	KUNIT_EXPECT_EQ(test, mw_call_end(test, rd), 4 * MW_C);
	KUNIT_ASSERT_EQ(test, mw_sends(w), 4);
	for (k = 0; k < 4; k++)
		mw_expect(test, w, k, false, 0x1000 + k * MW_C, MW_C);
}

/*
 * MMIO_STATUS at discovery: MMIO_WINDOW_READY clear, or
 * MMIO_WINDOW_SIZE_ERROR set, is reported once at bind; the window
 * binds either way
 */
static void obmf_mmio_test_bind_status(struct kunit *test)
{
	struct mw_cfg c = mw_dflt;
	struct test_log *log;
	struct mw_fake *w;

	/* Control: READY alone reports nothing */
	w = mw_new(test, &c);
	log = test_log_case(test, w->f->tp.dev);
	scoped_guard(raw_spinlock_irqsave, &log->lock)
		strscpy(log->dev2, "at discovery");
	mw_bind(test, w);
	KUNIT_EXPECT_TRUE(test, mw_bound(w));
	KUNIT_EXPECT_EQ(test, ev_cnt(w->f->core, OBMF_EV_MMIO_DISC_NOT_READY),
			0);
	KUNIT_EXPECT_EQ(test, ev_cnt(w->f->core, OBMF_EV_MMIO_DISC_SIZE_ERROR),
			0);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "at discovery"), 0);

	c.spec = OBMF_MMIO_WINDOW_READY;
	w = mw_create(test, &c);
	KUNIT_EXPECT_EQ(test, ev_cnt(w->f->core, OBMF_EV_MMIO_DISC_NOT_READY),
			1);
	KUNIT_EXPECT_EQ(test, ev_cnt(w->f->core, OBMF_EV_MMIO_DISC_SIZE_ERROR),
			0);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "window not ready"), 1);

	c.spec = OBMF_MMIO_WINDOW_SIZE_ERROR;
	w = mw_create(test, &c);
	KUNIT_EXPECT_EQ(test, ev_cnt(w->f->core, OBMF_EV_MMIO_DISC_NOT_READY),
			0);
	KUNIT_EXPECT_EQ(test, ev_cnt(w->f->core, OBMF_EV_MMIO_DISC_SIZE_ERROR),
			1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "window size error"),
			1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "at discovery"), 2);
	KUNIT_EXPECT_EQ(test, mw_sends(w), 0);
}

/* A probe again, in the case's thread so that its static stubs act */
static bool mw_reprobe(struct mw_fake *w)
{
	struct device *dev = &mw_fdev(w)->adev.dev;

	device_release_driver(dev);
	return device_attach(dev) > 0 && mw_bound(w);
}

/*
 * A probe that fails at the window's allocation, at the node, or at the
 * last step after a file opened the node: the driver is not bound, and
 * the file that got in gets -ENODEV, sends nothing, and its close frees
 */
static void obmf_mmio_test_probe_fails(struct kunit *test)
{
	struct obmf_mmio_file *mf;
	struct mw_fake *w;
	loff_t pos = 0;
	u8 buf[8];

	w = mw_create(test, &mw_dflt);
	/* Control: the same probe without a failure binds */
	KUNIT_ASSERT_TRUE(test, mw_reprobe(w));

	/* Each later failure comes before the earlier ones in the probe */
	obmf_mmio_kunit_publish_fails(test);
	KUNIT_EXPECT_FALSE(test, mw_reprobe(w));
	mf = obmf_mmio_kunit_early_file();
	KUNIT_ASSERT_NOT_NULL(test, mf);
	KUNIT_EXPECT_EQ(test, mw_read(mf, buf, 8, &pos), -ENODEV);
	KUNIT_EXPECT_EQ(test, obmf_mmio_kunit_flush(mf), 0);
	obmf_mmio_kunit_close(mf);

	obmf_mmio_kunit_register_fails(test);
	KUNIT_EXPECT_FALSE(test, mw_reprobe(w));
	KUNIT_EXPECT_NULL(test, obmf_mmio_kunit_early_file());

	obmf_mmio_kunit_alloc_fails(test);
	KUNIT_EXPECT_FALSE(test, mw_reprobe(w));
	KUNIT_EXPECT_EQ(test, mw_sends(w), 0);
}

/*
 * A signal seen after transaction 2 of 5 ends the call with 2 chunks
 * and keeps nothing; one that comes while a call waits for another
 * call's lock ends it with -ERESTARTSYS, nothing sent
 */
static void obmf_mmio_test_stop_between(struct kunit *test)
{
	struct mw_call *held, *sig;
	struct obmf_mmio_file *mf;
	u8 buf[5 * MW_C];
	struct mw_fake *w;
	loff_t pos = 0;
	unsigned int n;

	w = mw_create(test, &mw_dflt);
	mf = mw_open(test, w);
	/* Control: without the signal all 5 go */
	KUNIT_EXPECT_EQ(test, mw_read(mf, buf, sizeof(buf), &pos), 5 * MW_C);
	KUNIT_EXPECT_EQ(test, mw_sends(w), 5);

	obmf_mmio_kunit_stop_after(test, 2);
	pos = 0;
	KUNIT_EXPECT_EQ(test, mw_read(mf, buf, sizeof(buf), &pos), 2 * MW_C);
	KUNIT_EXPECT_EQ(test, pos, 2 * MW_C);
	KUNIT_EXPECT_EQ(test, mw_sends(w), 7);
	KUNIT_EXPECT_EQ(test, ev_cnt(w->f->core, OBMF_EV_MMIO_PARTIAL), 0);
	KUNIT_EXPECT_EQ(test, obmf_mmio_kunit_flush(mf), 0);
	KUNIT_EXPECT_EQ(test, mw_read(mf, buf, 8, &pos), 8);
	KUNIT_EXPECT_EQ(test, mw_sends(w), 8);

	/*
	 * The held call's answer comes after the signalled call ended. The
	 * signalled call's file and thread exist before the hold, so that
	 * only bounded waits run inside it.
	 */
	sig = mw_call_new(test, mw_open(test, w), false, 8, 0);
	sig->sig = true;
	n = mw_sends(w) + 1;
	w->hold_at = n;
	w->f->tp.resp_timeout_floor_ms = MW_HOLD_MS;
	held = mw_call_start(test, mf, false, 8, 0);
	KUNIT_ASSERT_TRUE(test, mw_wait_held(w));
	wake_up_process(sig->task);
	mw_call_wait_asleep(test, sig);
	send_sig(SIGKILL, sig->task, 1);
	KUNIT_ASSERT_TRUE(test, mw_call_done(sig));
	KUNIT_EXPECT_EQ(test, mw_call_end(test, sig), -ERESTARTSYS);
	KUNIT_EXPECT_EQ(test, mw_sends(w), n);
	mw_release(w);
	KUNIT_EXPECT_EQ(test, mw_call_end(test, held), 8);
	KUNIT_EXPECT_EQ(test, mw_sends(w), n);
}

/*
 * The transport fails during a call: the call returns the chunk done,
 * -EIO kept; every later call is -EIO and sends nothing; the node stays
 * until the interface goes. Its control, a device gone (-ENODEV, and
 * the device with it), is obmf_mmio_test_unplug.
 */
static void obmf_mmio_test_transport_failed(struct kunit *test)
{
	struct obmf_mmio_file *mf;
	u8 buf[3 * MW_C];
	struct mw_fake *w;
	loff_t pos = 0;

	w = mw_create(test, &mw_dflt);
	mf = mw_open(test, w);
	w->fail_at = 2;
	w->fail_status = MW_FATAL;
	KUNIT_EXPECT_EQ(test, mw_read(mf, buf, sizeof(buf), &pos), MW_C);
	KUNIT_EXPECT_EQ(test, mw_read(mf, buf, 8, &pos), -EIO);
	KUNIT_EXPECT_EQ(test, mw_read(mf, buf, 8, &pos), -EIO);
	KUNIT_EXPECT_EQ(test, mw_write(mf, buf, 8, &pos), -EIO);
	KUNIT_EXPECT_EQ(test, pos, MW_C);
	KUNIT_EXPECT_EQ(test, mw_sends(w), 2);
	KUNIT_EXPECT_EQ(test, obmf_core_state(w->f->core), OBMF_FAILED);
	KUNIT_EXPECT_TRUE(test, mw_bound(w));
}

/*
 * The device sends request @p of @len payload bytes on the window's
 * channel; the host's answer, exactly one, has @status and a payload of
 * @plen bytes, the first @head when @plen is 2
 */
static void mw_dreq(struct kunit *test, struct mw_fake *w, const u8 *p,
		    size_t len, u8 status, size_t plen, u8 head)
{
	int answers = fake_count(w->f, FAKE_SEND, 1, 1);
	struct fake_rec *r;

	fake_inject(w->f, 1, 0, p, len);
	flush_workqueue(w->f->core->wq);
	KUNIT_ASSERT_EQ_MSG(test, fake_count(w->f, FAKE_SEND, 1, 1),
			    answers + 1, "request %#x of %zu bytes", p[0], len);
	r = last_answer(w->f, 1);
	KUNIT_EXPECT_EQ_MSG(test, r->msg[1] & OBMF_HDR_STATUS, status,
			    "request %#x of %zu bytes", p[0], len);
	KUNIT_EXPECT_EQ_MSG(test, get_unaligned_le16(r->msg + 2), plen,
			    "request %#x of %zu bytes", p[0], len);
	if (plen != OBMF_MMIO_HEAD_LEN)
		return;
	KUNIT_EXPECT_EQ_MSG(test, r->msg[OBMF_HDR_LEN], head,
			    "request %#x of %zu bytes", p[0], len);
	KUNIT_EXPECT_EQ_MSG(test, r->msg[OBMF_HDR_LEN + 1], 0,
			    "request %#x of %zu bytes", p[0], len);
}

/*
 * A write the device sends, Short or Long, with at least one byte of
 * data, is answered Success with the head and reported; a read, a
 * reserved transaction or a write without data is answered invalid with
 * the head and reported. A channel whose answer limit is 1 byte gets the
 * same answers without the head. With no driver bound, the core answers
 * busy.
 */
static void obmf_mmio_test_device_requests(struct kunit *test)
{
	/* Short Write of 4 bytes at 0x1234; Long Write of 1 at 2^32 + 0x10 */
	static const u8 sw[] = { 0x01, 0, 0x34, 0x12, 0, 0, 1, 2, 3, 4 };
	static const u8 lw[] = { 0x03, 0, 0x10, 0, 0, 0, 1, 0, 0, 0, 9 };
	/* A Short Write whose reserved bits [7:3] are set */
	static const u8 sw_res[] = { 0x09, 0, 0x34, 0x12, 0, 0, 7 };
	static const u8 sr[] = { 0x00, 0, 0x34, 0x12, 0, 0, 4, 0 };
	static const u8 lr[] = { 0x02, 0, 0, 0, 0, 0, 1, 0, 0, 0, 4, 0 };
	static const u8 rsv[] = { 0x04, 0, 0, 0, 0, 0, 1 };
	/* The Long Write's line: a 32-bit long cannot hold its address */
	const char *lline = BITS_PER_LONG == 64 ? "1 bytes at 0x100000010 " :
						  "1 bytes at 4 GiB or above ";
	struct mw_cfg c = mw_dflt;
	struct test_log *log;
	struct mw_fake *w, *w1;

	w = mw_create(test, &mw_dflt);
	log = test_log_case(test, w->f->tp.dev);
	scoped_guard(raw_spinlock_irqsave, &log->lock)
		strscpy(log->dev2, "obmf.mmio.");

	mw_dreq(test, w, sw, sizeof(sw), OBMF_STATUS_SUCCESS, 2, 0x01);
	mw_dreq(test, w, lw, sizeof(lw), OBMF_STATUS_SUCCESS, 2, 0x03);
	mw_dreq(test, w, sw_res, sizeof(sw_res), OBMF_STATUS_SUCCESS, 2, 0x01);
	KUNIT_EXPECT_EQ(test, ev_cnt(w->f->core, OBMF_EV_MMIO_DEVICE_WRITE), 3);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "acknowledged"), 3);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "4 bytes at 0x1234 "),
			1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, lline), 1);
	/* The line of a write whose address a long cannot hold, on any host */
	obmf_report_log(&mw_fdev(w)->adev.dev, OBMF_EV_MMIO_DEVICE_WRITE, 1, -2,
			0x10, NULL, NULL);
	KUNIT_EXPECT_EQ(test,
			test_log_lines(test, log, "2 bytes at 4 GiB or above "),
			1);

	mw_dreq(test, w, sr, sizeof(sr), OBMF_STATUS_INVALID, 2, 0x00);
	mw_dreq(test, w, lr, sizeof(lr), OBMF_STATUS_INVALID, 2, 0x02);
	mw_dreq(test, w, rsv, sizeof(rsv), OBMF_STATUS_INVALID, 2, 0x04);
	/* Writes without data: the address alone, part of it, nothing */
	mw_dreq(test, w, sw, 6, OBMF_STATUS_INVALID, 2, 0x01);
	mw_dreq(test, w, lw, 10, OBMF_STATUS_INVALID, 2, 0x03);
	mw_dreq(test, w, sw, 3, OBMF_STATUS_INVALID, 2, 0x01);
	mw_dreq(test, w, sw, 1, OBMF_STATUS_INVALID, 2, 0x01);
	KUNIT_EXPECT_EQ(test, ev_cnt(w->f->core, OBMF_EV_MMIO_DEVICE_REFUSED),
			7);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "refused"), 7);
	KUNIT_EXPECT_EQ(test, ev_cnt(w->f->core, OBMF_EV_MMIO_DEVICE_WRITE), 3);
	KUNIT_EXPECT_EQ(test, mw_sends(w), 0);

	/* Answer limit 1: a write-only window, its answers without the head */
	c.resp = 1;
	w1 = mw_create(test, &c);
	mw_dreq(test, w1, sw, sizeof(sw), OBMF_STATUS_SUCCESS, 0, 0);
	mw_dreq(test, w1, sr, sizeof(sr), OBMF_STATUS_INVALID, 0, 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(w1->f->core, OBMF_EV_ANSWER_NOT_SENT), 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(w1->f->core, OBMF_EV_MMIO_DEVICE_WRITE),
			1);
	KUNIT_EXPECT_EQ(test, mw_sends(w1), 0);

	/* Control: with no driver, the same write gets the core's busy */
	device_release_driver(&mw_fdev(w)->adev.dev);
	KUNIT_ASSERT_FALSE(test, mw_bound(w));
	mw_dreq(test, w, sw, sizeof(sw), OBMF_STATUS_BUSY, 0, 0);
	KUNIT_EXPECT_EQ(test, ev_cnt(w->f->core, OBMF_EV_MMIO_DEVICE_WRITE), 3);
}

/* Device writes in a flood, past the rate limit of their log line */
#define MW_FLOOD (3 * DEFAULT_RATELIMIT_BURST)

/*
 * A device that floods writes on one window's channel does not silence
 * the bind report of another window: each report has the rate limit of
 * its own call site. The case first waits out the limit's interval, so
 * that earlier cases' lines do not count against the flood: it takes
 * about 5 s.
 */
static void obmf_mmio_test_flood(struct kunit *test)
{
	static const u8 sw[] = { 0x01, 0, 0x34, 0x12, 0, 0, 1 };
	struct mw_cfg c = mw_dflt;
	struct test_log *log;
	struct mw_fake *w;
	int i;

	w = mw_create(test, &mw_dflt);
	log = test_log_case(test, w->f->tp.dev);
	scoped_guard(raw_spinlock_irqsave, &log->lock)
		strscpy(log->dev2, "obmf.mmio.");
	msleep(jiffies_to_msecs(DEFAULT_RATELIMIT_INTERVAL) + 100);
	for (i = 0; i < MW_FLOOD; i++) {
		fake_inject(w->f, 1, 0, sw, sizeof(sw));
		flush_workqueue(w->f->core->wq);
	}
	KUNIT_EXPECT_EQ(test, answers_with(w->f, 1, OBMF_STATUS_SUCCESS),
			MW_FLOOD);
	KUNIT_EXPECT_EQ(test, ev_cnt(w->f->core, OBMF_EV_MMIO_DEVICE_WRITE),
			MW_FLOOD);
	/* At least one burst; fewer than all, whatever the interval holds */
	KUNIT_EXPECT_GE(test, test_log_lines(test, log, "acknowledged"),
			DEFAULT_RATELIMIT_BURST);
	KUNIT_EXPECT_LT(test, test_log_lines(test, log, "acknowledged"),
			MW_FLOOD);

	c.spec = OBMF_MMIO_WINDOW_READY;
	w = mw_create(test, &c);
	KUNIT_EXPECT_EQ(test, ev_cnt(w->f->core, OBMF_EV_MMIO_DISC_NOT_READY),
			1);
	KUNIT_EXPECT_EQ(test, test_log_lines(test, log, "window not ready"), 1);
}

/* The chunks of the window of @w, Short and Long, and its node's mode */
static void mw_chunks(struct kunit *test, struct mw_fake *w, size_t rd,
		      size_t wr, size_t lrd, size_t lwr)
{
	size_t r, wc, lr, lw;
	u32 base, size;
	umode_t mode;

	KUNIT_ASSERT_TRUE(test, obmf_mmio_kunit_window(mw_fdev(w), &base, &size,
						       &r, &wc, &mode));
	KUNIT_ASSERT_TRUE(test,
			  obmf_mmio_kunit_long_chunks(mw_fdev(w), &lr, &lw));
	KUNIT_EXPECT_EQ(test, r, rd);
	KUNIT_EXPECT_EQ(test, wc, wr);
	KUNIT_EXPECT_EQ(test, lr, lrd);
	KUNIT_EXPECT_EQ(test, lw, lwr);
	KUNIT_EXPECT_EQ(test, mode, (rd ? 0400 : 0) | (wr ? 0200 : 0));
}

/* A window of 0x2000 bytes at 0xfffff000, across 4 GiB, as @c declares */
static struct mw_fake *mw_across(struct kunit *test, struct mw_cfg c)
{
	c.base = 0xfffff000;
	c.size = 0x2000;
	return mw_create(test, &c);
}

/* A call of @len bytes at offset @pos of a fresh window across 4 GiB */
static struct mw_fake *mw_long_call(struct kunit *test, bool write, loff_t pos,
				    size_t len)
{
	struct mw_fake *w = mw_across(test, mw_dflt);
	struct obmf_mmio_file *mf = mw_open(test, w);
	u8 buf[3 * MW_C + 5];
	loff_t at = pos;
	size_t i;

	KUNIT_ASSERT_LE(test, len, sizeof(buf));
	for (i = 0; i < len; i++)
		buf[i] = ~mw_byte(pos + i);
	KUNIT_EXPECT_EQ(test, obmf_mmio_kunit_rw(mf, write, buf, len, &at),
			(ssize_t)len);
	KUNIT_EXPECT_EQ(test, at, pos + (loff_t)len);
	mw_expect_data(test, w, buf, 0xfffff000 + pos, len);
	return w;
}

/*
 * A window across 4 GiB: Short transactions below 4 GiB, Long ones from
 * 4 GiB on, none across it, either way; above 4 GiB the split is the
 * same at 8-byte aligned addresses. A request limit that fits a Short
 * transaction but not a Long one turns that direction off on such a
 * window, and with both off the window is refused at probe; the same
 * channel binds a window that ends at 4 GiB, with no Long chunks.
 */
static void obmf_mmio_test_long(struct kunit *test)
{
	struct mw_cfg c = mw_dflt;
	struct obmf_mmio_file *mf;
	struct mw_fake *w;
	u8 b[8] = {};
	loff_t pos;
	int wr;

	for (wr = 0; wr < 2; wr++) {
		w = mw_long_call(test, wr, 0xfe8, MW_C);
		KUNIT_ASSERT_EQ(test, mw_sends(w), 2);
		mw_expect(test, w, 0, wr, 0xffffffe8, 24);
		mw_expect(test, w, 1, wr, SZ_4G, 40);

		w = mw_long_call(test, wr, 0xffd, 16);
		KUNIT_ASSERT_EQ(test, mw_sends(w), 2);
		mw_expect(test, w, 0, wr, 0xfffffffd, 3);
		mw_expect(test, w, 1, wr, SZ_4G, 13);

		w = mw_long_call(test, wr, 0x1003, 3 * MW_C + 5);
		KUNIT_ASSERT_EQ(test, mw_sends(w), 4);
		mw_expect(test, w, 0, wr, SZ_4G + 3, MW_C - 3);
		mw_expect(test, w, 1, wr, SZ_4G + MW_C, MW_C);
		mw_expect(test, w, 2, wr, SZ_4G + 2 * MW_C, MW_C);
		mw_expect(test, w, 3, wr, SZ_4G + 3 * MW_C, 8);
	}
	mw_chunks(test, w, MW_C, MW_C, MW_C, MW_C);

	/* Request limit 12: a Long Write carries 2 bytes, a Short one 6 */
	c.resp = 200;
	c.req = 12;
	w = mw_across(test, c);
	mw_chunks(test, w, MW_C, 6, MW_C, 2);
	mf = mw_open(test, w);
	pos = 0xffd;
	KUNIT_EXPECT_EQ(test, mw_write(mf, b, 8, &pos), 8);
	KUNIT_ASSERT_EQ(test, mw_sends(w), 4);
	mw_expect(test, w, 0, true, 0xfffffffd, 3);
	mw_expect(test, w, 1, true, SZ_4G, 2);
	mw_expect(test, w, 2, true, SZ_4G + 2, 2);
	mw_expect(test, w, 3, true, SZ_4G + 4, 1);

	/* 11: no Long Read (12 bytes), so no reads; a Long Write of 1 */
	c.req = 11;
	w = mw_across(test, c);
	mw_chunks(test, w, 0, 5, 0, 1);
	mf = mw_open(test, w);
	pos = 0xfff;
	KUNIT_EXPECT_EQ(test, mw_read(mf, b, 2, &pos), -EPERM);
	KUNIT_EXPECT_EQ(test, mw_sends(w), 0);
	KUNIT_EXPECT_EQ(test, mw_write(mf, b, 3, &pos), 3);
	KUNIT_ASSERT_EQ(test, mw_sends(w), 3);
	mw_expect(test, w, 0, true, 0xffffffff, 1);
	mw_expect(test, w, 1, true, SZ_4G, 1);
	mw_expect(test, w, 2, true, SZ_4G + 1, 1);

	/* 10: neither, refused at probe */
	c.req = 10;
	c.base = 0xfffff000;
	c.size = 0x2000;
	w = mw_new(test, &c);
	mw_bind(test, w);
	KUNIT_EXPECT_FALSE(test, mw_bound(w));
	KUNIT_EXPECT_EQ(test, mw_sends(w), 0);

	/* Control: the same channel on a window that ends at 4 GiB */
	c.size = 0x1000;
	w = mw_create(test, &c);
	mw_chunks(test, w, MW_C, 4, 0, 0);
	mf = mw_open(test, w);
	pos = 0xffc;
	KUNIT_EXPECT_EQ(test, mw_read(mf, b, 8, &pos), 4);
	KUNIT_ASSERT_EQ(test, mw_sends(w), 1);
	mw_expect(test, w, 0, false, 0xfffffffc, 4);
}

static struct kunit_case obmf_mmio_cases[] = {
	KUNIT_CASE(obmf_mmio_test_bind),
	KUNIT_CASE(obmf_mmio_test_split_read),
	KUNIT_CASE(obmf_mmio_test_split_write),
	KUNIT_CASE(obmf_mmio_test_small_chunk),
	KUNIT_CASE(obmf_mmio_test_limits),
	KUNIT_CASE(obmf_mmio_test_head_forms),
	KUNIT_CASE(obmf_mmio_test_partial),
	KUNIT_CASE(obmf_mmio_test_partial_no_answer),
	KUNIT_CASE(obmf_mmio_test_flush_during_call),
	KUNIT_CASE(obmf_mmio_test_window_end),
	KUNIT_CASE(obmf_mmio_test_node),
	KUNIT_CASE(obmf_mmio_test_unbind_open),
	KUNIT_CASE(obmf_mmio_test_unbind_in_flight),
	KUNIT_CASE(obmf_mmio_test_unplug),
	KUNIT_CASE(obmf_mmio_test_two_openers),
	KUNIT_CASE(obmf_mmio_test_bind_status),
	KUNIT_CASE(obmf_mmio_test_probe_fails),
	KUNIT_CASE(obmf_mmio_test_stop_between),
	KUNIT_CASE(obmf_mmio_test_transport_failed),
	KUNIT_CASE(obmf_mmio_test_device_requests),
	KUNIT_CASE(obmf_mmio_test_flood),
	KUNIT_CASE(obmf_mmio_test_long),
	{}
};

static struct kunit_suite obmf_mmio_suite = {
	.name = "obmf-mmio",
	.suite_init = obmf_test_fn_suite_init,
	.suite_exit = obmf_test_fn_suite_exit,
	.test_cases = obmf_mmio_cases,
};

kunit_test_suite(obmf_mmio_suite);

#endif /* IS_BUILTIN(CONFIG_USB_OBMF_MMIO) */
