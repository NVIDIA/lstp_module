// SPDX-License-Identifier: GPL-2.0-only
/*
 * OBMF-ICP over USB: channel 0, discovery and channel control
 */

#include <linux/bitfield.h>
#include <linux/build_bug.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/minmax.h>
#include <linux/nls.h>
#include <linux/overflow.h>
#include <linux/slab.h>
#include <linux/sizes.h>
#include <linux/stddef.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "obmf-core.h"
#include "obmf-dialect.h"

#define OBMF_CH0_VERSION_MAJOR 0x01

#define OBMF_DISCOVERY_PASSES 3
#define OBMF_DISCOVERY_MS 30000
#define OBMF_CONFIG_MAX SZ_32K
#define OBMF_CONFIG_TOTAL SZ_256K

int obmf_ctrl_read(struct obmf_core *core, u32 addr, void *buf, size_t len)
{
	struct obmf_mmio_short_read_req req = {};
	size_t off, n;
	int ret;

	for (off = 0; off < len; off += n) {
		n = min(len - off, core->ch0_chunk);
		req.address = cpu_to_le32(addr + off);
		req.read_length = cpu_to_le16(n);
		ret = obmf_ch_request(core->ch0, OBMF_MMIO_SHORT_READ, &req,
				      sizeof(req), buf + off, n, NULL, 0);
		if (ret)
			return ret;
	}
	return 0;
}

int obmf_ctrl_write(struct obmf_core *core, u32 addr, const void *buf,
		    size_t len)
{
	struct obmf_mmio_short_write_req *req __free(kfree) =
		kmalloc_flex(*req, data, len);

	if (!req)
		return -ENOMEM;
	req->reserved = 0;
	req->address = cpu_to_le32(addr);
	memcpy(req->data, buf, len);
	return obmf_ch_request(core->ch0, OBMF_MMIO_SHORT_WRITE, req,
			       struct_size(req, data, len), NULL, 0, NULL, 0);
}

/*
 * A name is taken if it is valid UTF-8 without control characters, up to
 * its first NUL; anything else gives no name.
 */
void obmf_copy_name(char *dst, const u8 *src, size_t n)
{
	size_t i, len;
	unicode_t c;
	int k;

	len = strnlen((const char *)src, n);
	for (i = 0; i < len; i += k) {
		k = utf8_to_utf32(src + i, len - i, &c);
		if (k < 0 || c < 0x20 || c == 0x7f)
			goto bad;
	}
	memcpy(dst, src, len);
	dst[len] = '\0';
	return;
bad:
	dst[0] = '\0';
}

/* Shortest request and response payload a channel type needs */
static size_t obmf_type_head(u8 type)
{
	switch (type) {
	case OBMF_TYPE_SERIAL:
		/* OBMF-ICP 1.0.0, 5.5, Tables 22 and 23 */
		return 3;
	case OBMF_TYPE_I2C_CONTROLLER:
		/* OBMF-ICP 1.0.0, 5.6, Tables 26 and 28 */
		return 4;
	}
	return 1;
}

/*
 * OBMF-ICP 1.0.0, 5.4, Tables 18 and 19: a Get of N lines takes 1 + 2N
 * payload bytes each way, a Set 1 + 2N out. Outputs are not read: Table
 * 17 names "Read on OUT" an invalid operation.
 */
static void obmf_gpio_quirks(struct obmf_channel_info *info)
{
	info->quirks.gpio_per_get =
		(min(info->max_req, info->max_resp) - 1) / 2;
	info->quirks.gpio_per_set = (info->max_req - 1) / 2;
}

static bool obmf_overlaps(struct obmf_channel **found, int nr, u32 off,
			  size_t len)
{
	struct obmf_channel *ch;
	int i;

	for (i = 1; i < nr; i++) {
		ch = found[i];
		if (ch &&
		    off < ch->hdr_off + OBMF_CH_HDR_LEN + ch->info.config_len &&
		    ch->hdr_off < off + len)
			return true;
	}
	return false;
}

/**
 * obmf_ch_switched - whether the host switches a channel on and off
 * @core: the device
 * @type: its CHANNEL_TYPE
 * @role: its DEVICE_ROLE
 *
 * OBMF-ICP 1.0.0, 4.3 step 2a: "the OBMF-ICP Host enables the necessary
 * OBMF-ICP Device channels discovered with the Consumer role", those a
 * function driver of the host serves. The device switches on the others.
 *
 * Return: true for such a channel.
 */
bool obmf_ch_switched(const struct obmf_core *core, u8 type, u8 role)
{
	const struct obmf_dialect *dialect = obmf_dialect(core);
	bool consumed = role == OBMF_ROLE_CONSUMER;

	if (dialect && dialect->ch_reg)
		return false;
	return consumed && obmf_fdev_serves(type, role);
}

/*
 * Whether the host switches @ch now: a channel obmf_ch_switched() names,
 * unless discovery or a switch found the device switching it itself.
 * Read without the channel's ctl_lock: a stale value is harmless, as a
 * switch reads RUNTIME_CONFIG_SUPPORTED again under that lock before it
 * writes, a memory device host orders its switches and its channel
 * resets under its own lock, and a lost answer during a reset joins that
 * reset. The switch-off of the publish or of the unbind meeting a channel
 * reset ends as a switch-off followed by that reset, an order the lock
 * allows anyway.
 */
bool obmf_ch_host_switched(const struct obmf_channel *ch)
{
	return obmf_ch_switched(ch->core, ch->info.type, ch->info.role) &&
	       !READ_ONCE(ch->dev_switched);
}

