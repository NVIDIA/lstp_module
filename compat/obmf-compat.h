/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Out-of-tree build only: what the code needs from kernels older than
 * the one it is written for (v7.3). Not part of the upstream code; Kbuild
 * includes it ahead of every source file. Each fallback is the v7.3
 * definition, used only where the target kernel lacks it. It also sets
 * the two register layout options from Kbuild's OBMF_LAYOUT_1_0_0.
 */

#ifndef __OBMF_COMPAT_H
#define __OBMF_COMPAT_H

/*
 * The register layout of the host (CONFIG_USB_OBMF_LAYOUT_1_0_0) and of
 * the gadget function (CONFIG_USB_F_OBMF_LAYOUT_1_0_0) is the one Kbuild
 * passes as OBMF_KBUILD_LAYOUT_1_0_0, 1 or 0, from OBMF_LAYOUT_1_0_0. A
 * kernel with these drivers in its tree may set either option in its
 * autoconf.h, which kbuild includes before this file
 * (include/linux/kconfig.h:5, Makefile:592 @ v7.3-rc6), and a -U on the
 * command line cannot undo it: GCC handles -D and -U before any -include.
 * So both options are undefined here and defined again from Kbuild's
 * value, before any source tests them: an out-of-tree build has the
 * layout its make command names, whatever the kernel's configuration
 * says. Without OBMF_KBUILD_LAYOUT_1_0_0, in a kernel tree that
 * includes this file, the options stay the kernel's.
 */
#ifdef OBMF_KBUILD_LAYOUT_1_0_0
#undef CONFIG_USB_OBMF_LAYOUT_1_0_0
#undef CONFIG_USB_F_OBMF_LAYOUT_1_0_0
#if OBMF_KBUILD_LAYOUT_1_0_0
#define CONFIG_USB_OBMF_LAYOUT_1_0_0 1
#define CONFIG_USB_F_OBMF_LAYOUT_1_0_0 1
#endif
#endif

#include <linux/cleanup.h>
#include <linux/export.h>
#include <linux/gfp.h>
#include <linux/module.h>
#include <linux/overflow.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

/*
 * Symbol namespaces are string literals from 6.13 on. 6.12 applies
 * __stringify() to the namespace (include/linux/export.h:77 and
 * include/linux/module.h:301 @ rpi-6.12.y), which would quote the
 * literal a second time. These are the v7.3 definitions
 * (include/linux/export.h:92 and include/linux/module.h:302 @ v7.3-rc6),
 * so they change nothing on newer kernels.
 */
#undef EXPORT_SYMBOL_NS_GPL
#define EXPORT_SYMBOL_NS_GPL(sym, ns) __EXPORT_SYMBOL(sym, "GPL", ns)

#undef MODULE_IMPORT_NS
#define MODULE_IMPORT_NS(ns) MODULE_INFO(import_ns, ns)

/* include/linux/gfp.h:17-18 @ v7.3-rc6; not in v6.12 */
#ifndef default_gfp
#define __default_gfp(a, b, ...) b
#define default_gfp(...) __default_gfp(, ##__VA_ARGS__, GFP_KERNEL)
#endif

/*
 * The allocator family is in v7.3 (include/linux/slab.h:1124-1160 @
 * v7.3-rc6) and in later 6.12 stable releases (:938-974 @ rpi-6.12.y),
 * not in v6.12. Neither 6.12 form nor these fallbacks set a
 * __counted_by() counter; the code assigns it. Some 6.18 stable releases
 * define kzalloc_obj() and kzalloc_objs() with the flags required
 * (include/linux/slab.h:1009-1012 @ v6.18.34), so every call of the two
 * passes them.
 */
#ifndef kzalloc_obj
#define kzalloc_obj(P, ...) kzalloc(sizeof(P), default_gfp(__VA_ARGS__))
#endif

