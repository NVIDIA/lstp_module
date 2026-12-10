// SPDX-License-Identifier: GPL-2.0-only
/*
 * OBMF-ICP over USB: function device registry
 *
 * One auxiliary device per discovered channel whose type and role have a
 * function driver, named after the type.
 */

#include <kunit/static_stub.h>
#include <linux/acpi.h>
#include <linux/auxiliary_bus.h>
#include <linux/debugfs.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/idr.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>

#include "obmf-core.h"

struct obmf_fdev_type {
	u8 type;
	u8 role;
	const char *name;
	const char *node;
	const char *test_name;
};

static const struct obmf_fdev_type obmf_fdev_types[] = {
	{ OBMF_TYPE_GPIO, OBMF_ROLE_PRODUCER, "gpio", "gpio", "test-gpio" },
	{ OBMF_TYPE_I2C_CONTROLLER, OBMF_ROLE_PRODUCER, "i2c", "i2c",
	  "test-i2c" },
	{ OBMF_TYPE_SERIAL, OBMF_ROLE_PRODUCER, "serial", "serial",
	  "test-serial" },
	{ OBMF_TYPE_SERIAL, OBMF_ROLE_SYMMETRIC, "serial", "serial",
	  "test-serial" },
	{ OBMF_TYPE_SPI, OBMF_ROLE_PRODUCER, "spi", "spi", "test-spi" },
	{ OBMF_TYPE_MEMDEV, OBMF_ROLE_CONSUMER, "memdev_host", "memdev",
	  "test-memdev_host" },
	{ OBMF_TYPE_MMIO, OBMF_ROLE_PRODUCER, "mmio", "mmio", "test-mmio" },
};

static DEFINE_IDA(obmf_ida);

static const struct obmf_fdev_type *obmf_fdev_type_of(u8 type, u8 role)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(obmf_fdev_types); i++)
		if (obmf_fdev_types[i].type == type &&
		    obmf_fdev_types[i].role == role)
			return &obmf_fdev_types[i];
	return NULL;
}

static const struct obmf_fdev_type *obmf_fdev_type(struct obmf_channel *ch)
{
	return obmf_fdev_type_of(ch->info.type, ch->info.role);
}

/* Whether a function driver of the host serves a channel of @type, @role */
bool obmf_fdev_serves(u8 type, u8 role)
{
	return obmf_fdev_type_of(type, role);
}

static ssize_t name_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct obmf_fdev *fdev = to_obmf_fdev(to_auxiliary_dev(dev));

	return sysfs_emit(buf, "%s\n", fdev->info->name);
}
static DEVICE_ATTR_RO(name);

static ssize_t channel_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct obmf_fdev *fdev = to_obmf_fdev(to_auxiliary_dev(dev));

	return sysfs_emit(buf, "%u\n", fdev->info->number);
}
static DEVICE_ATTR_RO(channel);

static struct attribute *obmf_fdev_attrs[] = { &dev_attr_name.attr,
					       &dev_attr_channel.attr, NULL };
ATTRIBUTE_GROUPS(obmf_fdev);

/* The interface's driver data is the transport */
static ssize_t intf_name_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	struct obmf_transport *tp = dev_get_drvdata(dev);
	struct obmf_core *core = tp->core;

	/* Probe returns before discovery: empty until the table is set */
	if (!smp_load_acquire(&core->table))
		return sysfs_emit(buf, "\n");
	return sysfs_emit(buf, "%s\n", core->device_name);
}

static struct device_attribute dev_attr_intf_name =
	__ATTR(name, 0444, intf_name_show, NULL);

/* What a platform acts on; a change wakes poll() and sends a uevent */
static ssize_t intf_state_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct obmf_transport *tp = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n",
			  obmf_intf_state_name(obmf_core_intf_state(tp->core)));
}

static struct device_attribute dev_attr_intf_state =
	__ATTR(state, 0444, intf_state_show, NULL);

static struct attribute *obmf_intf_attrs[] = { &dev_attr_intf_name.attr,
					       &dev_attr_intf_state.attr,
					       NULL };

static const struct attribute_group obmf_intf_group = {
	.name = "obmf",
	.attrs = obmf_intf_attrs,
};

const struct attribute_group *obmf_intf_groups[] = { &obmf_intf_group, NULL };