/*
 * A register of @len bytes, 1 or 2, little endian: CHANNEL_STATUS and
 * CHANNEL_CONTROL are 1 byte in the 1.0.0 layout, 2 in Errata 1, as is
 * CONFIG_STATUS
 */
static u16 obmf_reg_get(const u8 *p, size_t len)
{
	return len == 2 ? get_unaligned_le16(p) : *p;
}

/*
 * Why the channel cannot be used: not enabled, or CONFIGURATION_VALID
 * clear (OBMF-ICP 1.0.0, 5.15, Table 65); NULL if it can. A channel the
 * host switches on once its driver publishes needs only a valid
 * configuration. The enable is CHANNEL_ENABLE in the 1.0.0 layout. In
 * Errata 1 (3 Dec 2026), Issue 7, Table 65, CHANNEL_ENABLE is a latch an apply
 * takes, and the enable is CHANNEL_ENABLED, "Updated when a configuration
 * is applied with APPLY_CONFIGURATION and when the persistent
 * configuration is loaded at reset"; and the host switches a channel only
 * where RUNTIME_CONFIG_SUPPORTED is 1 (5.15, runtime step 5), so one
 * whose RUNTIME_CONFIG_SUPPORTED is 0 needs CHANNEL_ENABLED as any other.
 */
static const char *obmf_ch_unusable(const struct obmf_core *core,
				    const struct obmf_ch_prefix *p, u16 status,
				    u16 control)
{
	bool host = obmf_ch_switched(core, p->channel_type, p->device_role);
	bool valid = status & OBMF_CH_STATUS_CONFIG_VALID;
	bool on;

	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		on = control & OBMF_CH_CONTROL_ENABLE || host;
	else
		on = status & OBMF_CH_STATUS_ENABLED ||
		     (host && status & OBMF_CH_STATUS_RUNTIME_SUPPORTED);

	if (!on && !valid)
		return "not enabled, configuration not valid";
	if (!on)
		return "not enabled";
	if (!valid)
		return "configuration not valid";
	return NULL;
}

/*
 * Errata 1 (3 Dec 2026), 5.15, runtime step 2a: with RUNTIME_CONFIG_SUPPORTED 0
 * "configuration writes and apply requests for that channel are
 * ignored": the device switches a channel the host would switch, as when
 * a switch reads it so later (obmf_ch_set_dev_switched()), until a
 * channel reset the device confirms shows it available. Logged here, at
 * bind, and not again for the channel.
 */
static void obmf_discover_dev_switched(struct obmf_channel *ch)
{
	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0) ||
	    ch->status & OBMF_CH_STATUS_RUNTIME_SUPPORTED ||
	    !obmf_ch_switched(ch->core, ch->info.type, ch->info.role))
		return;
	ch->dev_switched = true;
	ch->dev_told = true;
	obmf_ch_count(ch, OBMF_CH_DEVICE_SWITCHED);
	obmf_bind_warn(ch->core,
		       "channel %d: runtime configuration not available\n",
		       ch->info.number);
}

static int obmf_discover_channel(struct obmf_core *core,
				 struct obmf_channel **found, int nr, u32 off,
				 u32 hdr_end, size_t *total)
{
	const struct obmf_dialect *dialect = obmf_dialect(core);
	struct device *dev = core->dev;
	u8 h[OBMF_CH_HDR_LEN];
	const struct obmf_ch_prefix *p = (const void *)h;
	size_t cfg, head, max_req, max_resp, req, resp, rx_hdr, rx_cap;
	size_t dreq_cap;
	u16 status, control;
	const char *why;
	u32 end;
	int ret;

	ret = obmf_ctrl_read(core, off, h, sizeof(h));
	if (ret)
		return ret;

	/* CHANNEL_STATUS and CHANNEL_CONTROL, each by its own width */
	status = obmf_reg_get(h + OBMF_CH_STATUS, OBMF_CH_STATUS_LEN);
	control = obmf_reg_get(h + OBMF_CH_CONTROL, OBMF_CH_CONTROL_LEN);
	cfg = get_unaligned_le32(h + OBMF_CH_CONFIG_SIZE);
	max_req = get_unaligned_le16(h + OBMF_CH_MAX_REQUEST);
	max_resp = get_unaligned_le16(h + OBMF_CH_MAX_RESPONSE);
	head = obmf_type_head(p->channel_type);

	if (p->channel_number != nr) {
		obmf_bind_warn(core,
			       "channel %d: header gives number %u, ignored\n",
			       nr, p->channel_number);
		return 0;
	}
	if (off < hdr_end || cfg > OBMF_CONFIG_MAX ||
	    check_add_overflow(off, sizeof(h) + cfg, &end) ||
	    *total + cfg > OBMF_CONFIG_TOTAL ||
	    obmf_overlaps(found, nr, off, sizeof(h) + cfg)) {
		obmf_bind_warn(core, "channel %d: bad layout at %#x, ignored\n",
			       nr, off);
		return 0;
	}
	/*
	 * A limit counts OBMF_LIMIT_HDR bytes beyond the payload: send a
	 * payload of at most the limit less those, and take one of up to the
	 * limit plus those: the limit itself under Errata 1 (3 Dec 2026), a
	 * header more under 1.0.0, whose text does not say what a limit counts.
	 */
	if (max_req < OBMF_LIMIT_HDR + head ||
	    max_resp < OBMF_LIMIT_HDR + head) {
		obmf_bind_warn(core,
			       "channel %d: limits %zu/%zu too small, ignored\n",
			       nr, max_req, max_resp);
		return 0;
	}
	why = obmf_ch_unusable(core, p, status, control);
	if (why) {
		obmf_bind_warn(core, "channel %d: %s, ignored\n", nr, why);
		return 0;
	}

	/*
	 * Table 65 names each limit by message kind: the request limit
	 * bounds the device's requests too, the response limit the host's
	 * answers too
	 */
	req = max_req - OBMF_LIMIT_HDR;
	resp = max_resp - OBMF_LIMIT_HDR;
	rx_hdr = OBMF_LIMIT_HDR;
	if (dialect && dialect->decode)
		rx_hdr = OBMF_HDR_LEN;
	rx_cap = max_resp + rx_hdr;
	dreq_cap = max_req + rx_hdr;
	struct obmf_channel *ch __free(obmf_ch) =
		obmf_ch_alloc(core, nr, req, resp, rx_cap, dreq_cap);
	if (!ch)
		return -ENOMEM;
	ch->info.type = p->channel_type;
	ch->info.role = p->device_role;
	obmf_copy_name(ch->info.name, p->channel_name, sizeof(p->channel_name));
	ch->hdr_off = off;
	ch->status = status;
	ch->control = control;
	ch->info.specific_status = h[OBMF_CH_SPECIFIC_STATUS];
	/*
	 * In Errata 1 (3 Dec 2026) CHANNEL_ENABLE is a latch an apply consumes,
	 * and CHANNEL_ENABLED says whether the channel is on (Issue 7,
	 * Table 65)
	 */
	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		ch->may_be_on = control & OBMF_CH_CONTROL_ENABLE;
	else
		ch->may_be_on = status & OBMF_CH_STATUS_ENABLED;
	obmf_discover_dev_switched(ch);

	if (cfg) {
		ch->config = kmalloc(cfg, GFP_KERNEL);
		if (!ch->config)
			return -ENOMEM;
		ret = obmf_ctrl_read(core, off + sizeof(h), ch->config, cfg);
		if (ret)
			return ret;
	}
	ch->info.config = ch->config;
	ch->info.config_len = cfg;
	*total += cfg;
	if (ch->info.type == OBMF_TYPE_GPIO)
		obmf_gpio_quirks(&ch->info);

	if (ch->info.max_req < req || ch->info.max_resp < resp)
		dev_dbg(dev,
			"channel %d: limits cut to %zu/%zu by the transport\n",
			nr, ch->info.max_req, ch->info.max_resp);
	dev_dbg(dev,
		"channel %d: type %#x role %u name '%s' status %#x control %#x limits %zu/%zu config %zu\n",
		nr, ch->info.type, ch->info.role, ch->info.name, ch->status,
		ch->control, ch->info.max_req, ch->info.max_resp, cfg);
	found[nr] = no_free_ptr(ch);
	return 0;
}

