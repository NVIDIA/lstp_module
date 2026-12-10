// SPDX-License-Identifier: GPL-2.0-only
/*
 * MMIO window on an OBMF-ICP channel
 *
 * An MMIO channel the device produces reaches a window of the device's
 * address space (OBMF-ICP 1.0.0, 5.3). The window is a character device,
 * /dev/obmf-mmio<id>, read and written at an offset into the window: a
 * call of at most one transaction's size is one transaction with the
 * caller's address and length, a Short Read or Short Write below 4 GiB
 * and a Long one from 4 GiB on; a longer call is split into transactions
 * that end at 8-byte aligned device addresses, and at 4 GiB.
 *
 * A call that fails after some transactions returns the bytes done; the
 * failed transaction's error is kept in the open file and returned by
 * the next call on that file, which sends nothing, or by its close.
 *
 * A write the device sends on the channel is acknowledged and logged.
 */

#include <linux/atomic.h>
#include <linux/auxiliary_bus.h>
#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/kref.h>
#include <linux/limits.h>
#include <linux/minmax.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/sched/signal.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/uio.h>
#include <linux/usb/obmf.h>

#include <kunit/static_stub.h>

/**
 * struct obmf_mmio - the window of one MMIO channel
 * @ref: the driver's reference while bound and one per open file
 * @io_lock: one call at a time, the whole call; guards @fdev and @buf
 * @fdev: the function device; NULL once the driver unbound
 * @gone: the driver is unbinding; a call stops before its next
 *	transaction
 * @misc: the character device
 * @name: the character device's name
 * @base: MMIO_WINDOW_BASE_ADDRESS
 * @size: MMIO_WINDOW_SIZE, the file's size
 * @read_chunk: the most one Short Read carries, 0 for no reads
 * @write_chunk: the most one Short Write carries, 0 for no writes
 * @long_read_chunk: the most one Long Read carries, 0 for no reads or
 *	a window that does not reach past 4 GiB
 * @long_write_chunk: the most one Long Write carries, 0 for no writes or
 *	a window that does not reach past 4 GiB
 * @buf: one transaction's request or response, under @io_lock
 */
struct obmf_mmio {
	struct kref ref;
	struct mutex io_lock; /* one call at a time: @fdev, @buf */
	struct obmf_fdev *fdev;
	bool gone;
	struct miscdevice misc;
	char name[24];
	u32 base;
	u32 size;
	size_t read_chunk;
	size_t write_chunk;
	size_t long_read_chunk;
	size_t long_write_chunk;
	u8 *buf;
};

/**
 * struct obmf_mmio_file - one open file of a window
 * @m: the window, referenced
 * @err: the error of a transaction that failed after others of its
 *	call succeeded, for the next call or a close. Only a call sets it,
 *	under @m->io_lock, and only after it found none; a call after the
 *	unbind drops it; a call or a close takes it with atomic_xchg(), so
 *	that a close never waits for a call. atomic_t, so that a close that
 *	takes it while a call sets it neither loses nor doubles it, also
 *	where the exchange is a lock around a read and a write
 */
struct obmf_mmio_file {
	struct obmf_mmio *m;
	atomic_t err;
};

static void obmf_mmio_release(struct kref *ref)
{
	struct obmf_mmio *m = container_of(ref, struct obmf_mmio, ref);

	mutex_destroy(&m->io_lock);
	kfree(m->buf);
	kfree(m);
}

static void obmf_mmio_put(void *data)
{
	struct obmf_mmio *m = data;

	kref_put(&m->ref, obmf_mmio_release);
}

static struct obmf_mmio_file *obmf_mmio_file_new(struct obmf_mmio *m)
{
	struct obmf_mmio_file *mf = kzalloc_obj(*mf, GFP_KERNEL);

	if (!mf)
		return NULL;
	kref_get(&m->ref);
	mf->m = m;
	return mf;
}

static void obmf_mmio_file_free(struct obmf_mmio_file *mf)
{
	obmf_mmio_put(mf->m);
	kfree(mf);
}

/* Apart so that the KUnit cases can stand in for a signal */
static bool obmf_mmio_stop(void)
{
	KUNIT_STATIC_STUB_REDIRECT(obmf_mmio_stop);
	cond_resched();
	return signal_pending(current);
}

