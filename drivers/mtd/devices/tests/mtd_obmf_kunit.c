// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit cases for the MTD driver of the obmf gadget function's memory
 * device, included by mtd_obmf.c for its static functions. The driver
 * binds a fake auxiliary device of the function's name; a stand-in for the
 * function answers its reads.
 */

#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <kunit/test-bug.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/kthread.h>
#include <linux/mtd/partitions.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/workqueue.h>

/* The number of a gadget's device that the cases stand for */
#define MTD_OBMF_TEST_ID 4094
#define MTD_OBMF_TEST_NAME "usb_f_obmf.memdev.4094"
/* MAX_READ_SIZE of the device */
#define MTD_OBMF_TEST_PIECE 512

struct mtd_obmf_test {
	struct device *parent;
	struct f_obmf_memdev *md;
	/* what the stand-in returns: 0 with data, or this errno */
	int err;
	int nreads;
	u32 last_off;
	size_t last_len;
	/* the read at which the stand-in has the device removed */
	int del_at;
	struct work_struct del_work;
	struct completion del_started;
	/* the channel's name, none if NULL */
	const char *name;
};

static void mtd_obmf_test_del(void *data);

/* The device removed by another thread, as when the channel goes offline */
static void mtd_obmf_test_del_work(struct work_struct *work)
{
	struct mtd_obmf_test *t =
		container_of(work, struct mtd_obmf_test, del_work);

	complete(&t->del_started);
	mtd_obmf_test_del(t);
}

static int mtd_obmf_test_read(struct f_obmf_memdev *md, u32 offset, void *buf,
			      size_t len)
{
	struct mtd_obmf_test *t = kunit_get_current_test()->priv;
	u8 *p = buf;
	size_t i;

	t->nreads++;
	t->last_off = offset;
	t->last_len = len;
	if (t->del_at && t->nreads == t->del_at) {
		/* Remove waits for this read */
		schedule_work(&t->del_work);
		wait_for_completion_timeout(&t->del_started, HZ);
		msleep(20);
	} else if (t->del_at && t->nreads > t->del_at) {
		/* A read on the wire takes time */
		usleep_range(1000, 2000);
	}
	if (t->err)
		return t->err;
	for (i = 0; i < len; i++)
		p[i] = (offset + i) ^ 0x5a;
	return 0;
}

static int mtd_obmf_test_child(struct device *dev, void *data)
{
	struct mtd_info **mtd = data;

	if (!dev->type || strcmp(dev->type->name, "mtd"))
		return 0;
	*mtd = dev_get_drvdata(dev);
	return 1;
}

/* The MTD device under @parent, as user space finds it under its device */
static struct mtd_info *mtd_obmf_test_find(struct device *parent)
{
	struct mtd_info *mtd = NULL;

	device_for_each_child(parent, &mtd, mtd_obmf_test_child);
	return mtd;
}

static void mtd_obmf_test_release(struct device *dev)
{
	kfree(container_of(to_auxiliary_dev(dev), struct f_obmf_memdev, adev));
}

/* The function deletes the device, as when the channel goes offline */
static void mtd_obmf_test_del(void *data)
{
	struct mtd_obmf_test *t = data;

	if (!t->md)
		return;
	auxiliary_device_delete(&t->md->adev);
	auxiliary_device_uninit(&t->md->adev);
	t->md = NULL;
}

/* The function adds the device, as when the channel goes online */
static struct mtd_obmf *mtd_obmf_test_online(struct kunit *test, u32 caps,
					     u32 max_read)
{
	struct mtd_obmf_test *t = test->priv;
	struct f_obmf_memdev *md;
	int ret;

	md = kzalloc_obj(*md, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, md);
	md->size = SZ_64K;
	md->erase_size = SZ_4K;
	md->capabilities = caps;
	md->max_read_size = max_read;
	if (t->name)
		strscpy(md->name, t->name);
	md->adev.name = "memdev";
	md->adev.id = MTD_OBMF_TEST_ID;
	md->adev.dev.parent = t->parent;
	md->adev.dev.release = mtd_obmf_test_release;
	ret = auxiliary_device_init(&md->adev);
	if (ret)
		kfree(md);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ret = __auxiliary_device_add(&md->adev, "usb_f_obmf");
	if (ret)
		auxiliary_device_uninit(&md->adev);
	KUNIT_ASSERT_EQ(test, ret, 0);
	t->md = md;
	return auxiliary_get_drvdata(&md->adev);
}