/*
 * Whether channel 0's registers before the table read the same twice, the
 * pass's channels read in between. In Errata 1 (3 Dec 2026), Issue 6, Table 64,
 * CONFIG_CONTROL holds the apply and lock options of another party, and
 * CONFIG_STATUS bits change at its apply and its commit: those are not
 * compared, but MANUF_CONFIG_LOCK_SUPPORTED and MANUF_CONFIG_LOCKED, which
 * the host keeps.
 */
static bool obmf_ch0_same(const u8 *a, const u8 *b)
{
	const u16 kept = OBMF_CH0_STATUS_LOCK_SUPPORTED |
			 OBMF_CH0_STATUS_MANUF_LOCKED;
	u16 st_a, st_b;

	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		return !memcmp(a, b, OBMF_CH0_TABLE);
	st_a = obmf_reg_get(a + OBMF_CH0_CONFIG_STATUS,
			    OBMF_CH0_CONFIG_STATUS_LEN);
	st_b = obmf_reg_get(b + OBMF_CH0_CONFIG_STATUS,
			    OBMF_CH0_CONFIG_STATUS_LEN);
	return !memcmp(a, b, OBMF_CH0_CONFIG_STATUS) &&
	       !((st_a ^ st_b) & kept) &&
	       !memcmp(a + OBMF_CH0_VENDOR_CONFIG, b + OBMF_CH0_VENDOR_CONFIG,
		       OBMF_CH0_TABLE - OBMF_CH0_VENDOR_CONFIG);
}

static int obmf_discover_pass(struct obmf_core *core,
			      struct obmf_channel **found)
{
	/* Channel 0's registers before the table */
	u8 dh[OBMF_CH0_TABLE], again[OBMF_CH0_TABLE];
	const struct obmf_ch0_prefix *p = (const void *)dh;
	size_t total = 0;
	u32 hdr_end;
	int n, i, ret;

	ret = obmf_ctrl_read(core, 0, dh, sizeof(dh));
	if (ret)
		return ret;
	if (p->version_major_bcd != OBMF_CH0_VERSION_MAJOR) {
		dev_err(core->dev, "unsupported OBMF-ICP version %x.%x\n",
			p->version_major_bcd, p->version_minor_bcd);
		return -ENODEV;
	}

	n = p->num_of_channels;
	__le32 *offs __free(kfree) = kzalloc_objs(*offs, n, GFP_KERNEL);
	if (!offs)
		return -ENOMEM;
	hdr_end = OBMF_CH0_TABLE + n * sizeof(*offs);
	ret = obmf_ctrl_read(core, OBMF_CH0_TABLE, offs, n * sizeof(*offs));
	if (ret)
		return ret;
	for (i = 1; i <= n; i++) {
		if (!offs[i - 1])
			continue;
		ret = obmf_discover_channel(core, found, i,
					    le32_to_cpu(offs[i - 1]), hdr_end,
					    &total);
		if (ret)
			return ret;
	}

	ret = obmf_ctrl_read(core, 0, again, sizeof(again));
	if (ret)
		return ret;
	if (!obmf_ch0_same(dh, again))
		return -EAGAIN;