/*
 * The length of the next transaction at device address @addr: the rest
 * of the call when it fits one chunk; else up to the last 8-byte aligned
 * address within one chunk, so that no aligned register of up to 8
 * bytes is split. A chunk below 8 bytes aligns nothing. A transaction
 * below 4 GiB ends there: the addresses from 4 GiB on take Long ones.
 */
static size_t obmf_mmio_piece(u64 addr, size_t left, size_t chunk)
{
	if (addr < SZ_4G)
		left = min_t(u64, left, SZ_4G - addr);
	if (left <= chunk)
		return left;
	if (chunk < 8)
		return chunk;
	return ALIGN_DOWN(addr + chunk, 8) - addr;
}

/* One errno for a device that went, during the transaction or before */
static int obmf_mmio_errno(int ret)
{
	return ret == -ESHUTDOWN ? -ENODEV : ret;
}

static int obmf_mmio_read_one(struct obmf_mmio *m, u64 addr,
			      struct iov_iter *it, size_t n)
{
	int ret;

	if (addr < SZ_4G) {
		struct obmf_mmio_short_read_req req = {
			.address = cpu_to_le32(addr),
			.read_length = cpu_to_le16(n),
		};

		ret = obmf_request(m->fdev, OBMF_MMIO_SHORT_READ, &req,
				   sizeof(req), m->buf, n, NULL, 0);
	} else {
		struct obmf_mmio_long_read_req req = {
			.address = cpu_to_le64(addr),
			.read_length = cpu_to_le16(n),
		};

		ret = obmf_request(m->fdev, OBMF_MMIO_LONG_READ, &req,
				   sizeof(req), m->buf, n, NULL, 0);
	}
	if (ret)
		return obmf_mmio_errno(ret);
	if (copy_to_iter(m->buf, n, it) != n)
		return -EFAULT;
	return 0;
}

static int obmf_mmio_write_one(struct obmf_mmio *m, u64 addr,
			       struct iov_iter *it, size_t n)
{
	size_t head;
	u8 *data;
	int ret;
	u8 cmd;

	if (addr < SZ_4G) {
		struct obmf_mmio_short_write_req *req = (void *)m->buf;

		req->reserved = 0;
		req->address = cpu_to_le32(addr);
		cmd = OBMF_MMIO_SHORT_WRITE;
		head = sizeof(*req);
		data = req->data;
	} else {
		struct obmf_mmio_long_write_req *req = (void *)m->buf;

		req->reserved = 0;
		req->address = cpu_to_le64(addr);
		cmd = OBMF_MMIO_LONG_WRITE;
		head = sizeof(*req);
		data = req->data;
	}
	if (copy_from_iter(data, n, it) != n)
		return -EFAULT;
	ret = obmf_request(m->fdev, cmd, m->buf, head + n, NULL, 0, NULL, 0);
	return obmf_mmio_errno(ret);
}

static ssize_t obmf_mmio_rw_locked(struct obmf_mmio_file *mf,
				   struct iov_iter *it, loff_t *ppos,
				   bool write)
{
	struct obmf_mmio *m = mf->m;
	size_t chunk = write ? m->write_chunk : m->read_chunk;
	size_t lchunk = write ? m->long_write_chunk : m->long_read_chunk;
	size_t count, done = 0, n;
	loff_t pos = *ppos;
	int ret = 0;
	u64 addr;

	if (!m->fdev) {
		atomic_set(&mf->err, 0);
		return -ENODEV;
	}
	ret = atomic_xchg(&mf->err, 0);
	if (ret)
		return ret;
	if (!chunk)
		return -EPERM;
	if (pos < 0)
		return -EINVAL;
	if (pos >= m->size)
		return write ? -ENOSPC : 0;
	count = min_t(u64, iov_iter_count(it), m->size - pos);

	while (done < count) {
		if (READ_ONCE(m->gone)) {
			ret = -ENODEV;
			break;
		}
		if (done && obmf_mmio_stop())
			break;
		addr = (u64)m->base + pos + done;
		n = obmf_mmio_piece(addr, count - done,
				    addr < SZ_4G ? chunk : lchunk);
		/* A Long chunk of 0 makes no progress; the probe rules it out */
		if (!n) {
			ret = -EPERM;
			break;
		}
		if (write)
			ret = obmf_mmio_write_one(m, addr, it, n);
		else
			ret = obmf_mmio_read_one(m, addr, it, n);
		if (ret)
			break;
		done += n;
	}
	if (!done)
		return ret;
	*ppos = pos + done;
	/* The caller's buffer and a device that went are no news later */
	if (ret && ret != -EFAULT && ret != -ENODEV) {
		atomic_set(&mf->err, ret);
		obmf_fdev_count(m->fdev, OBMF_EV_MMIO_PARTIAL);
	}
	return done;
}