/* The stand-in and the gadget's device; the device is deleted at the end */
static struct mtd_obmf_test *mtd_obmf_test_init(struct kunit *test)
{
	struct mtd_obmf_test *t;

	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);
	test->priv = t;
	INIT_WORK(&t->del_work, mtd_obmf_test_del_work);
	init_completion(&t->del_started);
	kunit_activate_static_stub(test, mtd_obmf_memdev_read,
				   mtd_obmf_test_read);
	t->parent = kunit_device_register(test, "mtd_obmf_test_gadget");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t->parent);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, mtd_obmf_test_del, t));
	return t;
}

/* The driver's state if it bound */
static struct mtd_obmf *mtd_obmf_test_add(struct kunit *test, u32 caps)
{
	mtd_obmf_test_init(test);
	return mtd_obmf_test_online(test, caps, MTD_OBMF_TEST_PIECE);
}

/*
 * A read-only MTD device named after the auxiliary device, its child,
 * owned by this module, sized as the memory; registered while bound
 */
static void mtd_obmf_test_register(struct kunit *test)
{
	struct mtd_obmf *mo = mtd_obmf_test_add(test, 0);
	struct mtd_obmf_test *t = test->priv;
	struct mtd_info *mtd;

	KUNIT_ASSERT_NOT_NULL(test, mo);
	mtd = &mo->mtd;
	KUNIT_EXPECT_EQ(test, mtd->type, MTD_ROM);
	KUNIT_EXPECT_EQ(test, mtd->flags, MTD_NO_ERASE);
	KUNIT_EXPECT_FALSE(test, mtd->flags & MTD_WRITEABLE);
	KUNIT_EXPECT_EQ(test, mtd->size, SZ_64K);
	KUNIT_EXPECT_EQ(test, mtd->erasesize, SZ_4K);
	KUNIT_EXPECT_EQ(test, mtd->writesize, 1);
	KUNIT_EXPECT_STREQ(test, mtd->name, MTD_OBMF_TEST_NAME);
	KUNIT_EXPECT_PTR_EQ(test, mtd->owner, THIS_MODULE);
	KUNIT_EXPECT_PTR_EQ(test, mtd->dev.parent, &t->md->adev.dev);
	KUNIT_EXPECT_PTR_EQ(test, mtd_obmf_test_find(&t->md->adev.dev), mtd);
	KUNIT_EXPECT_NULL(test, mtd->_write);
	KUNIT_EXPECT_NULL(test, mtd->_erase);

	mtd = get_mtd_device_nm(MTD_OBMF_TEST_NAME);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mtd);
	KUNIT_EXPECT_PTR_EQ(test, mtd, &mo->mtd);
	put_mtd_device(mtd);

	mtd_obmf_test_del(t);
	mtd = get_mtd_device_nm(MTD_OBMF_TEST_NAME);
	KUNIT_EXPECT_TRUE(test, IS_ERR(mtd));
	KUNIT_EXPECT_EQ(test, t->nreads, 0);
}

/* OBMF-ICP 1.0.0, 5.15.2, Table 87: no write path, so WRITEABLE is refused */
static void mtd_obmf_test_writeable(struct kunit *test)
{
	struct mtd_obmf *mo;

	mo = mtd_obmf_test_add(test, OBMF_MEMDEV_CAP_WRITEABLE |
					     OBMF_MEMDEV_CAP_NO_ERASE);
	KUNIT_EXPECT_NULL(test, mo);
	KUNIT_EXPECT_TRUE(test, IS_ERR(get_mtd_device_nm(MTD_OBMF_TEST_NAME)));
}