	core->version_major = p->version_major_bcd;
	core->version_minor = p->version_minor_bcd;
	core->vendor_id = le16_to_cpu(p->vendor_id);
	core->device_id = le16_to_cpu(p->device_id);
	obmf_copy_name(core->device_name, p->device_name,
		       sizeof(p->device_name));
	/*
	 * Errata 1 (3 Dec 2026), Issue 6: whether the device can lock its
	 * configuration, and whether it has; kept by the Errata 1 build only,
	 * as the 1.0.0 build does not use them
	 */
	if (!IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0)) {
		u16 st = obmf_reg_get(dh + OBMF_CH0_CONFIG_STATUS,
				      OBMF_CH0_CONFIG_STATUS_LEN);

		core->lock_supported = st & OBMF_CH0_STATUS_LOCK_SUPPORTED;
		core->manuf_locked = st & OBMF_CH0_STATUS_MANUF_LOCKED;
	}
	dev_dbg(core->dev,
		"OBMF-ICP %x.%x device %04x:%04x '%s', %d channels\n",
		core->version_major, core->version_minor, core->vendor_id,
		core->device_id, core->device_name, n);
	return 0;
}

/*
 * Before the binding's first pass and before another pass, wait until a
 * response timeout passes without a response arriving late or for an
 * unknown channel, or a device request before the table: what the device
 * still sends for an earlier binding, or for a pass discarded, is read
 * and dropped, counted, meanwhile, and its device requests kept for their
 * answers. An unbind or a suspend ends the wait at once.
 */
static void obmf_discover_settle(struct obmf_core *core, unsigned long deadline)
{
	atomic_long_t *late = &core->ch0->cnt[OBMF_CH_RX_LATE];
	atomic_long_t *stray = &core->cnt[OBMF_IF_RX_NO_CHANNEL];
	atomic_long_t *early = &core->cnt[OBMF_IF_RX_EARLY];
	long seen;

	do {
		seen = atomic_long_read(late) + atomic_long_read(stray) +
		       atomic_long_read(early);
		wait_event_timeout(core->state_wq, !obmf_core_discovering(core),
				   msecs_to_jiffies(OBMF_DEFAULT_TIMEOUT_MS));
	} while (seen != atomic_long_read(late) + atomic_long_read(stray) +
				 atomic_long_read(early) &&
		 obmf_core_discovering(core) && time_before(jiffies, deadline));
}

/*
 * OBMF-ICP 1.0.0, 5.15, Table 65: a channel whose HEALTH_STATUS is 3
 * (not ready) or 15 (channel error), or that sets CHANNEL_ERROR_INDICATOR,
 * still binds; once per bind, after the pass that is kept.
 */
#define OBMF_CH_HEALTH_NOT_READY 3
#define OBMF_CH_HEALTH_ERROR 15

static void obmf_discover_health(struct obmf_core *core)
{
	struct obmf_channel *ch;
	u8 health;
	bool ind;
	int i;

	for (i = 1; i < OBMF_NR_CHANNELS; i++) {
		ch = core->chans[i];
		if (!ch)
			continue;
		health = FIELD_GET(OBMF_CH_STATUS_HEALTH, ch->status);
		ind = ch->status & OBMF_CH_STATUS_ERROR;
		if (health == OBMF_CH_HEALTH_NOT_READY ||
		    health == OBMF_CH_HEALTH_ERROR || ind)
			obmf_report_bounded(core, core->dev, OBMF_EV_CH_HEALTH,
					    i, health, ind);
	}
}

/*
 * A reply left from an earlier binding fails a read's checks; a device
 * header that changed, or a timeout the device reports, means the device
 * was still settling. Such a pass is discarded and run again. A read with
 * no answer holds channel 0, as the device may still answer it, so no
 * pass follows it (obmf_slot_wait_late()).
 */
static bool obmf_discover_again(int ret)
{
	return ret == -ETIME || ret == -EPROTO || ret == -EAGAIN;
}

/*
 * @first: the binding's first discovery: it drains first, and the bind
 * reports its -ETIMEDOUT, or waits for the late answer to a read that
 * got none and runs it again
 */
int obmf_ctrl_discover(struct obmf_core *core, bool first)
{
	const struct obmf_dialect *dialect = obmf_dialect(core);
	unsigned long deadline = jiffies + msecs_to_jiffies(OBMF_DISCOVERY_MS);
	struct obmf_channel **found __free(kfree) =
		kzalloc_objs(*found, OBMF_NR_CHANNELS, GFP_KERNEL);
	int pass, i, ret = 0;

	if (!found)
		return -ENOMEM;

	for (pass = 0; pass < OBMF_DISCOVERY_PASSES; pass++) {
		bool last = pass == OBMF_DISCOVERY_PASSES - 1;

		if (pass || first)
			obmf_discover_settle(core, deadline);
		if (dialect && dialect->discover)
			ret = obmf_dialect_discover(core, found, last);
		else
			ret = obmf_discover_pass(core, found);
		if (!ret) {
			memcpy(core->chans, found,
			       OBMF_NR_CHANNELS * sizeof(*found));
			break;
		}
		for (i = 0; i < OBMF_NR_CHANNELS; i++) {
			obmf_ch_free(found[i]);
			found[i] = NULL;
		}
		if (!obmf_discover_again(ret) || !obmf_core_discovering(core))
			break;
		dev_dbg(core->dev, "discovery pass %d failed: %pe, again\n",
			pass + 1, ERR_PTR(ret));
		if (time_after(jiffies, deadline)) {
			ret = -ETIMEDOUT;
			break;
		}
	}

	if (ret && !obmf_core_discovering(core)) {
		dev_dbg(core->dev, "discovery stopped: %pe\n", ERR_PTR(ret));
	} else if (ret == -EAGAIN) {
		dev_err(core->dev, "channel 0 changed during discovery\n");
		ret = -EIO;
	} else if (ret == -ETIMEDOUT && first) {
		dev_dbg(core->dev, "discovery: no response\n");
	} else if (ret) {
		dev_err(core->dev, "discovery failed%s: %pe\n",
			obmf_core_layout(core), ERR_PTR(ret));
	} else {
		obmf_discover_health(core);
	}
	return ret;
}

