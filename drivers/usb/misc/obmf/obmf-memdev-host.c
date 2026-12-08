// SPDX-License-Identifier: GPL-2.0-only
/*
 * Memory device the host produces on an OBMF-ICP channel
 *
 * A device that consumes a memory device channel (DEVICE_ROLE 1) reads an
 * image the host serves. User space writes the image to a RAM-backed MTD
 * device, one per channel; the device's reads are answered, read only,
 * from the image last committed: the one a writer wrote whole before it
 * closed the MTD device. The channel is switched on at the first commit,
 * so the device sees it only with a whole image, and off and on again
 * around each later one, so the device sees one device per image.
 */

#include <linux/auxiliary_bus.h>
#include <linux/bitmap.h>
#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/kref.h>
#include <linux/log2.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mtd/mtd.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/sizes.h>
#include <linux/string.h>
#include <linux/usb/obmf.h>
#include <linux/workqueue.h>

#include <kunit/static_stub.h>

/* Tries of a channel switch the device does not take, this far apart */
#define OBMF_MEMDEV_TRIES 5
#define OBMF_MEMDEV_RETRY_MS 200

/* A channel still without an image this long after bind is reported */
#define OBMF_MEMDEV_IMAGE_WAIT_S 300

/**
 * struct obmf_memdev_host - one memory device channel the host produces
 * @refcnt: the driver's reference while bound and one per MTD user
 * @mtd: the MTD device, the staged image as user space sees it
 * @name: the MTD device's name, the channel's name; NULL for a channel
 *	without one
 * @fdev: the function device; not used once the driver unbound
 * @lock: guards @image to @gone between the MTD device, the commit and
 *	the device's reads
 * @image: the image served, DEVICE_SIZE bytes
 * @stage: the image the MTD device reads and writes, 0xff where never
 *	written
 * @written: a bit per byte of @stage written since the last commit
 * @committed: @image holds an image committed since the driver bound
 * @gone: the driver unbound; an MTD user that still holds the device
 *	gets -ENODEV
 * @size: DEVICE_SIZE
 * @rd_max: largest read served: MAX_READ_SIZE, cut to the channel's
 *	answer limit
 * @rd_buf: the data of one answer; used by the device request operation
 *	only, which runs one at a time
 * @commit_lock: guards @pending to @tries: the commit, the restore work,
 *	the channel reset and the unbind's first step; never taken by the
 *	device's reads
 * @pending: while @swap, the image last committed, copied from @stage at
 *	the commit: writes and erases after it change @stage only
 * @live: the probe ended; a commit before it does nothing, and the
 *	probe's end commits
 * @unbinding: the unbind began: nothing more is committed or switched
 * @wanted: the channel is to be on, an image being committed
 * @swap: @pending waits to be put in place
 * @on: the device has the channel on, as far as the host switched it
 * @tries: failed switches since the last that went through
 * @restore: switches the channel as @wanted and @swap ask, after a failed
 *	switch
 * @no_image: reports a channel still without an image long after bind
 */
struct obmf_memdev_host {
	struct kref refcnt;
	struct mtd_info mtd;
	char *name;
	struct obmf_fdev *fdev;
	struct mutex lock; /* image, stage, written, committed, gone */
	u8 *image;
	u8 *stage;
	unsigned long *written;
	bool committed;
	bool gone;
	size_t size;
	size_t rd_max;
	u8 *rd_buf;
	struct mutex commit_lock; /* pending to tries */
	u8 *pending;
	bool live;
	bool unbinding;
	bool wanted;
	bool swap;
	bool on;
	unsigned int tries;
	struct delayed_work restore;
	struct delayed_work no_image;
};

/*
 * The MTD device's operations on the staged image; the core checks the
 * range. The device is served the committed image only.
 */
static int obmf_memdev_host_mtd_read(struct mtd_info *mtd, loff_t from,
				     size_t len, size_t *retlen, u_char *buf)
{
	struct obmf_memdev_host *md = mtd->priv;

	guard(mutex)(&md->lock);
	if (md->gone)
		return -ENODEV;
	memcpy(buf, md->stage + from, len);
	*retlen = len;
	return 0;
}