#ifndef kmalloc_obj
#define kmalloc_obj(P, ...) kmalloc(sizeof(P), default_gfp(__VA_ARGS__))
#endif

#ifndef kzalloc_objs
#define kzalloc_objs(P, COUNT, ...) \
	kzalloc(size_mul(sizeof(P), COUNT), default_gfp(__VA_ARGS__))
#endif

#ifndef kmalloc_flex
#define kmalloc_flex(P, FAM, COUNT, ...) \
	kmalloc(struct_size_t(typeof(P), FAM, COUNT), default_gfp(__VA_ARGS__))
#endif

#ifndef kzalloc_flex
#define kzalloc_flex(P, FAM, COUNT, ...) \
	kzalloc(struct_size_t(typeof(P), FAM, COUNT), default_gfp(__VA_ARGS__))
#endif

/* include/linux/cleanup.h:250 @ v7.3-rc6 (:237 @ rpi-6.12.y; not in v6.12) */
#ifndef retain_and_null_ptr
#define retain_and_null_ptr(p) ((void)__get_and_null(p, NULL))
#endif

/* include/linux/property.h:179 @ v7.3-rc6; not in rpi-6.12.y */
#ifndef fwnode_for_each_child_node_scoped
#define fwnode_for_each_child_node_scoped(fwnode, child)          \
	for (struct fwnode_handle *child __free(fwnode_handle) =  \
		     fwnode_get_next_child_node(fwnode, NULL);    \
	     child; child = fwnode_get_next_child_node(fwnode, child))
#endif

/*
 * system_dfl_wq is the unbound system workqueue in v7.3
 * (include/linux/workqueue.h:448-470 @ v7.3-rc6) and in later 6.12
 * stable releases (:442-464 @ rpi-6.12.y), not in v6.12. Kbuild passes
 * OBMF_COMPAT_NO_DFL_WQ when the target's workqueue.h lacks it.
 */
#ifdef OBMF_COMPAT_NO_DFL_WQ
#define system_dfl_wq system_unbound_wq
#endif

/*
 * TTY_DRIVER_RESET_SAVED_TERMIOS is an enum member
 * (include/linux/tty_driver.h:92 @ v7.3-rc6), absent from rpi-6.12.y;
 * Kbuild passes OBMF_COMPAT_NO_RESET_SAVED_TERMIOS there. Without it a
 * reused minor keeps the user's saved termios; the line settings are
 * set again at install.
 */
#ifdef OBMF_COMPAT_NO_RESET_SAVED_TERMIOS
#define TTY_DRIVER_RESET_SAVED_TERMIOS 0
#endif

/*
 * tty_port_tty_vhangup() is in v7.3 (drivers/tty/tty_port.c:433-446 @
 * v7.3-rc6) and an inline in later 6.12 stable releases
 * (include/linux/tty_port.h:267-274 @ rpi-6.12.y), not in v6.12. Kbuild
 * passes OBMF_COMPAT_NO_TTY_VHANGUP when the target's tty_port.h lacks it.
 */
#ifdef OBMF_COMPAT_NO_TTY_VHANGUP
#include <linux/tty.h>
#include <linux/tty_port.h>

static inline void tty_port_tty_vhangup(struct tty_port *port)
{
	struct tty_struct *tty;

	mutex_lock(&port->mutex);
	tty = tty_port_tty_get(port);
	mutex_unlock(&port->mutex);

	if (tty) {
		tty_vhangup(tty);
		tty_kref_put(tty);
	}
}
#endif

/*
 * usb_endpoint_max_periodic_payload() is in v6.18 and later
 * (drivers/usb/core/usb.c:1118-1146 @ v7.3), not in v6.12 to v6.17.
 * Kbuild passes OBMF_COMPAT_NO_MAX_PERIODIC_PAYLOAD when the target's
 * usb.h lacks it. The v7.3 definition, but for the eUSB2 isochronous
 * double bandwidth, which an interrupt endpoint never has.
 */