/* The address of @ch's header register @reg in the channel 0 space */
u32 obmf_ch_reg_addr(const struct obmf_channel *ch, enum obmf_ch_reg reg)
{
	static const u8 off[OBMF_CH_REG_NR] = {
		[OBMF_CH_REG_STATUS] = OBMF_CH_STATUS,
		[OBMF_CH_REG_CONTROL] = OBMF_CH_CONTROL,
		[OBMF_CH_REG_SPECIFIC_STATUS] = OBMF_CH_SPECIFIC_STATUS,
		[OBMF_CH_REG_SPECIFIC_CONTROL] = OBMF_CH_SPECIFIC_CONTROL,
	};

	return ch->hdr_off + off[reg];
}

/*
 * A switch refused while another party's configuration change is pending
 * checks the device again OBMF_APPLY_DEFER_MS later when its caller
 * retries, then twice as late each time, up to OBMF_APPLY_DEFER_MAX_MS; a
 * retrying call before then is refused without a check. A deferral
 * still in force logs a line at most every OBMF_APPLY_TELL_MS.
 */
#define OBMF_APPLY_DEFER_MS 200
#define OBMF_APPLY_DEFER_MAX_MS 10000
#define OBMF_APPLY_TELL_MS 60000

/*
 * Errata 1 (3 Dec 2026), Issue 7, Table 65: bits of CHANNEL_CONTROL that leave
 * no room for an apply of the host's own: CHANNEL_ENABLE and
 * RUNTIME_CONFIG_DISABLE, options of an apply another party prepares,
 * which the host's apply would take; MANUF_CONFIG_LOCK_REQUEST, a lock
 * selection, which locks the configuration applied last; CHANNEL_RESET
 * and APPLY_CONFIGURATION, an action in progress. CLEAR_CHANNEL_ERROR
 * may stay set while the error lasts, and is not one.
 */
#define OBMF_CH_CONTROL_BUSY                                \
	(OBMF_CH_CONTROL_ENABLE | OBMF_CH_CONTROL_RESET |   \
	 OBMF_CH_CONTROL_APPLY | OBMF_CH_CONTROL_LOCK_REQ | \
	 OBMF_CH_CONTROL_RUNTIME_DISABLE)

/*
 * Issue 6, CONFIG_CONTROL: MANUF_PERSIST_ON_APPLY, which any channel's
 * apply takes; channel 0's apply, lock selection and global commit in
 * progress. Its RUNTIME_CONFIG_DISABLE is taken by channel 0's apply only.
 */
#define OBMF_CH0_CONTROL_BUSY                                         \
	(OBMF_CH0_CONTROL_PERSIST_ON_APPLY | OBMF_CH0_CONTROL_APPLY | \
	 OBMF_CH0_CONTROL_LOCK_REQ | OBMF_CH0_CONTROL_LOCK_COMMIT)

static int obmf_ch_ctl_write(struct obmf_channel *ch, u8 bits)
{
	struct obmf_core *core = ch->core;
	u8 val[OBMF_CH_CONTROL_LEN] = { bits };

	guard(mutex)(&core->ch0_lock);
	return obmf_ctrl_write(core, obmf_ch_reg_addr(ch, OBMF_CH_REG_CONTROL),
			       val, sizeof(val));
}

/*
 * A refusal, counted in @cnt: the episode begins, or its next check moves
 * out. One for the host's own channel reset or apply not seen done
 * (obmf_ch_apply()), whose failure its caller was told, is counted apart
 * and logs nothing, and one of another party's change that follows it
 * begins anew.
 */
static void obmf_ch_defer(struct obmf_channel *ch, bool once,
			  enum obmf_ch_counter cnt)
{
	struct device *dev = ch->core->dev;
	int nr = ch->info.number;
	unsigned long now = jiffies, tell;
	bool own = cnt != OBMF_CH_SWITCH_DEFERRED;
	bool first = !ch->deferring || (ch->defer_own && !own);

	lockdep_assert_held(&ch->ctl_lock);
	obmf_ch_count(ch, cnt);
	if (first) {
		ch->deferring = true;
		ch->defer_own = own;
		ch->defer_ms = OBMF_APPLY_DEFER_MS;
		ch->defer_since = now;
		ch->defer_told = now;
		ch->defer_checks = 0;
	} else {
		ch->defer_ms = min(2 * ch->defer_ms, OBMF_APPLY_DEFER_MAX_MS);
	}
	ch->defer_checks++;
	ch->defer_next = now + msecs_to_jiffies(ch->defer_ms);
	tell = ch->defer_told + msecs_to_jiffies(OBMF_APPLY_TELL_MS);
	if (once || ch->defer_own) {
		/* the caller logs the refusal itself, or the reset did */
	} else if (first) {
		dev_info(dev,
			 "channel %d: switch deferred, other party's change\n",
			 nr);
	} else if (time_after_eq(now, tell)) {
		ch->defer_told = now;
		dev_info(dev,
			 "channel %d: still deferred after %lu s, %lu checks\n",
			 nr, (now - ch->defer_since) / HZ, ch->defer_checks);
	}
}