/*
 * mtd_read() in reads of the function of at most MAX_READ_SIZE, every byte
 * from the function
 */
static void mtd_obmf_test_read_pieces(struct kunit *test)
{
	struct mtd_obmf *mo = mtd_obmf_test_add(test, 0);
	struct mtd_obmf_test *t = test->priv;
	static const struct {
		loff_t from;
		size_t len;
		/* the function's reads, and the last one */
		int nreads;
		u32 last_off;
		size_t last_len;
	} p[] = {
		{ 0, 100, 1, 0, 100 },
		{ 100, 1000, 2, 612, 488 },
		{ SZ_64K - 10, 10, 1, SZ_64K - 10, 10 },
		{ 0, 3 * MTD_OBMF_TEST_PIECE, 3, 2 * MTD_OBMF_TEST_PIECE,
		  MTD_OBMF_TEST_PIECE },
	};
	u8 *buf = kunit_kzalloc(test, 3 * MTD_OBMF_TEST_PIECE, GFP_KERNEL);
	size_t retlen, i, j;
	int n;

	KUNIT_ASSERT_NOT_NULL(test, mo);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	KUNIT_EXPECT_EQ(test, mo->piece, MTD_OBMF_TEST_PIECE);
	for (i = 0; i < ARRAY_SIZE(p); i++) {
		retlen = 0;
		n = t->nreads;
		KUNIT_EXPECT_EQ(test,
				mtd_read(&mo->mtd, p[i].from, p[i].len, &retlen,
					 buf),
				0);
		KUNIT_EXPECT_EQ(test, retlen, p[i].len);
		KUNIT_EXPECT_EQ(test, t->nreads - n, p[i].nreads);
		KUNIT_EXPECT_EQ(test, t->last_off, p[i].last_off);
		KUNIT_EXPECT_EQ(test, t->last_len, p[i].last_len);
		for (j = 0; j < p[i].len; j++)
			KUNIT_ASSERT_EQ_MSG(test, buf[j],
					    (u8)((p[i].from + j) ^ 0x5a),
					    "read %zu byte %zu", i, j);
	}

	/* Past the end: the MTD core refuses it before the driver */
	n = t->nreads;
	KUNIT_EXPECT_EQ(test, mtd_read(&mo->mtd, SZ_64K - 4, 8, &retlen, buf),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, t->nreads, n);
}

/* A write and an erase are refused before the driver */
static void mtd_obmf_test_refused(struct kunit *test)
{
	struct mtd_obmf *mo = mtd_obmf_test_add(test, 0);
	struct mtd_obmf_test *t = test->priv;
	struct erase_info ei = { .addr = 0, .len = SZ_4K };
	u8 buf[4] = {};
	size_t retlen = 0;

	KUNIT_ASSERT_NOT_NULL(test, mo);
	KUNIT_EXPECT_EQ(test, mtd_write(&mo->mtd, 0, 4, &retlen, buf), -EROFS);
	KUNIT_EXPECT_EQ(test, retlen, 0);
	/* No _erase: the core says so before it checks MTD_WRITEABLE */
	KUNIT_EXPECT_EQ(test, mtd_erase(&mo->mtd, &ei), -ENOTSUPP);
	KUNIT_EXPECT_EQ(test, t->nreads, 0);
}

/* Every errno of the function's read reaches the MTD user unchanged */
static void mtd_obmf_test_errnos(struct kunit *test)
{
	static const int errs[] = { -EBUSY, -ETIMEDOUT, -ENODEV, -EINTR, -EIO };
	struct mtd_obmf *mo = mtd_obmf_test_add(test, 0);
	struct mtd_obmf_test *t = test->priv;
	size_t retlen;
	u8 buf[16];
	int i, ret;

	KUNIT_ASSERT_NOT_NULL(test, mo);
	for (i = 0; i < ARRAY_SIZE(errs); i++) {
		t->err = errs[i];
		retlen = 0;
		ret = mtd_read(&mo->mtd, 0, sizeof(buf), &retlen, buf);
		KUNIT_EXPECT_EQ(test, ret, errs[i]);
		KUNIT_EXPECT_EQ(test, retlen, 0);
	}
	KUNIT_EXPECT_EQ(test, t->nreads, ARRAY_SIZE(errs));
}