static void obmf_fdev_release(struct device *dev)
{
	struct obmf_fdev *fdev = to_obmf_fdev(to_auxiliary_dev(dev));

	fwnode_handle_put(dev_fwnode(dev));
	ida_free(&obmf_ida, fdev->adev.id);
	kfree(fdev);
}

#ifdef CONFIG_ACPI
/*
 * An ACPI object carries no class: it matches on its _ADR alone. The
 * channel objects are children of the transport's object, which is the
 * child of the companion whose _ADR is the transport's; without a present
 * one, no channel is described.
 */
static struct fwnode_handle *obmf_find_acpi_node(struct obmf_core *core,
						 struct fwnode_handle *parent,
						 u32 number)
{
	struct acpi_device *adev;

	adev = acpi_find_child_by_adr(to_acpi_device_node(parent),
				      core->tp->acpi_adr);
	if (!adev || !fwnode_device_is_available(acpi_fwnode_handle(adev)))
		return NULL;
	adev = acpi_find_child_by_adr(adev, number);
	return adev ? acpi_fwnode_handle(adev) : NULL;
}
#else
static struct fwnode_handle *obmf_find_acpi_node(struct obmf_core *core,
						 struct fwnode_handle *parent,
						 u32 number)
{
	return NULL;
}
#endif

static bool obmf_node_fits(struct obmf_core *core, struct obmf_channel *ch,
			   const char *class, struct fwnode_handle *node)
{
	u32 reg;

	if (fwnode_property_read_u32(node, "reg", &reg) ||
	    reg != ch->info.number)
		return false;
	if (fwnode_name_eq(node, class))
		return true;
	obmf_bind_warn(core, "channel %u: node %pfwP ignored\n",
		       ch->info.number, node);
	return false;
}

/*
 * The child node of the interface for the channel: on ACPI the object
 * whose _ADR is the channel number, below the transport's object (see
 * obmf_find_acpi_node()), else the node whose reg is and whose
 * name is the channel's class. The fwnode iterator skips disabled OF
 * nodes and ACPI objects that are not present, so those children are
 * walked directly: such a node means the channel gets no device.
 */
static struct fwnode_handle *obmf_match_node(struct obmf_core *core,
					     struct obmf_channel *ch,
					     const char *class)
{
	struct fwnode_handle *parent = dev_fwnode(core->dev);
	struct fwnode_handle *node = NULL;

	if (!parent || !class)
		return NULL;
	if (is_acpi_node(parent)) {
		node = obmf_find_acpi_node(core, parent, ch->info.number);
	} else if (is_of_node(parent)) {
		for_each_child_of_node_scoped(to_of_node(parent), np) {
			if (obmf_node_fits(core, ch, class,
					   of_fwnode_handle(np))) {
				node = of_fwnode_handle(no_free_ptr(np));
				break;
			}
		}
	} else {
		fwnode_for_each_child_node_scoped(parent, child) {
			if (obmf_node_fits(core, ch, class, child)) {
				node = no_free_ptr(child);
				break;
			}
		}
	}
	if (node && !fwnode_device_is_available(node)) {
		fwnode_handle_put(node);
		return ERR_PTR(-ENODEV);
	}
	return node;
}

/* Bind step 5: firmware nodes, then the channel table goes live */
void obmf_bus_publish(struct obmf_core *core)
{
	const struct obmf_fdev_type *t;
	struct fwnode_handle *node;
	struct obmf_channel *ch;
	int i;

	for (i = 1; i < OBMF_NR_CHANNELS; i++) {
		ch = core->chans[i];
		t = ch ? obmf_fdev_type(ch) : NULL;
		if (!t)
			continue;
		node = obmf_match_node(core, ch, t->node);
		if (IS_ERR(node))
			ch->no_device = true;
		else
			ch->fwnode = node;
	}
	/* Pairs with the receive path: the channels are complete */
	smp_store_release(&core->table, true);
}