static int obmf_memdev_host_mtd_write(struct mtd_info *mtd, loff_t to,
				      size_t len, size_t *retlen,
				      const u_char *buf)
{
	struct obmf_memdev_host *md = mtd->priv;

	guard(mutex)(&md->lock);
	if (md->gone)
		return -ENODEV;
	memcpy(md->stage + to, buf, len);
	bitmap_set(md->written, to, len);
	*retlen = len;
	return 0;
}

/*
 * Erased bytes read 0xff, as in flash. Erased is not written: an erase
 * of the whole image commits nothing.
 */
static int obmf_memdev_host_mtd_erase(struct mtd_info *mtd,
				      struct erase_info *instr)
{
	struct obmf_memdev_host *md = mtd->priv;

	if (mtd_mod_by_eb(instr->addr, mtd) || mtd_mod_by_eb(instr->len, mtd))
		return -EINVAL;
	guard(mutex)(&md->lock);
	if (md->gone)
		return -ENODEV;
	memset(md->stage + instr->addr, 0xff, instr->len);
	bitmap_clear(md->written, instr->addr, instr->len);
	return 0;
}

static void obmf_memdev_host_release(struct kref *kref)
{
	struct obmf_memdev_host *md =
		container_of(kref, struct obmf_memdev_host, refcnt);

	bitmap_free(md->written);
	kvfree(md->pending);
	kvfree(md->stage);
	kvfree(md->image);
	kfree(md->name);
	mutex_destroy(&md->commit_lock);
	mutex_destroy(&md->lock);
	kfree(md);
}

/*
 * Brings the device in line with what the driver serves, under the
 * commit lock: the image the last commit left pending (as committed,
 * whatever the stage holds by now) goes in place with the channel off,
 * after every read of the old one was answered when this switched it
 * off, then the channel is switched on. With the channel off already there
 * is nothing to wait for: the device has no reader. A switch the device
 * does not take is tried again OBMF_MEMDEV_RETRY_MS later, up to
 * OBMF_MEMDEV_TRIES, then reported. One refused while channel 0 is held
 * for a late reply (-EBUSY) is a try, after the request's own wait. A
 * switch whose answer is lost starts no reset: channel 0 stays held until
 * the late reply or a state edge, so the switch is reported within
 * OBMF_MEMDEV_TRIES such waits and delays, and a later commit or restore
 * is refused the same way, until the late reply, a transport failure, the
 * unbind or a new binding of the interface ends the hold. A refusal with
 * -EAGAIN is not a try: the device is suspended, or in the Errata 1
 * layout the switch is deferred for another party's configuration change
 * or put off for the host's own channel reset or apply, which can last
 * minutes, the core checking the device at most once per interval of its
 * back-off, up to 10 s. The restore work polls again every
 * OBMF_MEMDEV_RETRY_MS, frozen during system sleep, until the switch goes
 * out.
 */
static void obmf_memdev_host_apply(struct obmf_memdev_host *md)
{
	struct obmf_fdev *fdev = md->fdev;
	bool on = false;
	int ret = 0;

	lockdep_assert_held(&md->commit_lock);
	if (md->swap) {
		/* A switch-on the device may have taken without answering */
		if (md->on || obmf_fdev_switched_on(fdev)) {
			ret = obmf_fdev_switch(fdev, false);
			if (ret)
				goto retry;
			md->on = false;
			obmf_fdev_flush(fdev);
		}
		scoped_guard(mutex, &md->lock) {
			memcpy(md->image, md->pending, md->size);
			md->committed = true;
		}
		md->swap = false;
	}
	if (md->wanted && !md->on) {
		on = true;
		ret = obmf_fdev_switch(fdev, true);
		if (ret)
			goto retry;
		md->on = true;
	}
	md->tries = 0;
	return;

retry:
	if (ret != -EAGAIN && ++md->tries >= OBMF_MEMDEV_TRIES) {
		obmf_fdev_report(fdev, OBMF_EV_SWITCH_FAILED, on, ret);
		md->tries = 0;
		return;
	}
	queue_delayed_work(system_freezable_wq, &md->restore,
			   msecs_to_jiffies(OBMF_MEMDEV_RETRY_MS));
}