/* The MTD device named @name is @mtd; false if there is none */
static bool mtd_obmf_test_named(struct kunit *test, const char *name,
				struct mtd_info *mtd)
{
	struct mtd_info *m = get_mtd_device_nm(name);

	if (IS_ERR(m))
		return false;
	KUNIT_EXPECT_PTR_EQ(test, m, mtd);
	put_mtd_device(m);
	return true;
}

/*
 * Removed while a user holds the MTD device: the user's reads fail with
 * -ENODEV and never reach the function, and its last put frees the
 * driver's state (KASAN). The device found under the gadget's device is
 * the new one once the channel is online again. Without
 * CONFIG_MTD_PARTITIONED_MASTER the held device is unregistered at once;
 * with it, it stays registered, under its name too, until the last put.
 */
static void mtd_obmf_test_remove_held(struct kunit *test)
{
	struct mtd_obmf *mo = mtd_obmf_test_add(test, 0);
	struct mtd_obmf_test *t = test->priv;
	bool pm = IS_ENABLED(CONFIG_MTD_PARTITIONED_MASTER);
	struct mtd_obmf *mo2;
	struct mtd_info *mtd;
	size_t retlen = 0;
	u8 buf[4];

	KUNIT_ASSERT_NOT_NULL(test, mo);
	mtd = get_mtd_device(&mo->mtd, -1);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mtd);
	KUNIT_EXPECT_EQ(test, kref_read(&mo->refcnt), 2);
	KUNIT_EXPECT_EQ(test, mtd_read(mtd, 0, 4, &retlen, buf), 0);
	KUNIT_EXPECT_PTR_EQ(test, mtd_obmf_test_find(&t->md->adev.dev), mtd);

	mtd_obmf_test_del(t);
	KUNIT_EXPECT_EQ(test,
			mtd_obmf_test_named(test, MTD_OBMF_TEST_NAME, mtd), pm);
	KUNIT_EXPECT_EQ(test, kref_read(&mo->refcnt), 1);
	KUNIT_EXPECT_NULL(test, mo->md);
	KUNIT_EXPECT_EQ(test, mtd_read(mtd, 0, 4, &retlen, buf), -ENODEV);
	KUNIT_EXPECT_EQ(test, t->nreads, 1);

	/* Online again while held: the new device under the new parent */
	mo2 = mtd_obmf_test_online(test, 0, MTD_OBMF_TEST_PIECE);
	KUNIT_ASSERT_NOT_NULL(test, mo2);
	KUNIT_EXPECT_PTR_EQ(test, mtd_obmf_test_find(&t->md->adev.dev),
			    &mo2->mtd);
	if (!pm)
		KUNIT_EXPECT_TRUE(test,
				  mtd_obmf_test_named(test, MTD_OBMF_TEST_NAME,
						      &mo2->mtd));
	KUNIT_EXPECT_EQ(test, mtd_read(&mo2->mtd, 0, 4, &retlen, buf), 0);
	KUNIT_EXPECT_EQ(test, mtd_read(mtd, 0, 4, &retlen, buf), -ENODEV);

	/* The last put: only the new one is left */
	put_mtd_device(mtd);
	KUNIT_EXPECT_TRUE(test, mtd_obmf_test_named(test, MTD_OBMF_TEST_NAME,
						    &mo2->mtd));
	mtd_obmf_test_del(t);
	KUNIT_EXPECT_FALSE(test,
			   mtd_obmf_test_named(test, MTD_OBMF_TEST_NAME, NULL));
}

/*
 * Removed during a long read: remove waits for the read on the wire, not
 * for the whole range; the reader gets -ENODEV for the rest
 */