static int obmf_fdev_add(struct obmf_core *core, struct obmf_channel *ch,
			 const struct obmf_fdev_type *t)
{
	struct auxiliary_device *adev;
	struct obmf_fdev *fdev;
	int ret;

	fdev = kzalloc_obj(*fdev, GFP_KERNEL);
	if (!fdev)
		return -ENOMEM;
	ret = ida_alloc(&obmf_ida, GFP_KERNEL);
	if (ret < 0) {
		kfree(fdev);
		return ret;
	}

	fdev->info = &ch->info;
	fdev->ch = ch;
	adev = &fdev->adev;
	adev->name = obmf_test_names(core->tp) ? t->test_name : t->name;
	adev->id = ret;
	adev->dev.parent = core->dev;
	adev->dev.release = obmf_fdev_release;
	adev->dev.groups = obmf_fdev_groups;
	device_set_node(&adev->dev, fwnode_handle_get(ch->fwnode));

	ret = auxiliary_device_init(adev);
	if (ret) {
		fwnode_handle_put(ch->fwnode);
		ida_free(&obmf_ida, adev->id);
		kfree(fdev);
		return ret;
	}
	ret = auxiliary_device_add(adev);
	if (ret) {
		auxiliary_device_uninit(adev);
		return ret;
	}
	ch->fdev = fdev;
	return 0;
}

static void obmf_debugfs_ch(struct obmf_core *core, struct obmf_channel *ch);

/* Bind step 6; a channel's debugfs directory comes with its device */
void obmf_bus_add(struct obmf_core *core)
{
	const struct obmf_fdev_type *t;
	struct obmf_channel *ch;
	int i, ret;

	for (i = 1; i < OBMF_NR_CHANNELS; i++) {
		ch = core->chans[i];
		if (!ch || ch->no_device)
			continue;
		t = obmf_fdev_type(ch);
		if (!t)
			continue;
		ret = obmf_fdev_add(core, ch, t);
		if (ret)
			obmf_bind_warn(core, "channel %d: no device: %pe\n", i,
				       ERR_PTR(ret));
		else
			obmf_debugfs_ch(core, ch);
	}
}

/* Unbind step 4, in reverse order of creation */
void obmf_bus_del(struct obmf_core *core)
{
	struct obmf_channel *ch;
	int i;

	for (i = OBMF_NR_CHANNELS - 1; i > 0; i--) {
		ch = core->chans[i];
		if (!ch || !ch->fdev)
			continue;
		auxiliary_device_delete(&ch->fdev->adev);
		auxiliary_device_uninit(&ch->fdev->adev);
		ch->fdev = NULL;
	}
}

/*
 * Remove steps 3 and 4. The flush comes first: a delivery still running
 * can keep its record after unpublish has returned.
 */
static void obmf_fdev_disable(void *data)
{
	struct obmf_fdev *fdev = data;
	struct obmf_channel *ch = fdev->ch;

	flush_work(&ch->work);
	obmf_ch_answer_leftovers(ch);
	obmf_ch_bufs_free(ch);
	ch->bound = false;
}

static int obmf_fdev_usable(struct obmf_fdev *fdev)
{
	int state = obmf_core_state(fdev->ch->core);

	if (WARN_ON_ONCE(!fdev->adev.dev.driver))
		return -EINVAL;
	if (state == OBMF_FAILED || state == OBMF_STOPPING ||
	    state == OBMF_STOPPED)
		return -ENODEV;
	return 0;
}

/**
 * devm_obmf_enable - first call of a function driver's probe
 * @fdev: the function device
 *
 * Allocates the channel's buffers, sized by its limits; until then a
 * device request on the channel gets the default answer. Books the steps
 * that end the binding: leftover device requests get the default answer,
 * the buffers are freed. A channel the host switches (obmf_ch_switched())
 * is switched on and off by its driver, with obmf_fdev_switch(), and off
 * by devm_obmf_publish() and at unbind where the device may have it on;
 * a reset of the channel after a lost answer is written by the driver's
 * channel_reset operation, with CHANNEL_ENABLE as the driver has it, or
 * by the core with it clear for a driver without one. The core switches
 * none on by itself. The device switches the others.
 * From here to the last step of the unbind the driver is bound.
 *
 * Return: 0 or a negative errno, -ENODEV once the device has stopped or
 * failed, -ENOMEM without memory for the buffers.
 */