/*
 * A write of every byte since the last commit is committed: copied whole
 * to @pending, it goes in place from there, so writes and erases after
 * the commit change only the stage. Anything less keeps the image served
 * and the one pending. An image equal to the one served changes nothing
 * on the device, and one still pending is then dropped, never served.
 * Under the commit lock.
 */
static void obmf_memdev_host_commit(struct obmf_memdev_host *md)
{
	bool full;

	lockdep_assert_held(&md->commit_lock);
	if (!md->live || md->unbinding)
		return;
	scoped_guard(mutex, &md->lock) {
		full = bitmap_full(md->written, md->size);
		if (full) {
			bitmap_zero(md->written, md->size);
			md->swap = !md->committed ||
				   memcmp(md->stage, md->image, md->size);
			if (md->swap)
				memcpy(md->pending, md->stage, md->size);
		}
	}
	if (!full)
		return;
	md->wanted = true;
	md->tries = 0;
	obmf_memdev_host_apply(md);
}

/*
 * The MTD core's sync, which it calls when a writer closes the device
 * (mtdchar's release, mtdblock's last release, the removal of an
 * mtdblock device). The record of the bytes written is the device's,
 * not the writer's: two writers at once commit what they wrote together.
 */
static void obmf_memdev_host_sync(struct mtd_info *mtd)
{
	struct obmf_memdev_host *md = mtd->priv;

	guard(mutex)(&md->commit_lock);
	obmf_memdev_host_commit(md);
}

static void obmf_memdev_host_restore(struct work_struct *work)
{
	struct obmf_memdev_host *md;

	md = container_of(work, struct obmf_memdev_host, restore.work);
	guard(mutex)(&md->commit_lock);
	if (md->live && !md->unbinding)
		obmf_memdev_host_apply(md);
}

/* Before 7.3 the core passes a partition here, which has no priv */
static int obmf_memdev_host_get_device(struct mtd_info *mtd)
{
	struct obmf_memdev_host *md = mtd_get_master(mtd)->priv;

	kref_get(&md->refcnt);
	return 0;
}

static void obmf_memdev_host_put_device(struct mtd_info *mtd)
{
	struct obmf_memdev_host *md = mtd_get_master(mtd)->priv;

	kref_put(&md->refcnt, obmf_memdev_host_release);
}

/* Apart so that the KUnit cases can make it fail */
static int obmf_memdev_host_mtd_register(struct mtd_info *mtd)
{
	KUNIT_STATIC_STUB_REDIRECT(obmf_memdev_host_mtd_register, mtd);
	return mtd_device_register(mtd, NULL, 0);
}

/* Apart so that the KUnit cases can shorten it */
static unsigned long obmf_memdev_host_image_wait(void)
{
	KUNIT_STATIC_STUB_REDIRECT(obmf_memdev_host_image_wait);
	return OBMF_MEMDEV_IMAGE_WAIT_S * HZ;
}

/*
 * Nothing tells the device why its channel stays off: the host says it
 * once, when the channel still has no image long after bind
 */
static void obmf_memdev_host_no_image(struct work_struct *work)
{
	struct obmf_memdev_host *md;
	bool committed;

	md = container_of(work, struct obmf_memdev_host, no_image.work);
	scoped_guard(mutex, &md->lock)
		committed = md->committed;
	if (!committed)
		obmf_fdev_report(md->fdev, OBMF_EV_MEMDEV_NO_IMAGE,
				 obmf_memdev_host_image_wait() / HZ, 0);
}

#if IS_ENABLED(CONFIG_OBMF_KUNIT_TEST)
/* For the KUnit cases: whether the commit lock is held, by anyone */
bool obmf_memdev_host_kunit_committing(struct obmf_fdev *fdev)
{
	struct obmf_memdev_host *md = auxiliary_get_drvdata(&fdev->adev);

	return md && mutex_is_locked(&md->commit_lock);
}