static void mtd_obmf_test_remove_reading(struct kunit *test)
{
	struct mtd_obmf *mo = mtd_obmf_test_add(test, 0);
	struct mtd_obmf_test *t = test->priv;
	size_t len = 16 * MTD_OBMF_TEST_PIECE, retlen = 0;
	struct mtd_info *mtd;
	u8 *buf;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, mo);
	buf = kunit_kzalloc(test, len, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	mtd = get_mtd_device(&mo->mtd, -1);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mtd);

	t->del_at = 1;
	ret = mtd_read(mtd, 0, len, &retlen, buf);
	flush_work(&t->del_work);
	KUNIT_EXPECT_EQ(test, ret, -ENODEV);
	KUNIT_EXPECT_LT(test, t->nreads, 16);
	KUNIT_EXPECT_EQ(test, retlen, (size_t)t->nreads * MTD_OBMF_TEST_PIECE);
	KUNIT_EXPECT_NULL(test, t->md);
	KUNIT_EXPECT_NULL(test, mo->md);
	put_mtd_device(mtd);
}

/*
 * A partition of the device, opened as /dev/mtdN would be: the driver's
 * state is held through the master, whatever the core passes
 */
static void mtd_obmf_test_partition(struct kunit *test)
{
	struct mtd_obmf *mo = mtd_obmf_test_add(test, 0);
	struct mtd_info *p;
	size_t retlen = 0;
	u8 buf[4];

	KUNIT_ASSERT_NOT_NULL(test, mo);
	KUNIT_ASSERT_EQ(test,
			mtd_add_partition(&mo->mtd, "mtd_obmf_test_part", SZ_4K,
					  SZ_4K),
			0);
	p = list_first_entry(&mo->mtd.partitions, struct mtd_info, part.node);
	KUNIT_ASSERT_STREQ(test, p->name, "mtd_obmf_test_part");
	KUNIT_ASSERT_EQ(test, __get_mtd_device(p), 0);
	KUNIT_EXPECT_EQ(test, kref_read(&mo->refcnt), 2);
	KUNIT_EXPECT_EQ(test, mtd_read(p, 0, 4, &retlen, buf), 0);
	KUNIT_EXPECT_EQ(test, buf[0], (u8)(SZ_4K ^ 0x5a));
	__put_mtd_device(p);
	KUNIT_EXPECT_EQ(test, kref_read(&mo->refcnt), 1);
}

static int mtd_obmf_test_register_fails(struct mtd_info *mtd)
{
	return -ENOMEM;
}

/*
 * A device the driver cannot serve: no read size, or the MTD device not
 * registered; nothing is left registered, the state is freed (KASAN)
 */
static void mtd_obmf_test_probe_fails(struct kunit *test)
{
	struct mtd_obmf_test *t = mtd_obmf_test_init(test);

	KUNIT_EXPECT_NULL(test, mtd_obmf_test_online(test, 0, 0));
	KUNIT_EXPECT_NULL(test, mtd_obmf_test_find(&t->md->adev.dev));
	mtd_obmf_test_del(t);

	kunit_activate_static_stub(test, mtd_obmf_register,
				   mtd_obmf_test_register_fails);
	KUNIT_EXPECT_NULL(test,
			  mtd_obmf_test_online(test, 0, MTD_OBMF_TEST_PIECE));
	KUNIT_EXPECT_NULL(test, mtd_obmf_test_find(&t->md->adev.dev));
	KUNIT_EXPECT_FALSE(test,
			   mtd_obmf_test_named(test, MTD_OBMF_TEST_NAME, NULL));
	KUNIT_EXPECT_EQ(test, t->nreads, 0);
}

struct mtd_obmf_test_reader {
	struct kunit *test;
	struct mtd_info *mtd;
	struct completion done;
	bool started;
	int ret;
	u8 buf[16];
};

static int mtd_obmf_test_reader_fn(void *data)
{
	struct mtd_obmf_test_reader *r = data;
	size_t retlen = 0;

	/* The function's stand-in is the case's */
	current->kunit_test = r->test;
	allow_signal(SIGKILL);
	WRITE_ONCE(r->started, true);
	r->ret = mtd_read(r->mtd, 0, sizeof(r->buf), &retlen, r->buf);
	/* For every wait: a wait that ends uses up one complete() */
	complete_all(&r->done);
	return 0;
}