int devm_obmf_enable(struct obmf_fdev *fdev)
{
	struct obmf_channel *ch = fdev->ch;
	int ret;

	ret = obmf_fdev_usable(fdev);
	if (ret)
		return ret;
	ret = obmf_ch_bufs_alloc(ch);
	if (ret)
		return ret;

	ch->bound = true;
	return devm_add_action_or_reset(&fdev->adev.dev, obmf_fdev_disable,
					fdev);
}
EXPORT_SYMBOL_NS_GPL(devm_obmf_enable, "OBMF");

static void obmf_fdev_unpublish(void *data)
{
	struct obmf_fdev *fdev = data;
	struct obmf_channel *ch = fdev->ch;

	scoped_guard(mutex, &ch->dispatch_lock) {
		ch->ops = NULL;
		ch->publisher = NULL;
	}
	/* A channel reset that read the ops calls its channel_reset */
	flush_work(&ch->reset_work);
}

/**
 * obmf_fdev_switch - switch the channel on or off on the device
 * @fdev: the function device
 * @on: the CHANNEL_ENABLE to write
 *
 * A channel the host switches (obmf_ch_switched(): one the device
 * consumes, on an OBMF-ICP device) is switched by its driver: on once
 * what the device consumes is there (OBMF-ICP 1.0.0, 4.3 step 2a), off
 * before the driver takes it away; the core switches it off at unbind,
 * and with a reset of the channel after a lost answer if the driver has
 * no channel_reset operation. Nothing for another channel, which the
 * device switches.
 *
 * In the 1.0.0 layout one channel 0 write. In the Errata 1 layout
 * (Errata 1 (3 Dec 2026), Issue 7, Table 65) the switch is an apply of
 * CHANNEL_ENABLE, written only while no configuration change of another
 * party is pending in CHANNEL_CONTROL or, on a device that can lock its
 * configuration and has not, in CONFIG_CONTROL, and taken once the
 * device's CHANNEL_ENABLED reads @on. A device whose
 * RUNTIME_CONFIG_SUPPORTED reads 0 switches the channel itself from then
 * on: the call writes nothing and returns 0, now and until a channel
 * reset the device confirms shows the runtime configuration available
 * again. While a change of another party is pending the call writes
 * nothing and returns -EAGAIN: a driver tries again later, and the
 * device is checked again 200 ms after the first refusal, then twice as
 * late each time up to 10 s, each call before then refused without a
 * check. Up to five channel 0 exchanges and a wait of up to a second
 * for the apply to complete.
 * Sleeps.
 *
 * After a channel reset the device did not confirm, a CHANNEL_RESET
 * still read 1 is taken for that reset, not yet done: the call writes
 * nothing and returns -EAGAIN, checked again in the same way. So is an
 * APPLY_CONFIGURATION still read 1 after a switch that failed once its
 * apply was written, taken for that apply with the CHANNEL_ENABLE a
 * switch on latched beside it.
 *
 * Return: 0; -EAGAIN while the device is suspended, while a
 * configuration change of another party is pending (the switch is
 * deferred), or while the host's own channel reset or apply is not done;
 * -EIO if the device did not take the switch; or the errno of a channel
 * 0 exchange that failed, -ETIMEDOUT if the apply did not complete in
 * time.
 */
int obmf_fdev_switch(struct obmf_fdev *fdev, bool on)
{
	struct obmf_channel *ch = fdev->ch;

	if (!obmf_ch_host_switched(ch))
		return 0;
	return obmf_ch_enable(ch, on);
}
EXPORT_SYMBOL_NS_GPL(obmf_fdev_switch, "OBMF");

/**
 * obmf_fdev_switched_on - whether the device may have the channel on
 * @fdev: the function device
 *
 * True from a switch on, answered or not (the device may have taken a
 * write whose answer was lost), until a switch off the device answered
 * (in the Errata 1 layout, one after which the device's CHANNEL_ENABLED
 * reads 0), or a reset of the channel the device answered with CHANNEL_ENABLE
 * clear, which switched it off (in the Errata 1 layout, a reset the
 * device confirmed after which CHANNEL_ENABLED reads 0); also when
 * discovery found the channel on and the publish's switch off failed.
 * In the Errata 1 layout a channel reset the device confirmed sets it to
 * CHANNEL_ENABLED as the reset last read it, whoever switches the
 * channel, and one the device did not confirm only sets it, when
 * CHANNEL_ENABLED reads 1; a switch's read that finds
 * RUNTIME_CONFIG_SUPPORTED 0 sets it to CHANNEL_ENABLED.
 * A driver switches the channel off first when this is true, before
 * what it serves changes.
 *
 * Return: true if the device may have the channel on.
 */