/*
 * For the KUnit cases: waits for a restore already queued or running to
 * end; one still waiting for its delay is left to it
 */
void obmf_memdev_host_kunit_flush(struct obmf_fdev *fdev)
{
	struct obmf_memdev_host *md = auxiliary_get_drvdata(&fdev->adev);

	if (md)
		flush_work(&md->restore.work);
}

/* For the KUnit cases: whether a restore is queued or running */
bool obmf_memdev_host_kunit_restore_pending(struct obmf_fdev *fdev)
{
	struct obmf_memdev_host *md = auxiliary_get_drvdata(&fdev->adev);

	return md && (delayed_work_pending(&md->restore) ||
		      work_busy(&md->restore.work));
}

/* For the KUnit cases: the channel's MTD device */
struct mtd_info *obmf_memdev_host_kunit_mtd(struct obmf_fdev *fdev)
{
	struct obmf_memdev_host *md = auxiliary_get_drvdata(&fdev->adev);

	return md ? &md->mtd : NULL;
}

/*
 * For the KUnit cases: copies up to @len bytes of the image the device's
 * reads are answered from; 0 before the first image is in place
 */
size_t obmf_memdev_host_kunit_served(struct obmf_fdev *fdev, void *buf,
				     size_t len)
{
	struct obmf_memdev_host *md = auxiliary_get_drvdata(&fdev->adev);

	if (!md)
		return 0;
	scoped_guard(mutex, &md->lock) {
		if (!md->committed)
			return 0;
		len = min(len, md->size);
		memcpy(buf, md->image, len);
	}
	return len;
}

static int obmf_memdev_host_kunit_register(struct mtd_info *mtd)
{
	return -ENOMEM;
}

/* For the KUnit cases: the MTD device is not registered from here on */
void obmf_memdev_host_kunit_register_fails(struct kunit *test)
{
	kunit_activate_static_stub(test, obmf_memdev_host_mtd_register,
				   obmf_memdev_host_kunit_register);
}

static unsigned long obmf_memdev_host_kunit_wait_short(void)
{
	return msecs_to_jiffies(100);
}

/* For the KUnit cases: a channel without an image is reported at 100 ms */
void obmf_memdev_host_kunit_image_wait(struct kunit *test)
{
	kunit_activate_static_stub(test, obmf_memdev_host_image_wait,
				   obmf_memdev_host_kunit_wait_short);
}
#endif

/* The status of a request the image does not answer, 0 for a read it does */
static u8 obmf_memdev_host_check(struct obmf_memdev_host *md, u8 cmd, u32 addr,
				 u16 size)
{
	switch (cmd & OBMF_MEMDEV_CMD) {
	case OBMF_MEMDEV_READ:
		break;
	case OBMF_MEMDEV_WRITE:
	case OBMF_MEMDEV_ERASE:
		/*
		 * OBMF-ICP 1.0.0, 5.15.2, Table 87: WRITEABLE 0, "responses
		 * will return WRITE_PROTECTED"
		 */
		return OBMF_STATUS_MEMDEV_WRITE_PROTECTED;
	default:
		/* Table 61: Command 3 is reserved */
		return OBMF_STATUS_INVALID;
	}
	if (!size || size > md->rd_max)
		return OBMF_STATUS_MEMDEV_SIZE_UNSUPPORTED;
	if ((u64)addr + size > md->size)
		return OBMF_STATUS_MEMDEV_ACCESS_DENIED;
	return OBMF_STATUS_SUCCESS;
}

/*
 * A read is answered with its data, or not at all: no partial read
 * (Table 62). Until an image is committed after the driver binds, a read
 * the image could answer is answered busy (Table 4: "Channel not ready /
 * busy"); the channel is off until then.
 */