/* A reader waiting for another's read of the device can be killed */
static void mtd_obmf_test_read_killed(struct kunit *test)
{
	struct mtd_obmf *mo = mtd_obmf_test_add(test, 0);
	struct mtd_obmf_test *t = test->priv;
	struct mtd_obmf_test_reader *r;
	struct task_struct *task;
	bool prompt;
	int i;

	KUNIT_ASSERT_NOT_NULL(test, mo);
	r = kzalloc_obj(*r, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, r);
	r->test = test;
	r->mtd = &mo->mtd;
	init_completion(&r->done);
	mutex_lock(&mo->lock);
	task = kthread_create(mtd_obmf_test_reader_fn, r, "mtd_obmf_test_rd");
	if (IS_ERR(task)) {
		mutex_unlock(&mo->lock);
		kfree(r);
		KUNIT_FAIL(test, "no reader thread: %pe", task);
		return;
	}
	get_task_struct(task);
	wake_up_process(task);
	for (i = 0; i < 2000 && !READ_ONCE(r->started); i++)
		usleep_range(500, 1000);
	send_sig(SIGKILL, task, 1);
	prompt = wait_for_completion_timeout(&r->done, HZ / 2);
	mutex_unlock(&mo->lock);
	/* Bounded: a reader still running fails the case and keeps @r */
	if (!wait_for_completion_timeout(&r->done, 3 * HZ)) {
		KUNIT_FAIL(test, "reader did not end");
		return;
	}
	put_task_struct(task);
	KUNIT_EXPECT_TRUE(test, prompt);
	KUNIT_EXPECT_EQ(test, r->ret, -EINTR);
	KUNIT_EXPECT_EQ(test, t->nreads, 0);
	kfree(r);
}

/*
 * The MTD device's name is the channel's, which stays
 * valid until the last put of a device held past its remove (KASAN);
 * with no channel name it is the auxiliary device's (the register case)
 */
static void mtd_obmf_test_channel_name(struct kunit *test)
{
	struct mtd_obmf_test *t = mtd_obmf_test_init(test);
	struct mtd_obmf *mo;
	struct mtd_info *mtd;

	t->name = "fru";
	mo = mtd_obmf_test_online(test, 0, MTD_OBMF_TEST_PIECE);
	KUNIT_ASSERT_NOT_NULL(test, mo);
	KUNIT_EXPECT_STREQ(test, mo->mtd.name, "fru");
	KUNIT_EXPECT_FALSE(test,
			   mtd_obmf_test_named(test, MTD_OBMF_TEST_NAME, NULL));
	mtd = get_mtd_device_nm("fru");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mtd);
	KUNIT_EXPECT_PTR_EQ(test, mtd, &mo->mtd);
	mtd_obmf_test_del(t);
	KUNIT_EXPECT_STREQ(test, mtd->name, "fru");
	put_mtd_device(mtd);
	KUNIT_EXPECT_FALSE(test, mtd_obmf_test_named(test, "fru", NULL));
}

static struct kunit_case mtd_obmf_test_cases[] = {
	KUNIT_CASE(mtd_obmf_test_register),
	KUNIT_CASE(mtd_obmf_test_channel_name),
	KUNIT_CASE(mtd_obmf_test_writeable),
	KUNIT_CASE(mtd_obmf_test_read_pieces),
	KUNIT_CASE(mtd_obmf_test_refused),
	KUNIT_CASE(mtd_obmf_test_errnos),
	KUNIT_CASE(mtd_obmf_test_read_killed),
	KUNIT_CASE(mtd_obmf_test_remove_held),
	KUNIT_CASE(mtd_obmf_test_remove_reading),
	KUNIT_CASE(mtd_obmf_test_partition),
	KUNIT_CASE(mtd_obmf_test_probe_fails),
	{}
};

static struct kunit_suite mtd_obmf_test_suite = {
	.name = "mtd_obmf",
	.test_cases = mtd_obmf_test_cases,
};

kunit_test_suite(mtd_obmf_test_suite);