bool obmf_fdev_switched_on(struct obmf_fdev *fdev)
{
	return READ_ONCE(fdev->ch->may_be_on);
}
EXPORT_SYMBOL_NS_GPL(obmf_fdev_switched_on, "OBMF");

/**
 * obmf_fdev_flush - wait until the device requests read so far are done
 * @fdev: the function device
 *
 * Each request read from the device before the call has been delivered,
 * answered by the core, or dropped by a reset of the channel, as the
 * device drops it, when it returns; one the driver kept is still its
 * own. During a reset the requests are not delivered, and it returns
 * at once: what the device sent before the reset's answer is dropped.
 * A driver whose channel_reset operation writes the reset under the lock
 * it holds here sees that write after its own switches: the device's
 * requests after the reset's answer are new. Sleeps; not from the
 * device_request operation.
 */
void obmf_fdev_flush(struct obmf_fdev *fdev)
{
	KUNIT_STATIC_STUB_REDIRECT(obmf_fdev_flush, fdev);
	flush_work(&fdev->ch->work);
}
EXPORT_SYMBOL_NS_GPL(obmf_fdev_flush, "OBMF");

/*
 * The device learns that the host's driver of a channel it consumes is
 * gone. A device that does not answer holds the unbind for the requests
 * queued on channel 0 before it, each bounded, and for this request's
 * own wait twice: for a late reply's hold to end, then for its answer;
 * the core reports the failure and the unbind goes on. -ENODEV and
 * -ESHUTDOWN are not reported: the device is gone, or the core has
 * stopped it, before or during the write, and reported why. A switch
 * deferred for another party's configuration change (obmf_ch_apply()),
 * here and at the publish, is tried once, whatever the deferral's
 * interval, and logged as one line of its own: the channel is left as
 * the device has it. One put off for the host's own channel reset or
 * apply is not logged: the reset reported its failure, and the apply's
 * caller was told.
 */
static void obmf_fdev_switch_off(void *data)
{
	struct obmf_fdev *fdev = data;
	struct obmf_channel *ch = fdev->ch;
	struct device *dev = ch->core->dev;
	enum obmf_apply res;
	int ret;

	if (!READ_ONCE(ch->may_be_on) || !obmf_ch_host_switched(ch))
		return;
	res = obmf_ch_apply(ch, false, true, &ret);
	if (res == OBMF_APPLY_DEFERRED)
		dev_info(dev,
			 "channel %d: left on, other party's change pending\n",
			 ch->info.number);
	else if (ret && ret != -ENODEV && ret != -ESHUTDOWN &&
		 res != OBMF_APPLY_OWN)
		obmf_fdev_report(fdev, OBMF_EV_SWITCH_FAILED, 0, ret);
}

/**
 * devm_obmf_publish - last call of a function driver's probe
 * @fdev: the function device
 * @ops: device request operations, or NULL
 *
 * From here on device requests go to @ops; before, they get the default
 * answer. Needs devm_obmf_enable() first. A channel the host switches
 * (obmf_ch_switched(): DEVICE_ROLE 1 on an OBMF-ICP device) that the
 * device may have on, left so by an earlier binding, is switched off
 * now, and off again at unbind before the ops are cleared; its driver
 * switches it on with obmf_fdev_switch(). Other channels are left as
 * the device has them.
 *
 * Its undo is the first step of the unbind, after the driver's remove
 * callback. Requests of the teardown after it go out over the live
 * transport, each ending on its own timeout (obmf_request()), and
 * answers still go out.
 *
 * Return: 0 or a negative errno, -ENODEV once the device has stopped or
 * failed, -EINVAL before devm_obmf_enable().
 */