static int obmf_memdev_host_request(struct obmf_fdev *fdev,
				    struct obmf_dreq *dreq)
{
	struct obmf_memdev_host *md = auxiliary_get_drvdata(&fdev->adev);
	const struct obmf_memdev_req *req = (const void *)dreq->data;
	u32 addr = le32_to_cpu(req->address);
	u16 size = le16_to_cpu(req->data_size);
	bool ready;
	u8 status;

	status = obmf_memdev_host_check(md, dreq->cmd, addr, size);
	if (status) {
		obmf_fdev_report(fdev, OBMF_EV_MEMDEV_REFUSED, status, addr);
		obmf_respond(fdev, dreq, status, NULL, 0);
		return 0;
	}

	scoped_guard(mutex, &md->lock) {
		ready = md->committed;
		if (ready)
			memcpy(md->rd_buf, md->image + addr, size);
	}
	if (!ready) {
		/* Expected while user space loads the image: no rate limit */
		obmf_fdev_count(fdev, OBMF_EV_MEMDEV_NOT_READY);
		dev_dbg(&fdev->adev.dev,
			"read of %u bytes at %#x before the image\n", size,
			addr);
		obmf_respond(fdev, dreq, OBMF_STATUS_BUSY, NULL, 0);
		return 0;
	}
	obmf_respond(fdev, dreq, OBMF_STATUS_SUCCESS, md->rd_buf, size);
	return 0;
}

/*
 * The channel reset the core starts after an answer it could not send,
 * written under the commit lock, in order with the commit's off, swap
 * and on, so no write of the host comes between the commit's off and on.
 *
 * In the 1.0.0 layout the write carries CHANNEL_ENABLE set while the
 * host has the channel on and keeps it on: the reset leaves such a
 * channel on (OBMF-ICP 1.0.0, 5.15: a reset is written "while the
 * channel is enabled"). Otherwise the write switches the channel off, as
 * the host is doing: before the first image, on a channel an earlier
 * binding left on; from the unbind's first step on, which clears
 * @wanted; with an image wanted whose switch has not gone through, also
 * once reported as failed: the restore, queued here, then puts the image
 * committed in place and switches the channel on, with no off first.
 *
 * In Errata 1 (3 Dec 2026), Issue 7, Table 65, the reset leaves the channel as
 * the device's persistent or default configuration has it, so after a
 * write the device may have taken, whatever the reset's result, the
 * channel is taken as off and switched on again: at once, when the host
 * had it on (a switch that fails, or is deferred, queues the restore),
 * else by the restore, as above. A reset ended by a suspend, a stop or
 * the device's loss switches nothing: the resume runs the reset again,
 * whole, and the unbind ends it. With the commit lock held across the
 * reset and the switch: at most eight channel 0 exchanges, each bounded
 * by its own wait, and two waits of up to a second for the device.
 */
static int obmf_memdev_host_channel_reset(struct obmf_fdev *fdev)
{
	struct obmf_memdev_host *md = auxiliary_get_drvdata(&fdev->adev);
	bool on, sent;
	int ret;

	guard(mutex)(&md->commit_lock);
	on = md->on && md->wanted && !md->swap;
	ret = obmf_fdev_reset(fdev, on, &sent);
	if (obmf_fdev_reset_keeps_enable(fdev)) {
		if (!on && !ret) {
			md->on = false;
			if (md->wanted)
				mod_delayed_work(system_freezable_wq,
						 &md->restore, 0);
		}
		return ret;
	}
	if (!sent)
		return ret;
	md->on = false;
	if (!md->wanted || (ret && obmf_fdev_errno(fdev)))
		return ret;
	if (on && !obmf_fdev_switch(fdev, true))
		md->on = true;
	else
		mod_delayed_work(system_freezable_wq, &md->restore, 0);
	return ret;
}

static const struct obmf_fdev_ops obmf_memdev_host_ops = {
	.device_request = obmf_memdev_host_request,
	.channel_reset = obmf_memdev_host_channel_reset,
};