static enum obmf_apply obmf_apply_failed(int ret, int *err)
{
	*err = ret;
	return ret == -EAGAIN ? OBMF_APPLY_SUSPENDED : OBMF_APPLY_FAILED;
}

/* The 1.0.0 layout: CHANNEL_ENABLE is a level, written alone */
static enum obmf_apply obmf_ch_apply_v100(struct obmf_channel *ch, bool on,
					  int *err)
{
	int ret;

	if (on)
		WRITE_ONCE(ch->may_be_on, true);
	ret = obmf_ch_ctl_write(ch, on ? OBMF_CH_CONTROL_ENABLE : 0);
	if (ret)
		return obmf_apply_failed(ret, err);
	if (!on)
		WRITE_ONCE(ch->may_be_on, false);
	return OBMF_APPLY_WRITTEN;
}

/*
 * Whether another party's configuration change is pending (Errata 1,
 * Issue 6 and 7): in CHANNEL_CONTROL @ctl, and on a device that can lock
 * its configuration and has not, in CONFIG_CONTROL, read here
 */
static int obmf_ch_busy(struct obmf_channel *ch, u16 ctl, bool *busy)
{
	struct obmf_core *core = ch->core;
	u8 cc[2];
	int ret;

	BUILD_BUG_ON(!IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0) &&
		     sizeof(cc) != OBMF_CH0_CONFIG_CONTROL_LEN);
	*busy = ctl & OBMF_CH_CONTROL_BUSY;
	if (*busy || !core->lock_supported || core->manuf_locked)
		return 0;
	ret = obmf_ctrl_read(core, OBMF_CH0_CONFIG_CONTROL, cc, sizeof(cc));
	if (ret)
		return ret;
	*busy = get_unaligned_le16(cc) & OBMF_CH0_CONTROL_BUSY;
	return 0;
}

/*
 * Errata 1 (3 Dec 2026), 5.15 runtime step 2a: with RUNTIME_CONFIG_SUPPORTED 0
 * "configuration writes and apply requests for that channel are
 * ignored", so the device switches it: @dev true from a switch's read or
 * a channel reset's, false only from a channel reset the device
 * confirmed, whose read shows the runtime configuration available again
 * (as discovery would find it). Logged once while the channel exists,
 * discovery's line included (obmf_discover_dev_switched()). Under the
 * channel's ctl_lock.
 */
void obmf_ch_set_dev_switched(struct obmf_channel *ch, bool dev)
{
	lockdep_assert_held(&ch->ctl_lock);
	if (dev == ch->dev_switched)
		return;
	WRITE_ONCE(ch->dev_switched, dev);
	if (!dev)
		return;
	ch->deferring = false;
	obmf_ch_count(ch, OBMF_CH_DEVICE_SWITCHED);
	if (ch->dev_told)
		return;
	ch->dev_told = true;
	dev_warn(ch->core->dev,
		 "channel %d: runtime configuration not available\n",
		 ch->info.number);
}

/*
 * Switches a channel the host switches (obmf_ch_host_switched()) on or
 * off. Under the channel's ctl_lock, in order with its other switches and
 * its CHANNEL_RESET write; the write under the core's ch0_lock. The
 * record of the switch: set before an on, answered or not; cleared once
 * the device is seen off.
 *
 * In the 1.0.0 layout one write of the whole register: CHANNEL_ENABLE,
 * the bytes above it 0, as the other bits request an action when written
 * 1 (Table 65).
 *
 * In Errata 1 (3 Dec 2026), Issue 7, Table 65, CHANNEL_ENABLE is a latch that
 * an apply takes: "The apply uses the values of CHANNEL_ENABLE and
 * RUNTIME_CONFIG_DISABLE that are set when this bit is written", and its
 * result is CHANNEL_ENABLED. One read of CHANNEL_STATUS and
 * CHANNEL_CONTROL first. With RUNTIME_CONFIG_SUPPORTED 0 the host may not
 * switch the channel: from then on the device switches it, nothing is
 * written, and the record is the device's CHANNEL_ENABLED. With another
 * party's change pending (obmf_ch_busy()) nothing is written and the
 * switch is deferred; @once, a caller that does not retry, checks the
 * device whatever the interval and logs nothing of the episode itself.
 * After a channel reset of the host's own that was not seen done
 * (@ch->own_reset), CHANNEL_RESET still read 1 is that reset's: the
 * switch is put off the same way, logged by no one, as the reset was
 * reported, until a read shows it done or cleared. After an apply of the
 * host's own that was not seen complete (@ch->own_apply: its write or
 * poll failed, and its caller was told), APPLY_CONFIGURATION still read
 * 1 is that apply's, with the CHANNEL_ENABLE it latched, and is waited
 * for in the same way.
 * Else CHANNEL_ENABLE with APPLY_CONFIGURATION in one write, then reads
 * of CHANNEL_CONTROL until APPLY_CONFIGURATION clears, within
 * OBMF_CH_RESET_MS, then CHANNEL_STATUS: the switch is taken when
 * CHANNEL_ENABLED is @on. At most five channel 0 exchanges, each bounded
 * by its own wait, and the poll.
 *
 * Sets *@err: 0 written or demoted; -EAGAIN deferred, put off for the
 * host's own reset or apply, or suspended; -EIO not taken; the errno of the
 * exchange that failed.
 */
