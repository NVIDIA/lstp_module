// SPDX-License-Identifier: GPL-2.0-only
/*
 * mtd_obmf.c: the memory device of the USB gadget function obmf as an MTD
 * device
 *
 * The function reads an OCP OBMF-ICP memory device channel from the USB
 * host (OBMF-ICP 1.0.0, 5.12) and adds an auxiliary device while the host
 * has the channel enabled. This driver shows the memory as a read-only
 * MTD device, named after the channel, for as long as the auxiliary
 * device exists.
 */

#include <linux/auxiliary_bus.h>
#include <linux/cleanup.h>
#include <linux/kref.h>
#include <linux/module.h>
#include <linux/mtd/mtd.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/usb/obmf.h>

#include <kunit/static_stub.h>

/**
 * struct mtd_obmf - one memory device
 * @refcnt: the probe's reference and one per MTD user
 * @mtd: the MTD device
 * @lock: guards @md; one read on the wire at a time
 * @md: the memory device, NULL once the auxiliary device is removed
 * @piece: the most read from the function under @lock, MAX_READ_SIZE
 * @name: the MTD device's name, the channel's, until the last put
 */
struct mtd_obmf {
	struct kref refcnt;
	struct mtd_info mtd;
	struct mutex lock; /* md */
	struct f_obmf_memdev *md;
	size_t piece;
	char *name;
};

/* The function's read, apart so that the KUnit cases can stand in for it */
static int mtd_obmf_memdev_read(struct f_obmf_memdev *md, u32 offset, void *buf,
				size_t len)
{
	KUNIT_STATIC_STUB_REDIRECT(mtd_obmf_memdev_read, md, offset, buf, len);
	return f_obmf_memdev_read(md, offset, buf, len);
}

/* Apart so that the KUnit cases can make it fail */
static int mtd_obmf_register(struct mtd_info *mtd)
{
	KUNIT_STATIC_STUB_REDIRECT(mtd_obmf_register, mtd);
	return mtd_device_register(mtd, NULL, 0);
}

/*
 * One piece at a time, so that remove waits for one read on the wire at
 * most. @retlen counts the pieces read before an error.
 */
static int mtd_obmf_read(struct mtd_info *mtd, loff_t from, size_t len,
			 size_t *retlen, u_char *buf)
{
	struct mtd_obmf *mo = mtd->priv;
	size_t n;
	int ret;

	for (; len; from += n, buf += n, len -= n) {
		n = min(len, mo->piece);
		if (mutex_lock_killable(&mo->lock))
			return -EINTR;
		ret = mo->md ? mtd_obmf_memdev_read(mo->md, from, buf, n) :
			       -ENODEV;
		mutex_unlock(&mo->lock);
		if (ret)
			return ret;
		*retlen += n;
	}
	return 0;
}

static void mtd_obmf_release(struct kref *kref)
{
	struct mtd_obmf *mo = container_of(kref, struct mtd_obmf, refcnt);

	mutex_destroy(&mo->lock);
	kfree(mo->name);
	kfree(mo);
}

/* Before 7.3 the core passes a partition here, which has no priv */
static int mtd_obmf_get_device(struct mtd_info *mtd)
{
	struct mtd_obmf *mo = mtd_get_master(mtd)->priv;

	kref_get(&mo->refcnt);
	return 0;
}

static void mtd_obmf_put_device(struct mtd_info *mtd)
{
	struct mtd_obmf *mo = mtd_get_master(mtd)->priv;

	kref_put(&mo->refcnt, mtd_obmf_release);
}

static int mtd_obmf_probe(struct auxiliary_device *adev,
			  const struct auxiliary_device_id *id)
{
	struct f_obmf_memdev *md =
		container_of(adev, struct f_obmf_memdev, adev);
	struct mtd_obmf *mo;
	int ret;

	/*
	 * OBMF-ICP 1.0.0, 5.15.2, Table 87: a memory not declared WRITEABLE
	 * is read only and needs no erase, whatever NO_ERASE says. A
	 * writeable one would need Memory Write (and Erase without
	 * NO_ERASE), which this driver does not send.
	 */
	if (md->capabilities & OBMF_MEMDEV_CAP_WRITEABLE)
		return dev_err_probe(&adev->dev, -EOPNOTSUPP,
				     "writeable memory not supported\n");
	if (!md->max_read_size)
		return dev_err_probe(&adev->dev, -EINVAL, "no read size\n");

	mo = kzalloc_obj(*mo, GFP_KERNEL);
	if (!mo)
		return -ENOMEM;
	kref_init(&mo->refcnt);
	mutex_init(&mo->lock);
	mo->md = md;
	mo->piece = md->max_read_size;

	/*
	 * Named after the channel; with no channel name the MTD core names it
	 * after the auxiliary device
	 */
	if (md->name[0]) {
		mo->name = kstrndup(md->name, sizeof(md->name), GFP_KERNEL);
		if (!mo->name) {
			kref_put(&mo->refcnt, mtd_obmf_release);
			return -ENOMEM;
		}
		mo->mtd.name = mo->name;
	}
	mo->mtd.owner = THIS_MODULE;
	mo->mtd.dev.parent = &adev->dev;
	mo->mtd.type = MTD_ROM;
	mo->mtd.flags = MTD_NO_ERASE;
	mo->mtd.size = md->size;
	mo->mtd.erasesize = md->erase_size;
	mo->mtd.writesize = 1;
	mo->mtd.priv = mo;
	mo->mtd._read = mtd_obmf_read;
	mo->mtd._get_device = mtd_obmf_get_device;
	mo->mtd._put_device = mtd_obmf_put_device;

	ret = mtd_obmf_register(&mo->mtd);
	if (ret) {
		kref_put(&mo->refcnt, mtd_obmf_release);
		return ret;
	}
	auxiliary_set_drvdata(adev, mo);
	return 0;
}

/*
 * An MTD user keeps @mo until its last put; its reads fail with -ENODEV
 * from here on. Taking the lock waits for the read on the wire, which
 * the function ends at once when the channel goes offline.
 */
static void mtd_obmf_remove(struct auxiliary_device *adev)
{
	struct mtd_obmf *mo = auxiliary_get_drvdata(adev);

	mtd_device_unregister(&mo->mtd);
	scoped_guard(mutex, &mo->lock)
		mo->md = NULL;
	kref_put(&mo->refcnt, mtd_obmf_release);
}

static const struct auxiliary_device_id mtd_obmf_ids[] = {
	{ .name = "usb_f_obmf.memdev" },
	{}
};
MODULE_DEVICE_TABLE(auxiliary, mtd_obmf_ids);

static struct auxiliary_driver mtd_obmf_driver = {
	.probe = mtd_obmf_probe,
	.remove = mtd_obmf_remove,
	.id_table = mtd_obmf_ids,
};

#if IS_ENABLED(CONFIG_MTD_OBMF_KUNIT_TEST)
#include "tests/mtd_obmf_kunit.c"
#endif

module_auxiliary_driver(mtd_obmf_driver);

MODULE_DESCRIPTION("MTD device of the USB gadget function obmf");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("OBMF");