/* OBMF-ICP 1.0.0, 5.15.2, Table 87: the sizes the device declares */
static int obmf_memdev_host_cfg(struct obmf_memdev_host *md)
{
	const struct obmf_channel_info *info = md->fdev->info;
	struct device *dev = &md->fdev->adev.dev;
	const struct obmf_memdev_cfg *cfg;
	u32 size, erase;
	u16 rd;

	/* Up to MAX_WRITE_SIZE; the reserved bytes may be left out */
	if (info->config_len < offsetof(struct obmf_memdev_cfg, reserved))
		return dev_err_probe(dev, -EINVAL,
				     "configuration of %zu bytes too short\n",
				     info->config_len);
	cfg = (const struct obmf_memdev_cfg *)info->config;
	size = le32_to_cpu(cfg->device_size);
	erase = le16_to_cpu(cfg->erase_size);
	rd = le16_to_cpu(cfg->max_read_size);

	/* "Must be a non-zero power of two" */
	if (!is_power_of_2(erase))
		return dev_err_probe(dev, -EINVAL,
				     "ERASE_SIZE %u not a power of two\n",
				     erase);
	/* "Must be a non-zero multiple of ERASE_SIZE (converted to bytes)" */
	if (!size || size % (erase * SZ_1K))
		return dev_err_probe(dev, -EINVAL,
				     "DEVICE_SIZE %u not a multiple of %u KB\n",
				     size, erase);
	if (!rd)
		return dev_err_probe(dev, -EINVAL, "MAX_READ_SIZE 0\n");
	if (size > OBMF_MEMDEV_MAX_SIZE)
		return dev_err_probe(dev, -E2BIG, "DEVICE_SIZE %u above %u\n",
				     size, OBMF_MEMDEV_MAX_SIZE);
	if (le32_to_cpu(cfg->capabilities) & OBMF_MEMDEV_CAP_WRITEABLE)
		dev_warn(dev, "memory declared writeable, served read only\n");

	md->size = size;
	md->mtd.erasesize = erase * SZ_1K;
	/* Table 65: the read's answer is a Response */
	md->rd_max = min_t(size_t, rd, info->max_answer);
	if (md->rd_max < rd)
		dev_warn(dev, "reads limited to %zu bytes, MAX_READ_SIZE %u\n",
			 md->rd_max, rd);
	return 0;
}

static void obmf_memdev_host_put(void *data)
{
	struct obmf_memdev_host *md = data;

	kref_put(&md->refcnt, obmf_memdev_host_release);
}

/* An MTD user that still holds the device keeps the image, unused */
static void obmf_memdev_host_unregister(void *data)
{
	struct obmf_memdev_host *md = data;

	mtd_device_unregister(&md->mtd);
	scoped_guard(mutex, &md->lock)
		md->gone = true;
}

/*
 * The unbind's first step: nothing is committed or switched from here
 * on, one in progress is waited for, and the works end; so no switch on
 * follows the core's switch off. A channel reset that takes the commit
 * lock after this writes CHANNEL_RESET alone and queues no restore; one
 * that took it before is followed by the core's switch off, and a
 * restore it queued ends here. The unpublish waits for the reset. The
 * commit an mtdblock user makes inside the MTD device's removal does
 * nothing.
 */
static void obmf_memdev_host_fence(void *data)
{
	struct obmf_memdev_host *md = data;

	scoped_guard(mutex, &md->commit_lock) {
		md->unbinding = true;
		md->wanted = false;
	}
	disable_delayed_work_sync(&md->restore);
	disable_delayed_work_sync(&md->no_image);
}

/*
 * User space sees the staged image as a RAM MTD device: written and
 * erased (to 0xff) there, and committed whole to the image the device
 * reads (OBMF-ICP 1.0.0, 5.15.2, Table 87: the memory is the host's,
 * writable here whatever CAPABILITIES says to the device). It takes the
 * channel's name; a channel without one leaves the MTD core's default,
 * the function device's name. Every device of a kind may give the same
 * name.
 */