enum obmf_apply obmf_ch_apply(struct obmf_channel *ch, bool on, bool once,
			      int *err)
{
	struct obmf_core *core = ch->core;
	u8 regs[OBMF_CH_STATUS_LEN + OBMF_CH_CONTROL_LEN], st[2], ctl[2];
	unsigned int gen;
	u16 status, control, own;
	bool busy;
	int ret;
	u8 bits;

	BUILD_BUG_ON(!IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0) &&
		     (sizeof(st) != OBMF_CH_STATUS_LEN ||
		      sizeof(ctl) != OBMF_CH_CONTROL_LEN));
	guard(mutex)(&ch->ctl_lock);
	*err = 0;
	if (IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0))
		return obmf_ch_apply_v100(ch, on, err);
	if (ch->dev_switched)
		return OBMF_APPLY_DEMOTED;
	/*
	 * A resume ends the episode, before the interval is looked at: the
	 * device may have changed while suspended, so it is checked now
	 */
	gen = READ_ONCE(core->resume_gen);
	if (gen != ch->defer_gen) {
		ch->defer_gen = gen;
		ch->deferring = false;
		ch->defer_next = jiffies;
	}
	if (!once && ch->deferring && time_before(jiffies, ch->defer_next)) {
		*err = -EAGAIN;
		return ch->defer_own ? OBMF_APPLY_OWN : OBMF_APPLY_DEFERRED;
	}

	ret = obmf_ctrl_read(core, obmf_ch_reg_addr(ch, OBMF_CH_REG_STATUS),
			     regs, sizeof(regs));
	if (ret)
		return obmf_apply_failed(ret, err);
	status = obmf_reg_get(regs, OBMF_CH_STATUS_LEN);
	control = obmf_reg_get(regs + OBMF_CH_STATUS_LEN, OBMF_CH_CONTROL_LEN);
	/* The host's own reset is done, or no longer pending */
	if (ch->own_reset && (status & OBMF_CH_STATUS_RESET_DONE ||
			      !(control & OBMF_CH_CONTROL_RESET)))
		ch->own_reset = false;
	/* The host's own apply is complete, or was never taken */
	if (ch->own_apply && !(control & OBMF_CH_CONTROL_APPLY))
		ch->own_apply = 0;
	if (ch->defer_own && !ch->own_reset && !ch->own_apply)
		ch->deferring = false;
	if (!(status & OBMF_CH_STATUS_RUNTIME_SUPPORTED)) {
		WRITE_ONCE(ch->may_be_on, status & OBMF_CH_STATUS_ENABLED);
		obmf_ch_set_dev_switched(ch, true);
		return OBMF_APPLY_DEMOTED;
	}
	/* An action of the host's own pending, and nothing else latched */
	own = (ch->own_reset ? OBMF_CH_CONTROL_RESET : 0) | ch->own_apply;
	if (control & own & (OBMF_CH_CONTROL_RESET | OBMF_CH_CONTROL_APPLY) &&
	    !(control & OBMF_CH_CONTROL_BUSY & ~own)) {
		obmf_ch_defer(ch, once,
			      control & own & OBMF_CH_CONTROL_RESET ?
				      OBMF_CH_OWN_RESET_PENDING :
				      OBMF_CH_OWN_APPLY_PENDING);
		*err = -EAGAIN;
		return OBMF_APPLY_OWN;
	}
	ret = obmf_ch_busy(ch, control, &busy);
	if (ret)
		return obmf_apply_failed(ret, err);
	if (busy) {
		obmf_ch_defer(ch, once, OBMF_CH_SWITCH_DEFERRED);
		*err = -EAGAIN;
		return OBMF_APPLY_DEFERRED;
	}
	/* Nothing pending: the episode ends, whatever the write's result */
	ch->deferring = false;

	if (on)
		WRITE_ONCE(ch->may_be_on, true);
	bits = (on ? OBMF_CH_CONTROL_ENABLE : 0) | OBMF_CH_CONTROL_APPLY;
	ret = obmf_ch_ctl_write(ch, bits);
	/*
	 * An apply the device may have taken, until a read shows it
	 * complete: answered, malformed answer included, its answer lost, or
	 * its transfer failed. -EIO also stands for a submit refused and for
	 * an Invalid or Permanent Error answer, marked all the same; -ETIME,
	 * the device's own timeout, and its other refusals are not marked.
	 */
	if (!ret || ret == -EPROTO || ret == -ETIMEDOUT || ret == -EIO)
		ch->own_apply = bits;
	if (ret)
		return obmf_apply_failed(ret, err);
	/* "The bit self-clears when the apply completes" (5.15, step 3) */
	*err = read_poll_timeout(obmf_ctrl_read, ret,
				 ret || !(ctl[0] & OBMF_CH_CONTROL_APPLY),
				 OBMF_CH_RESET_POLL_MS * USEC_PER_MSEC,
				 OBMF_CH_RESET_MS * USEC_PER_MSEC, false, core,
				 obmf_ch_reg_addr(ch, OBMF_CH_REG_CONTROL), ctl,
				 sizeof(ctl));
	if (ret || *err)
		return obmf_apply_failed(ret ?: *err, err);
	ch->own_apply = 0;
	ret = obmf_ctrl_read(core, obmf_ch_reg_addr(ch, OBMF_CH_REG_STATUS), st,
			     sizeof(st));
	if (ret)
		return obmf_apply_failed(ret, err);
	status = get_unaligned_le16(st);
	if (!!(status & OBMF_CH_STATUS_ENABLED) != on) {
		*err = -EIO;
		return OBMF_APPLY_NOT_TAKEN;
	}
	if (!on)
		WRITE_ONCE(ch->may_be_on, false);
	else if (!(status & OBMF_CH_STATUS_CONFIG_VALID))
		obmf_report(core, core->dev, OBMF_EV_CH_HEALTH, ch->info.number,
			    FIELD_GET(OBMF_CH_STATUS_HEALTH, status),
			    !!(status & OBMF_CH_STATUS_ERROR));
	return OBMF_APPLY_WRITTEN;
}