int devm_obmf_publish(struct obmf_fdev *fdev, const struct obmf_fdev_ops *ops)
{
	struct obmf_channel *ch = fdev->ch;
	int ret;

	if (WARN_ON_ONCE(!ch->bound))
		return -EINVAL;
	/* A stop after this check queues the failed operation behind it */
	scoped_guard(mutex, &ch->dispatch_lock) {
		ret = obmf_fdev_usable(fdev);
		if (!ret) {
			ch->ops = ops;
			ch->publisher = fdev;
		}
	}
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(&fdev->adev.dev, obmf_fdev_unpublish,
				       fdev);
	if (ret || !obmf_ch_switched(ch->core, ch->info.type, ch->info.role))
		return ret;

	/* Off first: nothing of this binding is there yet */
	obmf_fdev_switch_off(fdev);
	return devm_add_action_or_reset(&fdev->adev.dev, obmf_fdev_switch_off,
					fdev);
}
EXPORT_SYMBOL_NS_GPL(devm_obmf_publish, "OBMF");

/**
 * obmf_fdev_label - a name for what the function driver registers
 * @fdev: the function device
 * @buf: the label
 * @size: size of @buf
 *
 * "<device name>_<channel name>", the device name cut to fit; the channel
 * name alone, or the device name of @fdev, when the device gives fewer
 * names.
 */
void obmf_fdev_label(struct obmf_fdev *fdev, char *buf, size_t size)
{
	struct obmf_core *core = fdev->ch->core;
	const char *dname = core->device_name;
	const char *cname = fdev->info->name;
	size_t dlen, room;

	if (*dname && *cname && size > strlen(cname) + 2) {
		room = size - strlen(cname) - 2;
		dlen = strlen(dname);
		while (dlen > room || (dlen && (dname[dlen] & 0xc0) == 0x80))
			dlen--;
		snprintf(buf, size, "%.*s_%s", (int)dlen, dname, cname);
		return;
	}
	if (*cname) {
		dev_warn(&fdev->adev.dev, "no device name, label '%s'\n",
			 cname);
		strscpy(buf, cname, size);
		return;
	}
	dev_warn(&fdev->adev.dev, "no channel name, label '%s'\n",
		 dev_name(&fdev->adev.dev));
	strscpy(buf, dev_name(&fdev->adev.dev), size);
}
EXPORT_SYMBOL_NS_GPL(obmf_fdev_label, "OBMF");

/* The body of obmf_fdev_report(); @rs is its call site's state */
void __obmf_fdev_report(struct obmf_fdev *fdev, enum obmf_event ev, long a,
			long b, struct ratelimit_state *rs, const char *func)
{
	struct obmf_channel *ch = fdev->ch;

	if (WARN_ON_ONCE(ev < OBMF_EV_FDEV_FIRST || ev >= OBMF_EV_NR))
		return;
	atomic_long_inc(&ch->core->events[ev]);
	obmf_report_log(&fdev->adev.dev, ev, ch->info.number, a, b, rs, func);
}
EXPORT_SYMBOL_NS_GPL(__obmf_fdev_report, "OBMF");

/**
 * obmf_fdev_count - count an event that has no log line
 * @fdev: the function device
 * @ev: the event, from OBMF_EV_FDEV_FIRST on
 *
 * Any context.
 */
void obmf_fdev_count(struct obmf_fdev *fdev, enum obmf_event ev)
{
	if (WARN_ON_ONCE(ev < OBMF_EV_FDEV_FIRST || ev >= OBMF_EV_NR))
		return;
	atomic_long_inc(&fdev->ch->core->events[ev]);
}
EXPORT_SYMBOL_NS_GPL(obmf_fdev_count, "OBMF");

/**
 * obmf_fdev_protocol_error - count a malformed message a driver found
 * @fdev: the function device
 */
void obmf_fdev_protocol_error(struct obmf_fdev *fdev)
{
	struct obmf_channel *ch = fdev->ch;

	obmf_ch_count(ch, OBMF_CH_PROTOCOL_ERRORS);
	obmf_report(ch->core, &fdev->adev.dev, OBMF_EV_BAD_RESPONSE,
		    ch->info.number, -1, 0);
}
EXPORT_SYMBOL_NS_GPL(obmf_fdev_protocol_error, "OBMF");

/**
 * obmf_fdev_bad_request - count a malformed device request a driver found
 * @fdev: the function device
 * @len: its payload length, the command byte included
 *
 * Counted and logged as the device requests the core cannot decode.
 */