static int obmf_memdev_host_add_mtd(struct obmf_memdev_host *md)
{
	struct device *dev = &md->fdev->adev.dev;
	const char *name = md->fdev->info->name;
	int ret;

	if (*name) {
		/* An MTD user may hold the device past unbind: a copy */
		md->name = kstrdup(name, GFP_KERNEL);
		if (!md->name)
			return -ENOMEM;
		md->mtd.name = md->name;
	}
	md->mtd.owner = THIS_MODULE;
	md->mtd.dev.parent = dev;
	md->mtd.type = MTD_RAM;
	md->mtd.flags = MTD_CAP_RAM;
	md->mtd.size = md->size;
	md->mtd.writesize = 1;
	md->mtd.priv = md;
	md->mtd._read = obmf_memdev_host_mtd_read;
	md->mtd._write = obmf_memdev_host_mtd_write;
	md->mtd._erase = obmf_memdev_host_mtd_erase;
	md->mtd._sync = obmf_memdev_host_sync;
	md->mtd._get_device = obmf_memdev_host_get_device;
	md->mtd._put_device = obmf_memdev_host_put_device;
	ret = obmf_memdev_host_mtd_register(&md->mtd);
	if (ret)
		return ret;
	return devm_add_action_or_reset(dev, obmf_memdev_host_unregister, md);
}

static int obmf_memdev_host_probe(struct auxiliary_device *adev,
				  const struct auxiliary_device_id *id)
{
	struct obmf_fdev *fdev = to_obmf_fdev(adev);
	struct device *dev = &adev->dev;
	struct obmf_memdev_host *md;
	int ret;

	ret = devm_obmf_enable(fdev);
	if (ret)
		return ret;
	/* Not devres: an MTD user may hold it past unbind */
	md = kzalloc_obj(*md, GFP_KERNEL);
	if (!md)
		return -ENOMEM;
	kref_init(&md->refcnt);
	mutex_init(&md->lock);
	mutex_init(&md->commit_lock);
	INIT_DELAYED_WORK(&md->restore, obmf_memdev_host_restore);
	INIT_DELAYED_WORK(&md->no_image, obmf_memdev_host_no_image);
	ret = devm_add_action_or_reset(dev, obmf_memdev_host_put, md);
	if (ret)
		return ret;
	md->fdev = fdev;
	ret = obmf_memdev_host_cfg(md);
	if (ret)
		return ret;
	md->rd_buf = devm_kmalloc(dev, md->rd_max, GFP_KERNEL);
	if (!md->rd_buf)
		return -ENOMEM;

	md->image = kvmalloc(md->size, GFP_KERNEL);
	md->stage = kvmalloc(md->size, GFP_KERNEL);
	md->pending = kvmalloc(md->size, GFP_KERNEL);
	md->written = bitmap_zalloc(md->size, GFP_KERNEL);
	if (!md->image || !md->stage || !md->pending || !md->written)
		return -ENOMEM;
	/* Never written bytes read as 0xff, as in erased flash or EEPROM */
	memset(md->stage, 0xff, md->size);
	auxiliary_set_drvdata(adev, md);
	ret = obmf_memdev_host_add_mtd(md);
	if (ret)
		return ret;

	ret = devm_obmf_publish(fdev, &obmf_memdev_host_ops);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, obmf_memdev_host_fence, md);
	if (ret)
		return ret;
	/* Left on by an earlier binding: off first at the first commit */
	scoped_guard(mutex, &md->commit_lock) {
		md->on = obmf_fdev_switched_on(fdev);
		md->live = true;
		obmf_memdev_host_commit(md);
	}
	queue_delayed_work(system_freezable_wq, &md->no_image,
			   obmf_memdev_host_image_wait());
	return 0;
}

static const struct auxiliary_device_id obmf_memdev_host_ids[] = {
	{ .name = "obmf.memdev_host" },
	{}
};
MODULE_DEVICE_TABLE(auxiliary, obmf_memdev_host_ids);

static struct auxiliary_driver obmf_memdev_host_driver = {
	.probe = obmf_memdev_host_probe,
	.id_table = obmf_memdev_host_ids,
};
module_auxiliary_driver(obmf_memdev_host_driver);

MODULE_DESCRIPTION("Memory device the host produces on an OBMF-ICP channel");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("OBMF");