/* obmf_ch_apply() for a caller that retries: its errno */
int obmf_ch_enable(struct obmf_channel *ch, bool on)
{
	int err;

	obmf_ch_apply(ch, on, false, &err);
	return err;
}

/**
 * obmf_ch_status_read - read the channel's status registers
 * @fdev: the function device
 * @status: CHANNEL_STATUS
 * @specific: CHANNEL_SPECIFIC_STATUS
 *
 * Context: Process context; sleeps. On a device whose wire protocol has
 * no channel registers, the core's channel 0 lock is taken.
 * Return: 0, or the errno of the channel 0 read, as obmf_request() returns
 * it. When the device goes, a read in progress as the unbind of the
 * interface or the unplug stops the device gets -ESHUTDOWN; one that
 * begins after the stop or finds the device gone before it gets -ENODEV.
 * On a device whose wire protocol has no channel registers nothing is
 * read: the call returns 0, from the values the driver keeps.
 */
int obmf_ch_status_read(struct obmf_fdev *fdev, u8 *status, u8 *specific)
{
	struct obmf_channel *ch = fdev->ch;
	const struct obmf_dialect *dialect = obmf_dialect(ch->core);
	struct obmf_core *core = ch->core;
	u32 addr = obmf_ch_reg_addr(ch, OBMF_CH_REG_STATUS);
	/* CHANNEL_STATUS to CHANNEL_SPECIFIC_STATUS, in one read */
	u8 regs[OBMF_CH_SPECIFIC_STATUS - OBMF_CH_STATUS + 1];
	int ret;

	if (dialect && dialect->ch_reg)
		return obmf_dialect_status_read(ch, status, specific);
	ret = obmf_ctrl_read(core, addr, regs, sizeof(regs));
	if (ret)
		return ret;
	*status = regs[0];
	*specific = regs[OBMF_CH_SPECIFIC_STATUS - OBMF_CH_STATUS];
	return 0;
}
EXPORT_SYMBOL_NS_GPL(obmf_ch_status_read, "OBMF");

/**
 * obmf_ch_specific_read - read the channel's type-specific registers
 * @fdev: the function device
 * @status: CHANNEL_SPECIFIC_STATUS
 * @control: CHANNEL_SPECIFIC_CONTROL
 *
 * Both bytes in one channel 0 read, so that @control is the setting in
 * effect when @status was read.
 *
 * Context: Process context; sleeps. On a device whose wire protocol has
 * no channel registers, the core's channel 0 lock is taken.
 * Return: 0, or the errno of the channel 0 read, as obmf_request() returns
 * it. When the device goes, a read in progress as the unbind of the
 * interface or the unplug stops the device gets -ESHUTDOWN; one that
 * begins after the stop or finds the device gone before it gets -ENODEV.
 * On a device whose wire protocol has no channel registers nothing is
 * read: the call returns 0, from the values the driver keeps.
 */
int obmf_ch_specific_read(struct obmf_fdev *fdev, u8 *status, u8 *control)
{
	struct obmf_channel *ch = fdev->ch;
	const struct obmf_dialect *dialect = obmf_dialect(ch->core);
	u32 addr = obmf_ch_reg_addr(ch, OBMF_CH_REG_SPECIFIC_STATUS);
	u8 regs[2];
	int ret;

	if (dialect && dialect->ch_reg)
		return obmf_dialect_specific_read(ch, status, control);
	ret = obmf_ctrl_read(ch->core, addr, regs, sizeof(regs));
	if (ret)
		return ret;
	*status = regs[0];
	*control = regs[1];
	return 0;
}
EXPORT_SYMBOL_NS_GPL(obmf_ch_specific_read, "OBMF");

/**
 * obmf_ch_control_update - read-modify-write CHANNEL_SPECIFIC_CONTROL
 * @fdev: the function device
 * @specific_mask: the bits to change; include every write-1 action bit of
 *	the register, 0 in @specific_val for one not meant, as a device may
 *	read it back as written
 * @specific_val: their new values
 *
 * A @specific_mask of 0 changes nothing: nothing is read or written.
 *
 * Context: Process context; sleeps. Takes the core's channel 0 lock.
 * Return: 0; -EOPNOTSUPP for a bit the device's wire protocol cannot
 * write; or the errno of a request, as obmf_request() returns them: the
 * read and write on channel 0, or the request on the channel itself by
 * which such a wire protocol carries out an action bit. When the device
 * goes, a request in progress as the unbind of the interface or the
 * unplug stops the device gets -ESHUTDOWN; one that begins after the stop
 * (the write after the read), waits for the channel 0 lock across it, or
 * finds the device gone before it gets -ENODEV.
 */
int obmf_ch_control_update(struct obmf_fdev *fdev, u8 specific_mask,
			   u8 specific_val)
{
	struct obmf_channel *ch = fdev->ch;
	const struct obmf_dialect *dialect = obmf_dialect(ch->core);
	struct obmf_core *core = ch->core;
	u32 addr = obmf_ch_reg_addr(ch, OBMF_CH_REG_SPECIFIC_CONTROL);
	u8 val;
	int ret;

	if (!specific_mask)
		return 0;
	guard(mutex)(&core->ch0_lock);
	if (dialect && dialect->ch_reg)
		return obmf_dialect_control_update(ch, specific_mask,
						   specific_val);
	ret = obmf_ctrl_read(core, addr, &val, 1);
	if (ret)
		return ret;
	val = (val & ~specific_mask) | (specific_val & specific_mask);
	return obmf_ctrl_write(core, addr, &val, 1);
}
EXPORT_SYMBOL_NS_GPL(obmf_ch_control_update, "OBMF");