#ifdef OBMF_COMPAT_NO_MAX_PERIODIC_PAYLOAD
#include <linux/usb.h>

static inline u32
usb_endpoint_max_periodic_payload(struct usb_device *udev,
				  const struct usb_host_endpoint *ep)
{
	if (!usb_endpoint_xfer_isoc(&ep->desc) &&
	    !usb_endpoint_xfer_int(&ep->desc))
		return 0;

	switch (udev->speed) {
	case USB_SPEED_SUPER_PLUS:
		if (USB_SS_SSP_ISOC_COMP(ep->ss_ep_comp.bmAttributes))
			return le32_to_cpu(ep->ssp_isoc_ep_comp.dwBytesPerInterval);
		fallthrough;
	case USB_SPEED_SUPER:
		return le16_to_cpu(ep->ss_ep_comp.wBytesPerInterval);
	default:
		return usb_endpoint_maxp(&ep->desc) *
		       usb_endpoint_maxp_mult(&ep->desc);
	}
}
#endif

/*
 * The symbols below select a branch of an #ifdef in a driver, where an
 * older kernel differs in a way a header cannot hide. The upstream export
 * resolves each to its v7.3 branch, the symbol undefined.
 *
 * OBMF_COMPAT_GPIO_SET_VOID: gpio_chip's set() and set_multiple() return
 * int (include/linux/gpio/driver.h:429-433 @ v7.3-rc6, from v6.17) and
 * void before (:439-443 @ v6.12, :448-451 @ v6.16). Kbuild passes
 * OBMF_KBUILD_GPIO_SET_VOID when the target's driver.h has the void form.
 */
#ifdef OBMF_KBUILD_GPIO_SET_VOID
#define OBMF_COMPAT_GPIO_SET_VOID
#endif

/*
 * OBMF_COMPAT_GPIO_VALID_MASK_NEEDS_REQUEST: before v6.15 gpiolib checks a
 * line against the valid mask at request only for a chip with a request()
 * callback (drivers/gpio/gpiolib.c:2291-2296 @ v6.12, the same in
 * rpi-6.12.y); from v6.15 for every chip (:2385 @ v6.15, :2608 @ v7.3-rc6).
 * No header shows it: Kbuild passes OBMF_KBUILD_GPIO_REQUEST_VALID below
 * kernel 6.15.
 */
#ifdef OBMF_KBUILD_GPIO_REQUEST_VALID
#define OBMF_COMPAT_GPIO_VALID_MASK_NEEDS_REQUEST
#endif

/*
 * OBMF_COMPAT_SPI_DRIVER_OVERRIDE: struct spi_device has its own
 * driver_override, set with driver_set_override()
 * (include/linux/spi/spi.h:218 @ v6.12); the driver core keeps it and
 * device_set_driver_override() sets it in later kernels
 * (include/linux/device.h:878 @ v7.3-rc6). Kbuild passes
 * OBMF_KBUILD_SPI_DRIVER_OVERRIDE when the target's device.h lacks it.
 */
#ifdef OBMF_KBUILD_SPI_DRIVER_OVERRIDE
#define OBMF_COMPAT_SPI_DRIVER_OVERRIDE
#endif

/*
 * OBMF_COMPAT_CONFIGFS_OPS_NONCONST: a config_item_type points to its
 * item and group operations const (include/linux/configfs.h:67-68 @
 * v7.3, from v6.19) and non-const before (:67-68 @ v6.18.34, @ v6.12).
 * Kbuild passes
 * OBMF_KBUILD_CONFIGFS_OPS_NONCONST when the target's configfs.h has
 * the non-const form.
 */
#ifdef OBMF_KBUILD_CONFIGFS_OPS_NONCONST
#define OBMF_COMPAT_CONFIGFS_OPS_NONCONST
#endif

#endif /* __OBMF_COMPAT_H */