static ssize_t obmf_mmio_rw(struct obmf_mmio_file *mf, struct iov_iter *it,
			    loff_t *ppos, bool write)
{
	ssize_t ret;

	/* Nothing to send: a kept error stays for the next call */
	if (!iov_iter_count(it))
		return 0;
	scoped_cond_guard(mutex_intr, return -ERESTARTSYS, &mf->m->io_lock)
		ret = obmf_mmio_rw_locked(mf, it, ppos, write);
	return ret;
}

static ssize_t obmf_mmio_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	return obmf_mmio_rw(iocb->ki_filp->private_data, to, &iocb->ki_pos,
			    false);
}

static ssize_t obmf_mmio_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	return obmf_mmio_rw(iocb->ki_filp->private_data, from, &iocb->ki_pos,
			    true);
}

static loff_t obmf_mmio_llseek(struct file *file, loff_t off, int whence)
{
	struct obmf_mmio_file *mf = file->private_data;

	return fixed_size_llseek(file, off, whence, mf->m->size);
}

/*
 * Each close of a descriptor takes a kept error once, without the call
 * lock: a close, the exit of a killed process too, never waits for a
 * call of this file or of another
 */
static int obmf_mmio_take_err(struct obmf_mmio_file *mf)
{
	return atomic_xchg(&mf->err, 0);
}

static int obmf_mmio_flush(struct file *file, fl_owner_t id)
{
	return obmf_mmio_take_err(file->private_data);
}

/* misc_open() holds the lock misc_deregister() takes: the window is live */
static int obmf_mmio_open(struct inode *inode, struct file *file)
{
	struct obmf_mmio *m =
		container_of(file->private_data, struct obmf_mmio, misc);
	struct obmf_mmio_file *mf = obmf_mmio_file_new(m);

	if (!mf)
		return -ENOMEM;
	file->private_data = mf;
	return 0;
}

static int obmf_mmio_file_release(struct inode *inode, struct file *file)
{
	obmf_mmio_file_free(file->private_data);
	return 0;
}

static const struct file_operations obmf_mmio_fops = {
	.owner = THIS_MODULE,
	.open = obmf_mmio_open,
	.release = obmf_mmio_file_release,
	.flush = obmf_mmio_flush,
	.llseek = obmf_mmio_llseek,
	.read_iter = obmf_mmio_read_iter,
	.write_iter = obmf_mmio_write_iter,
};

static struct obmf_mmio *obmf_mmio_of(struct device *dev)
{
	struct miscdevice *misc = dev_get_drvdata(dev);

	return container_of(misc, struct obmf_mmio, misc);
}

static ssize_t window_base_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%#x\n", obmf_mmio_of(dev)->base);
}
static DEVICE_ATTR_RO(window_base);

static ssize_t window_size_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", obmf_mmio_of(dev)->size);
}
static DEVICE_ATTR_RO(window_size);

static struct attribute *obmf_mmio_attrs[] = {
	&dev_attr_window_base.attr,
	&dev_attr_window_size.attr,
	NULL,
};
ATTRIBUTE_GROUPS(obmf_mmio);

/**
 * struct obmf_mmio_window - an MMIO channel's configuration data
 * @base: MMIO_WINDOW_BASE_ADDRESS
 * @size: MMIO_WINDOW_SIZE
 * @max_read: MAX_MMIO_READ_SIZE
 * @max_write: MAX_MMIO_WRITE_SIZE
 */
struct obmf_mmio_window {
	u32 base;
	u32 size;
	u16 max_read;
	u16 max_write;
};

/* OBMF-ICP 1.0.0, 5.15.2, Table 75; bytes after it are the vendor's */
static int obmf_mmio_window_parse(const struct obmf_channel_info *info,
				  struct obmf_mmio_window *w)
{
	const struct obmf_mmio_cfg *cfg = (const void *)info->config;