void obmf_fdev_bad_request(struct obmf_fdev *fdev, size_t len)
{
	struct obmf_channel *ch = fdev->ch;

	obmf_count(ch->core, OBMF_IF_RX_MALFORMED);
	obmf_report(ch->core, &fdev->adev.dev, OBMF_EV_BAD_DREQ,
		    ch->info.number, len, 0);
}
EXPORT_SYMBOL_NS_GPL(obmf_fdev_bad_request, "OBMF");

static struct dentry *obmf_debugfs_root;

static const char *const obmf_if_names[OBMF_IF_NR] = {
	[OBMF_IF_RX_MESSAGES] = "rx_messages",
	[OBMF_IF_TX_MESSAGES] = "tx_messages",
	[OBMF_IF_RX_MALFORMED] = "rx_malformed",
	[OBMF_IF_RX_NO_CHANNEL] = "rx_no_channel",
	[OBMF_IF_RX_EARLY] = "rx_early",
	[OBMF_IF_RX_URB_ERRORS] = "rx_urb_errors",
	[OBMF_IF_TX_URB_ERRORS] = "tx_urb_errors",
	[OBMF_IF_STALLS] = "stalls",
	[OBMF_IF_FATAL_ERRORS] = "fatal_errors",
};

static const char *const obmf_ch_names[OBMF_CH_NR] = {
	[OBMF_CH_TX_REQUESTS] = "tx_requests",
	[OBMF_CH_RX_RESPONSES] = "rx_responses",
	[OBMF_CH_RX_LATE] = "rx_late",
	[OBMF_CH_TIMEOUTS] = "timeouts",
	[OBMF_CH_STATUS_ERRORS] = "status_errors",
	[OBMF_CH_PROTOCOL_ERRORS] = "protocol_errors",
	[OBMF_CH_TX_ERRORS] = "tx_errors",
	[OBMF_CH_RX_DEVICE_REQUESTS] = "rx_device_requests",
	[OBMF_CH_TX_ANSWERS] = "tx_answers",
	[OBMF_CH_DEFAULT_ANSWERS] = "default_answers",
	[OBMF_CH_RX_DROPPED] = "rx_dropped",
	[OBMF_CH_RX_REPLACED] = "rx_replaced",
	[OBMF_CH_DREQ_MAX_DEPTH] = "dreq_max_depth",
	[OBMF_CH_DISCARDED] = "reset_discarded",
	[OBMF_CH_HELD_REFUSED] = "held_refused",
	[OBMF_CH_RESETS] = "channel_resets",
	[OBMF_CH_RESET_DROPPED] = "reset_dropped",
	[OBMF_CH_SWITCH_DEFERRED] = "switch_deferred",
	[OBMF_CH_DEVICE_SWITCHED] = "device_switched",
	[OBMF_CH_OWN_RESET_PENDING] = "own_reset_pending",
	[OBMF_CH_OWN_APPLY_PENDING] = "own_apply_pending",
};

