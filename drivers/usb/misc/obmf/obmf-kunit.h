/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * What the OBMF-ICP unit tests share; not part of the driver.
 */

#ifndef _OBMF_KUNIT_H
#define _OBMF_KUNIT_H

#include <kunit/test.h>
#include <linux/jhash.h>
#include <linux/spinlock.h>

/*
 * obmf-test.c's parameter sendlog, for the fake transports of the other
 * suites: with it set, such a fake hashes what the host does on it as
 * obmf-test.c's fake does (every send's length and bytes, every start,
 * stop, quiesce and resume, in order, and per channel that channel's
 * sends) and logs the hashes with their counts at the end of its case,
 * in the same lines. It keeps no log of its own, so "unlogged" reads 0.
 */
extern unsigned int obmf_test_sendlog;

enum obmf_test_sl_ev {
	OBMF_TEST_SL_START,
	OBMF_TEST_SL_STOP,
	OBMF_TEST_SL_QUIESCE,
	OBMF_TEST_SL_RESUME,
	OBMF_TEST_SL_SEND,
};

struct obmf_test_sl {
	/* NULL while sendlog is off */
	struct kunit *test;
	/* the hashes and counts below */
	spinlock_t lock;
	u32 hash;
	unsigned int n;
	unsigned int sends;
	u32 ch_hash[U8_MAX + 1];
	unsigned int ch_n[U8_MAX + 1];
};

static inline u32 obmf_test_sl_hash(int ev, const u8 *msg, size_t len, u32 h)
{
	h = jhash_2words(ev, len, h);
	return msg && len ? jhash(msg, len, h) : h;
}

static inline void obmf_test_sl_add(struct obmf_test_sl *sl, int ev,
				    const void *buf, size_t len)
{
	const u8 *msg = buf;
	unsigned long flags;

	if (!sl->test)
		return;
	spin_lock_irqsave(&sl->lock, flags);
	sl->hash = obmf_test_sl_hash(ev, msg, len, sl->hash);
	sl->n++;
	if (ev == OBMF_TEST_SL_SEND && msg && len) {
		sl->sends++;
		sl->ch_hash[*msg] =
			obmf_test_sl_hash(ev, msg, len, sl->ch_hash[*msg]);
		sl->ch_n[*msg]++;
	}
	spin_unlock_irqrestore(&sl->lock, flags);
}

static inline void obmf_test_sl_print(void *data)
{
	struct obmf_test_sl *sl = data;
	int c;

	kunit_info(sl->test,
		   "obmf sendlog: %u acts, 0 unlogged, %u sends, hash %08x\n",
		   sl->n, sl->sends, sl->hash);
	for (c = 0; c <= U8_MAX; c++)
		if (sl->ch_n[c])
			kunit_info(sl->test,
				   "obmf sendlog ch %d: %u sends, hash %08x\n",
				   c, sl->ch_n[c], sl->ch_hash[c]);
}

/*
 * Before the fake's other actions, so that its lines come after every
 * other action of the fake, its unbind included
 */
static inline void obmf_test_sl_init(struct kunit *test,
				     struct obmf_test_sl *sl)
{
	if (!IS_ENABLED(CONFIG_OBMF_KUNIT_TEST) || !obmf_test_sendlog)
		return;
	spin_lock_init(&sl->lock);
	sl->test = test;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, obmf_test_sl_print, sl),
			0);
}

struct attribute_group;

/*
 * The groups the driver core adds to an interface the obmf USB driver
 * binds and removes before its disconnect, for a case that binds a
 * device through the driver core as the USB driver
 */
const struct attribute_group **obmf_usb_kunit_dev_groups(void);

struct obmf_core;

/*
 * @msg as the device's interrupt IN transfer, as the USB transport hands
 * it to @core: for a case on a core of another transport
 */
void obmf_usb_kunit_int_rx(struct kunit *test, struct obmf_core *core,
			   const void *msg, size_t len);

/*
 * obmf_test_warns(test) { ... }: a block whose WARN the case causes on
 * purpose, to check a driver bug's guard. KUnit hides its backtrace and
 * panic_on_warn ignores it; a KUnit older than the suppression API runs
 * the block as it is, and the WARN prints.
 */
#ifdef KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT
#define obmf_test_warns(test) kunit_warning_suppress(test)
#else
#define obmf_test_warns(test) \
	for (int __obmf_w = ((void)(test), 1); __obmf_w; __obmf_w = 0)
#endif

#endif /* _OBMF_KUNIT_H */