	if (info->config_len < sizeof(*cfg))
		return -EINVAL;
	w->base = le32_to_cpu(cfg->mmio_window_base_address);
	w->size = le32_to_cpu(cfg->mmio_window_size);
	w->max_read = le16_to_cpu(cfg->max_mmio_read_size);
	w->max_write = le16_to_cpu(cfg->max_mmio_write_size);
	return 0;
}

/* A chunk of 8 bytes or more is a multiple of 8 */
static size_t obmf_mmio_round(size_t n)
{
	return n < 8 ? n : ALIGN_DOWN(n, 8);
}

/*
 * The data of one Short Read, or Long Read if @lng: room is kept for the
 * head, which a device may send before it. 0 for a direction the device
 * does not take.
 */
static size_t obmf_mmio_read_chunk(const struct obmf_channel_info *info,
				   u16 max, bool lng)
{
	size_t req = lng ? sizeof(struct obmf_mmio_long_read_req) :
			   sizeof(struct obmf_mmio_short_read_req);
	size_t n;

	if (!max || info->max_resp <= OBMF_MMIO_HEAD_LEN ||
	    info->max_req < 1 + req)
		return 0;
	n = min_t(size_t, max, info->max_resp - OBMF_MMIO_HEAD_LEN);
	return obmf_mmio_round(n);
}

/* The data of one Short Write, or Long Write if @lng */
static size_t obmf_mmio_write_chunk(const struct obmf_channel_info *info,
				    u16 max, bool lng)
{
	size_t req = lng ? sizeof(struct obmf_mmio_long_write_req) :
			   sizeof(struct obmf_mmio_short_write_req);

	if (!max || info->max_req <= 1 + req)
		return 0;
	return obmf_mmio_round(min_t(size_t, max, info->max_req - 1 - req));
}

/* MMIO_STATUS as the device gave it at discovery; nothing is sent */
static void obmf_mmio_bind_status(struct obmf_fdev *fdev)
{
	u8 st = fdev->info->specific_status;

	if (!(st & OBMF_MMIO_WINDOW_READY))
		obmf_fdev_report(fdev, OBMF_EV_MMIO_DISC_NOT_READY, st, 0);
	if (st & OBMF_MMIO_WINDOW_SIZE_ERROR)
		obmf_fdev_report(fdev, OBMF_EV_MMIO_DISC_SIZE_ERROR, st, 0);
	if (st & OBMF_MMIO_ACCESS_ERROR)
		dev_dbg(&fdev->adev.dev, "access error set at discovery\n");
}

/* Apart so that the KUnit cases can make each probe step fail */
static struct obmf_mmio *obmf_mmio_alloc(void)
{
	KUNIT_STATIC_STUB_REDIRECT(obmf_mmio_alloc);
	return kzalloc_obj(struct obmf_mmio, GFP_KERNEL);
}

static int obmf_mmio_misc_register(struct miscdevice *misc)
{
	KUNIT_STATIC_STUB_REDIRECT(obmf_mmio_misc_register, misc);
	return misc_register(misc);
}

/*
 * The data length of a write the device sent, with its address; 0 for
 * any other request. OBMF-ICP 1.0.0 Errata 1, Issue 1: "A Short Write
 * Request shall carry at least one byte of Data" and "A Long Write
 * Request shall carry at least one byte of Data".
 */
static size_t obmf_mmio_dreq_write(const struct obmf_dreq *dreq, u64 *addr)
{
	const struct obmf_mmio_short_write_req *s = (const void *)dreq->data;
	const struct obmf_mmio_long_write_req *l = (const void *)dreq->data;

	switch (dreq->cmd & OBMF_MMIO_TRANSACTION) {
	case OBMF_MMIO_SHORT_WRITE:
		if (dreq->len <= sizeof(*s))
			return 0;
		*addr = le32_to_cpu(s->address);
		return dreq->len - sizeof(*s);
	case OBMF_MMIO_LONG_WRITE:
		if (dreq->len <= sizeof(*l))
			return 0;
		*addr = le64_to_cpu(l->address);
		return dreq->len - sizeof(*l);
	}
	return 0;
}

/*
 * OBMF-ICP 1.0.0, 5.3: "the OBMF-ICP Producer may also initiate a
 * request to the OBMF-ICP Consumer". No request is defined for it: a
 * write is acknowledged with the head of Table 5 and reported, its data
 * not delivered; anything else is refused as invalid. A channel whose
 * answer limit is below the head gets the answers without it, as the
 * core's own. A write whose address a long cannot hold is reported with
 * its length negated, for a line without the address.
 */