static const char *const obmf_ev_names[OBMF_EV_NR] = {
	[OBMF_EV_FATAL] = "transport_failed",
	[OBMF_EV_IN_STALL] = "in_stalled",
	[OBMF_EV_OUT_STALL] = "out_stalled",
	[OBMF_EV_IN_CLEAR_HALT] = "in_clear_halt_failed",
	[OBMF_EV_OUT_CLEAR_HALT] = "out_clear_halt_failed",
	[OBMF_EV_IN_OVERFLOW] = "in_overflow",
	[OBMF_EV_NO_RESPONSE] = "no_response",
	[OBMF_EV_DEVICE_ERROR] = "device_error",
	[OBMF_EV_BAD_RESPONSE] = "bad_response",
	[OBMF_EV_RX_SHORT] = "rx_short",
	[OBMF_EV_RX_OVERSIZE] = "rx_size_over_transfer",
	[OBMF_EV_RX_TRAILING] = "rx_trailing_bytes",
	[OBMF_EV_RX_NO_CHANNEL] = "rx_unknown_channel",
	[OBMF_EV_BAD_DREQ] = "bad_device_request",
	[OBMF_EV_ANSWER_NOT_SENT] = "answer_not_sent",
	[OBMF_EV_CH_HEALTH] = "channel_health",
	[OBMF_EV_QUEUE_FULL] = "device_request_queue_full",
	[OBMF_EV_DREQ_TOO_LARGE] = "device_request_too_large",
	[OBMF_EV_CH_HELD] = "channel_held",
	[OBMF_EV_CH_RESET] = "channel_reset",
	[OBMF_EV_CH_RESET_FAILED] = "channel_reset_failed",
	[OBMF_EV_MMIO_NO_HEAD] = "mmio_no_head",
	[OBMF_EV_EARLY_UNANSWERED] = "early_unanswered",
	[OBMF_EV_NOTIFY_RESPONSE] = "int_in_response",
	[OBMF_EV_NOTIFY_UNEXPECTED] = "int_in_unexpected",
	[OBMF_EV_TX_DROPPED] = "tx_dropped",
	[OBMF_EV_GPIO_SET] = "gpio_set_failed",
	[OBMF_EV_GPIO_IRQ] = "gpio_irq_config_failed",
	[OBMF_EV_GPIO_IRQ_UNUSED] = "gpio_irq_unused",
	[OBMF_EV_MEMDEV_REFUSED] = "memdev_refused",
	[OBMF_EV_MEMDEV_NOT_READY] = "memdev_not_ready",
	[OBMF_EV_SWITCH_FAILED] = "switch_failed",
	[OBMF_EV_MEMDEV_NO_IMAGE] = "memdev_no_image",
	[OBMF_EV_I2C_SCL_HELD] = "i2c_scl_held",
	[OBMF_EV_I2C_DEVICE_RECOVERS] = "i2c_device_recovers",
	[OBMF_EV_I2C_RECOVERED] = "i2c_recovered",
	[OBMF_EV_I2C_RECOVERY_FAILED] = "i2c_recovery_failed",
	[OBMF_EV_I2C_RECOVERY_NO_RESULT] = "i2c_recovery_no_result",
	[OBMF_EV_MMIO_DISC_NOT_READY] = "mmio_disc_not_ready",
	[OBMF_EV_MMIO_DISC_SIZE_ERROR] = "mmio_disc_size_error",
	[OBMF_EV_MMIO_PARTIAL] = "mmio_partial",
	[OBMF_EV_MMIO_DEVICE_WRITE] = "mmio_device_write",
	[OBMF_EV_MMIO_DEVICE_REFUSED] = "mmio_device_refused",
};

static int obmf_counter_get(void *data, u64 *val)
{
	*val = atomic_long_read(data);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(obmf_counter_fops, obmf_counter_get, NULL, "%llu\n");

static void obmf_debugfs_ch(struct obmf_core *core, struct obmf_channel *ch)
{
	char name[8];
	int i;

	if (!core->dbg)
		return;
	snprintf(name, sizeof(name), "ch%u", ch->info.number);
	ch->dbg = debugfs_create_dir(name, core->dbg);
	for (i = 0; i < OBMF_CH_NR; i++)
		debugfs_create_file_unsafe(obmf_ch_names[i], 0444, ch->dbg,
					   &ch->cnt[i], &obmf_counter_fops);
}

void obmf_debugfs_add(struct obmf_core *core)
{
	struct dentry *dir;
	int i;

	if (!obmf_debugfs_root)
		return;
	core->dbg = debugfs_create_dir(dev_name(core->dev), obmf_debugfs_root);
	for (i = 0; i < OBMF_IF_NR; i++)
		debugfs_create_file_unsafe(obmf_if_names[i], 0444, core->dbg,
					   &core->cnt[i], &obmf_counter_fops);
	dir = debugfs_create_dir("events", core->dbg);
	for (i = 0; i < OBMF_EV_NR; i++)
		debugfs_create_file_unsafe(obmf_ev_names[i], 0444, dir,
					   &core->events[i],
					   &obmf_counter_fops);
	obmf_debugfs_ch(core, core->ch0);
}

void obmf_debugfs_del(struct obmf_core *core)
{
	debugfs_remove(core->dbg);
	core->dbg = NULL;
}

void obmf_debugfs_init(struct dentry *parent)
{
	obmf_debugfs_root = debugfs_create_dir("obmf", parent);
}

void obmf_debugfs_exit(void)
{
	debugfs_remove(obmf_debugfs_root);
	obmf_debugfs_root = NULL;
}