static int obmf_mmio_device_request(struct obmf_fdev *fdev,
				    struct obmf_dreq *dreq)
{
	const u8 head[OBMF_MMIO_HEAD_LEN] = {
		dreq->cmd & OBMF_MMIO_TRANSACTION,
	};
	size_t hlen = fdev->info->max_answer < sizeof(head) ? 0 : sizeof(head);
	u64 addr = 0;
	long len;
	size_t n;

	n = obmf_mmio_dreq_write(dreq, &addr);
	if (n) {
		len = addr == (unsigned long)addr ? (long)n : -(long)n;
		obmf_fdev_report(fdev, OBMF_EV_MMIO_DEVICE_WRITE, len, addr);
		obmf_respond(fdev, dreq, OBMF_STATUS_SUCCESS, head, hlen);
	} else {
		obmf_fdev_report(fdev, OBMF_EV_MMIO_DEVICE_REFUSED, dreq->cmd,
				 1 + dreq->len);
		obmf_respond(fdev, dreq, OBMF_STATUS_INVALID, head, hlen);
	}
	return 0;
}

static const struct obmf_fdev_ops obmf_mmio_ops = {
	.device_request = obmf_mmio_device_request,
};

static int obmf_mmio_publish(struct obmf_fdev *fdev)
{
	KUNIT_STATIC_STUB_REDIRECT(obmf_mmio_publish, fdev);
	return devm_obmf_publish(fdev, &obmf_mmio_ops);
}

/* Apart so that the KUnit cases can count the sends from this moment */
static void obmf_mmio_set_gone(struct obmf_mmio *m)
{
	KUNIT_STATIC_STUB_REDIRECT(obmf_mmio_set_gone, m);
	WRITE_ONCE(m->gone, true);
}

/*
 * The node goes first, so that no file opens after it; a call in
 * progress then ends before its next transaction, and no later call
 * reaches the device
 */
static void obmf_mmio_unregister(void *data)
{
	struct obmf_mmio *m = data;

	misc_deregister(&m->misc);
	obmf_mmio_set_gone(m);
	guard(mutex)(&m->io_lock);
	m->fdev = NULL;
}

#if IS_ENABLED(CONFIG_OBMF_KUNIT_TEST)
#include <linux/anon_inodes.h>
#include <linux/file.h>

/* For the KUnit cases: a file of the window, as an open of its node */
struct obmf_mmio_file *obmf_mmio_kunit_open(struct obmf_fdev *fdev)
{
	struct obmf_mmio *m = auxiliary_get_drvdata(&fdev->adev);

	return m ? obmf_mmio_file_new(m) : NULL;
}

/* For the KUnit cases: the file's release */
void obmf_mmio_kunit_close(struct obmf_mmio_file *mf)
{
	obmf_mmio_file_free(mf);
}

/* For the KUnit cases: a read or write of @len bytes at *@pos */
ssize_t obmf_mmio_kunit_rw(struct obmf_mmio_file *mf, bool write, void *buf,
			   size_t len, loff_t *pos)
{
	struct kvec kv = { .iov_base = buf, .iov_len = len };
	struct iov_iter it;

	iov_iter_kvec(&it, write ? ITER_SOURCE : ITER_DEST, &kv, 1, len);
	return obmf_mmio_rw(mf, &it, pos, write);
}

/* For the KUnit cases: the file's flush, as at each close */
int obmf_mmio_kunit_flush(struct obmf_mmio_file *mf)
{
	return obmf_mmio_take_err(mf);
}

/* For the KUnit cases: the window of a bound driver */
bool obmf_mmio_kunit_window(struct obmf_fdev *fdev, u32 *base, u32 *size,
			    size_t *read_chunk, size_t *write_chunk,
			    umode_t *mode)
{
	struct obmf_mmio *m = auxiliary_get_drvdata(&fdev->adev);

	if (!m)
		return false;
	*base = m->base;
	*size = m->size;
	*read_chunk = m->read_chunk;
	*write_chunk = m->write_chunk;
	*mode = m->misc.mode;
	return true;
}

/* For the KUnit cases: the window's misc device, which has its attributes */
struct device *obmf_mmio_kunit_dev(struct obmf_fdev *fdev)
{
	struct obmf_mmio *m = auxiliary_get_drvdata(&fdev->adev);

	return m ? m->misc.this_device : NULL;
}

/* For the KUnit cases: the Long chunks of a bound driver */
bool obmf_mmio_kunit_long_chunks(struct obmf_fdev *fdev, size_t *read_chunk,
				 size_t *write_chunk)
{
	struct obmf_mmio *m = auxiliary_get_drvdata(&fdev->adev);

	if (!m)
		return false;
	*read_chunk = m->long_read_chunk;
	*write_chunk = m->long_write_chunk;
	return true;
}

/*
 * For the KUnit cases: a new file of the window on a pseudo inode, with
 * the node's file operations, so that llseek runs on a struct file;
 * obmf_mmio_kunit_fput() closes it
 */
struct file *obmf_mmio_kunit_file(struct obmf_fdev *fdev)
{
	struct obmf_mmio *m = auxiliary_get_drvdata(&fdev->adev);
	struct obmf_mmio_file *mf;
	struct file *file;

	if (!m)
		return ERR_PTR(-ENODEV);
	mf = obmf_mmio_file_new(m);
	if (!mf)
		return ERR_PTR(-ENOMEM);
	file = anon_inode_getfile("obmf-mmio", &obmf_mmio_fops, mf, O_RDWR);
	if (IS_ERR(file))
		obmf_mmio_file_free(mf);
	return file;
}

/* For the KUnit cases: the last put of that file, its release run */
void obmf_mmio_kunit_fput(struct file *file)
{
	fput(file);
	flush_delayed_fput();
}

static void (*obmf_mmio_kunit_gone_fn)(void *arg);
static void *obmf_mmio_kunit_gone_arg;

static void obmf_mmio_kunit_set_gone(struct obmf_mmio *m)
{
	WRITE_ONCE(m->gone, true);
	obmf_mmio_kunit_gone_fn(obmf_mmio_kunit_gone_arg);
}

/*
 * For the KUnit cases: @fn(@arg) runs right after an unbind in the
 * case's thread tells the call in progress to stop
 */
void obmf_mmio_kunit_on_gone(struct kunit *test, void (*fn)(void *arg),
			     void *arg)
{
	obmf_mmio_kunit_gone_fn = fn;
	obmf_mmio_kunit_gone_arg = arg;
	kunit_activate_static_stub(test, obmf_mmio_set_gone,
				   obmf_mmio_kunit_set_gone);
}

static atomic_t obmf_mmio_kunit_stops;

static bool obmf_mmio_kunit_stop(void)
{
	return atomic_dec_return(&obmf_mmio_kunit_stops) == 0;
}

/*
 * For the KUnit cases: a signal is seen after transaction @n of a call
 * of the case's thread, as if one had come then
 */
void obmf_mmio_kunit_stop_after(struct kunit *test, int n)
{
	atomic_set(&obmf_mmio_kunit_stops, n);
	kunit_activate_static_stub(test, obmf_mmio_stop, obmf_mmio_kunit_stop);
}

static struct obmf_mmio *obmf_mmio_kunit_alloc(void)
{
	return NULL;
}

/* For the KUnit cases: a probe in the case's thread gets no memory */
void obmf_mmio_kunit_alloc_fails(struct kunit *test)
{
	kunit_activate_static_stub(test, obmf_mmio_alloc,
				   obmf_mmio_kunit_alloc);
}

static int obmf_mmio_kunit_register(struct miscdevice *misc)
{
	return -EBUSY;
}

/* For the KUnit cases: a probe in the case's thread gets no node */
void obmf_mmio_kunit_register_fails(struct kunit *test)
{
	kunit_activate_static_stub(test, obmf_mmio_misc_register,
				   obmf_mmio_kunit_register);
}

static struct obmf_mmio_file *obmf_mmio_kunit_early;

/* A file opens between the node's registration and the failed publish */
static int obmf_mmio_kunit_publish(struct obmf_fdev *fdev)
{
	struct obmf_mmio *m = auxiliary_get_drvdata(&fdev->adev);

	obmf_mmio_kunit_early = m ? obmf_mmio_file_new(m) : NULL;
	return -ENOMEM;
}

/*
 * For the KUnit cases: a probe in the case's thread fails at its last
 * step, after a file opened the node; obmf_mmio_kunit_early_file() gives
 * that file
 */
void obmf_mmio_kunit_publish_fails(struct kunit *test)
{
	kunit_activate_static_stub(test, obmf_mmio_publish,
				   obmf_mmio_kunit_publish);
}

struct obmf_mmio_file *obmf_mmio_kunit_early_file(void)
{
	return xchg(&obmf_mmio_kunit_early, NULL);
}
#endif

static int obmf_mmio_probe(struct auxiliary_device *adev,
			   const struct auxiliary_device_id *id)
{
	struct obmf_fdev *fdev = to_obmf_fdev(adev);
	const struct obmf_channel_info *info = fdev->info;
	struct device *dev = &adev->dev;
	size_t rd, wr, lrd = 0, lwr = 0;
	struct obmf_mmio_window w;
	struct obmf_mmio *m;
	umode_t mode;
	int ret;

	ret = devm_obmf_enable(fdev);
	if (ret)
		return ret;
	ret = obmf_mmio_window_parse(info, &w);
	if (ret)
		return dev_err_probe(dev, ret,
				     "configuration of %zu bytes, %zu needed\n",
				     info->config_len,
				     sizeof(struct obmf_mmio_cfg));
	if (!w.size)
		return dev_err_probe(dev, -EINVAL, "window size 0\n");
	rd = obmf_mmio_read_chunk(info, w.max_read, false);
	wr = obmf_mmio_write_chunk(info, w.max_write, false);
	/*
	 * The addresses from 4 GiB on take Long transactions, whose requests
	 * are longer. A direction serves the whole window or none of it.
	 */
	if ((u64)w.base + w.size > SZ_4G) {
		lrd = obmf_mmio_read_chunk(info, w.max_read, true);
		lwr = obmf_mmio_write_chunk(info, w.max_write, true);
		if (!lrd)
			rd = 0;
		if (!lwr)
			wr = 0;
	}
	if (!rd && !wr)
		return dev_err_probe(dev, -EINVAL,
				     "sizes %u/%u, limits %zu/%zu: too small\n",
				     w.max_read, w.max_write, info->max_req,
				     info->max_resp);

	/* Not devres: an open file may hold it past the unbind */
	m = obmf_mmio_alloc();
	if (!m)
		return -ENOMEM;
	kref_init(&m->ref);
	mutex_init(&m->io_lock);
	ret = devm_add_action_or_reset(dev, obmf_mmio_put, m);
	if (ret)
		return ret;
	m->fdev = fdev;
	m->base = w.base;
	m->size = w.size;
	m->read_chunk = rd;
	m->write_chunk = wr;
	m->long_read_chunk = lrd;
	m->long_write_chunk = lwr;
	m->buf = kmalloc(max3(rd, sizeof(struct obmf_mmio_short_write_req) + wr,
			      sizeof(struct obmf_mmio_long_write_req) + lwr),
			 GFP_KERNEL);
	if (!m->buf)
		return -ENOMEM;
	auxiliary_set_drvdata(adev, m);

	obmf_mmio_bind_status(fdev);
	dev_dbg(dev,
		"window %#x size %#x, read %zu, write %zu per transaction, %zu, %zu per Long one\n",
		w.base, w.size, rd, wr, m->long_read_chunk,
		m->long_write_chunk);

	/* A direction without transactions loses its mode bit */
	mode = 0600;
	if (!rd)
		mode &= ~0400;
	if (!wr)
		mode &= ~0200;
	snprintf(m->name, sizeof(m->name), "obmf-mmio%u", adev->id);
	m->misc = (struct miscdevice){
		.minor = MISC_DYNAMIC_MINOR,
		.name = m->name,
		.fops = &obmf_mmio_fops,
		.parent = dev,
		.groups = obmf_mmio_groups,
		.mode = mode,
	};
	ret = obmf_mmio_misc_register(&m->misc);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, obmf_mmio_unregister, m);
	if (ret)
		return ret;

	return obmf_mmio_publish(fdev);
}

static const struct auxiliary_device_id obmf_mmio_ids[] = {
	{ .name = "obmf.mmio" },
	{}
};
MODULE_DEVICE_TABLE(auxiliary, obmf_mmio_ids);

static struct auxiliary_driver obmf_mmio_driver = {
	.probe = obmf_mmio_probe,
	.id_table = obmf_mmio_ids,
};
module_auxiliary_driver(obmf_mmio_driver);

MODULE_DESCRIPTION("MMIO window on an OBMF-ICP channel");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("OBMF");
