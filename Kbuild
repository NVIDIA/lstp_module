# SPDX-License-Identifier: GPL-2.0-only
#
# Out-of-tree build of the OBMF-ICP drivers. The sources keep their
# kernel tree places; compat/obmf-compat.h covers older kernels.

ccflags-y += -I$(src)/include -include $(src)/compat/obmf-compat.h

# OBMF_DEBUG=y: the dev_dbg() messages on a kernel without dynamic debug
ccflags-$(OBMF_DEBUG) += -DDEBUG

# A variable, so the compat header cannot test for it with #ifdef
ifeq ($(shell grep -qw system_dfl_wq $(srctree)/include/linux/workqueue.h && echo y),)
ccflags-y += -DOBMF_COMPAT_NO_DFL_WQ
endif
ifeq ($(shell grep -qw TTY_DRIVER_RESET_SAVED_TERMIOS $(srctree)/include/linux/tty_driver.h && echo y),)
ccflags-y += -DOBMF_COMPAT_NO_RESET_SAVED_TERMIOS
endif
ifeq ($(shell grep -qw tty_port_tty_vhangup $(srctree)/include/linux/tty_port.h && echo y),)
ccflags-y += -DOBMF_COMPAT_NO_TTY_VHANGUP
endif
ifeq ($(shell grep -qw usb_endpoint_max_periodic_payload $(srctree)/include/linux/usb.h && echo y),)
ccflags-y += -DOBMF_COMPAT_NO_MAX_PERIODIC_PAYLOAD
endif
# A callback's type: for the compat header, which defines the symbol the
# GPIO driver tests
ifneq ($(shell grep -qE 'void\s+.[*]set[^_a-z]' $(srctree)/include/linux/gpio/driver.h && echo y),)
ccflags-y += -DOBMF_KBUILD_GPIO_SET_VOID
endif
# Below 6.15 gpiolib checks the valid mask through a request() callback
# only; a version, as no header shows it
obmf_gpio_old := $(shell [ $(VERSION) -lt 6 ] || { [ $(VERSION) -eq 6 ] && [ $(PATCHLEVEL) -lt 15 ]; } && echo y)
ifeq ($(obmf_gpio_old),y)
ccflags-y += -DOBMF_KBUILD_GPIO_REQUEST_VALID
endif

# Where __acquires() is still a sparse context, sparse cannot follow
# guard(spinlock*); newer kernels leave lock contexts to clang.
ifneq ($(shell grep -qs 'context(x,0,1)' $(srctree)/include/linux/compiler_types.h $(srctree)/include/linux/compiler-context-analysis.h && echo y),)
CHECKFLAGS += -Wno-context
endif

# OBMF_LAYOUT_1_0_0=y (the default): the register and GPIO entry layout
# of OBMF-ICP 1.0.0 before Errata 1, for the host (USB_OBMF_LAYOUT_1_0_0)
# and the gadget function (USB_F_OBMF_LAYOUT_1_0_0); n: the layout of
# Errata 1 (3 Dec 2026).
# The host and the device must be built for the same one. The variable
# alone decides, also against a kernel whose own configuration sets
# either option: compat/obmf-compat.h sets both from
# OBMF_KBUILD_LAYOUT_1_0_0.
OBMF_LAYOUT_1_0_0 ?= y
ifeq ($(OBMF_LAYOUT_1_0_0),y)
ccflags-y += -DOBMF_KBUILD_LAYOUT_1_0_0=1
$(info obmf: layout 1.0.0)
else ifeq ($(OBMF_LAYOUT_1_0_0),n)
ccflags-y += -DOBMF_KBUILD_LAYOUT_1_0_0=0
$(info obmf: layout errata1)
else
$(error OBMF_LAYOUT_1_0_0=$(OBMF_LAYOUT_1_0_0): use y or n)
endif

# OBMF_CHECK_NAMES=y: stop unless only the core translates: a function
# driver, the public header and the native tests never name the dialect,
# and only the LSTP files and the USB ID table name LSTP. OBMF_TOOLS is
# the directory of check-names.sh, by default ../tools
ifeq ($(OBMF_CHECK_NAMES),y)
OBMF_TOOLS ?= $(src)/../tools
obmf-names := $(shell sh $(OBMF_TOOLS)/check-names.sh $(src) 2>&1 || echo failed)
ifneq ($(obmf-names),)
$(error $(obmf-names))
endif
endif

# Which modules to build: one variable each, with the kernel tree's
# option it stands for.
#
#   OBMF_CORE         obmf.ko              USB_OBMF
#   OBMF_I2C          i2c-obmf.ko          I2C_OBMF
#   OBMF_TTY          obmf_tty.ko          OBMF_TTY
#   OBMF_GPIO         gpio-obmf.ko         GPIO_OBMF
#   OBMF_SPI          spi-obmf.ko          SPI_OBMF
#   OBMF_MEMDEV_HOST  obmf_memdev_host.ko  USB_OBMF_MEMDEV_HOST
#   OBMF_MMIO         obmf_mmio.ko         USB_OBMF_MMIO
#   OBMF_GADGET       usb_f_obmf.ko        USB_CONFIGFS_F_OBMF
#   OBMF_GADGET_MTD   mtd_obmf.ko          MTD_OBMF
#
# y builds the module and stops if it cannot be built, n leaves it out;
# unset, the module is built when the kernel has what it needs. The
# function drivers and the memory device host need the core, the
# gadget's MTD driver the gadget function.
# OBMF_PROFILE sets them all for one role; a variable given on the make
# command line or in the environment wins over the profile:
#
#   gadget       usb_f_obmf.ko and mtd_obmf.ko only: the device side
#   memdev-host  obmf.ko and obmf_memdev_host.ko only: the host side of
#                a memory device
ifeq ($(OBMF_PROFILE),gadget)
OBMF_CORE ?= n
OBMF_I2C ?= n
OBMF_TTY ?= n
OBMF_GPIO ?= n
OBMF_SPI ?= n
OBMF_MEMDEV_HOST ?= n
OBMF_MMIO ?= n
OBMF_GADGET ?= y
OBMF_GADGET_MTD ?= y
else ifeq ($(OBMF_PROFILE),memdev-host)
OBMF_CORE ?= y
OBMF_I2C ?= n
OBMF_TTY ?= n
OBMF_GPIO ?= n
OBMF_SPI ?= n
OBMF_MEMDEV_HOST ?= y
OBMF_MMIO ?= n
OBMF_GADGET ?= n
OBMF_GADGET_MTD ?= n
else ifneq ($(OBMF_PROFILE),)
$(error OBMF_PROFILE=$(OBMF_PROFILE): use gadget or memdev-host)
endif

# $(call obmf-sel,VAR,CAN,NEEDS): m when VAR is y, or unset and CAN is
# not empty; empty when VAR is n. VAR=y when CAN is empty stops with
# "VAR=y needs NEEDS", on a build only: "make clean" reads this file
# without the kernel configuration.
obmf-sel = $(strip \
	$(if $(filter-out y n,$($(1))),$(error $(1)=$($(1)): use y or n)) \
	$(if $(filter n,$($(1))),, \
	$(if $(strip $(2)),m, \
	$(if $(and $(filter y,$($(1))),$(CONFIG_MODULES)), \
	$(error $(1)=y needs $(strip $(3)))))))

obmf-core := $(call obmf-sel,OBMF_CORE,y)

# The core puts its function devices on the auxiliary bus, which a
# kernel has only when an enabled driver selects it: AUXILIARY_BUS has
# no prompt. Stop here, not at modpost. "make clean" reads this file
# without the kernel configuration, so only a build checks. The gadget
# function checks the bus where it is chosen, below.
ifeq ($(obmf-core),m)
ifdef CONFIG_MODULES
ifeq ($(CONFIG_AUXILIARY_BUS),)
$(error the kernel has no CONFIG_AUXILIARY_BUS: enable a driver that selects it)
endif
endif
endif

obj-$(obmf-core) += obmf.o
obmf-y := drivers/usb/misc/obmf/obmf-usb.o \
	  drivers/usb/misc/obmf/obmf-core.o \
	  drivers/usb/misc/obmf/obmf-ctrl.o \
	  drivers/usb/misc/obmf/obmf-bus.o

# OBMF_DIALECTS=y: devices that speak another wire protocol, translated
# to OBMF-ICP. OBMF_LSTP=y: also bind LSTP devices; implies OBMF_DIALECTS,
# as the Kconfig dependency does; both need the core
ifeq ($(OBMF_LSTP),y)
override OBMF_DIALECTS := y
ccflags-y += -DCONFIG_OBMF_LSTP=1
obmf-y += drivers/usb/misc/obmf/obmf-lstp.o
endif
ifeq ($(OBMF_DIALECTS),y)
ifneq ($(obmf-core),m)
$(error OBMF_DIALECTS=y and OBMF_LSTP=y need OBMF_CORE)
endif
ccflags-y += -DCONFIG_OBMF_DIALECTS=1
obmf-y += drivers/usb/misc/obmf/obmf-dialect.o
endif

# An LSTP device's vendor MMIO channels (LSTP 1.0, 4.7) are served as
# MMIO channels, by the MMIO window driver (/dev/obmf-mmio<id>), in place
# of the lstp driver's /dev/lstp_mmio_<n>. Built only here, out of tree;
# OBMF_LSTP_VENDOR_MMIO=n leaves them unserved, as a kernel tree does.
ifeq ($(OBMF_LSTP),y)
ifneq ($(OBMF_LSTP_VENDOR_MMIO),n)
ccflags-y += -DCONFIG_OBMF_LSTP_VENDOR_MMIO=1
endif
endif

# OBMF_KUNIT_TEST=y: the KUnit cases in obmf.ko, on a kernel with KUnit
ifeq ($(OBMF_KUNIT_TEST),y)
ifneq ($(obmf-core),m)
$(error OBMF_KUNIT_TEST=y needs OBMF_CORE)
endif
ifeq ($(CONFIG_KUNIT),)
$(error OBMF_KUNIT_TEST=y needs a kernel with CONFIG_KUNIT)
endif
ifeq ($(CONFIG_DTC),)
$(error OBMF_KUNIT_TEST=y needs a kernel with CONFIG_DTC, for the cases' overlay)
endif
ccflags-y += -DCONFIG_OBMF_KUNIT_TEST=1
obmf-y += drivers/usb/misc/obmf/obmf-test.o \
	  drivers/usb/misc/obmf/obmf-test-nodes.dtbo.o
endif

# OBMF_KUNIT_TEST=y with OBMF_LSTP=y: the LSTP cases too
ifeq ($(OBMF_KUNIT_TEST)$(OBMF_LSTP),yy)
ccflags-y += -DCONFIG_OBMF_LSTP_KUNIT_TEST=1
endif

obmf-i2c := $(call obmf-sel,OBMF_I2C,$(obmf-core),OBMF_CORE)
obj-$(obmf-i2c) += i2c-obmf.o
i2c-obmf-y := drivers/i2c/busses/i2c-obmf.o

# The SPI controller driver needs a kernel with SPI controllers, as a
# kernel tree's Kconfig entry would
obmf-spi := $(call obmf-sel,OBMF_SPI,$(and $(obmf-core),$(CONFIG_SPI_MASTER)), \
	OBMF_CORE and a kernel with CONFIG_SPI_MASTER)
obj-$(obmf-spi) += spi-obmf.o
spi-obmf-y := drivers/spi/spi-obmf.o

# The spi-obmf parameter auto_bind_spidev (off by default) is for
# development and debugging only, not for production: it binds spidev to
# each chip select of a channel whose firmware description has no SPI
# clients. A board describes its SPI clients in its device tree or ACPI
# tables, the supported way. Built only here, out of tree;
# OBMF_SPI_SPIDEV=n leaves it out.
ifneq ($(OBMF_SPI_SPIDEV),n)
ccflags-y += -DCONFIG_SPI_OBMF_SPIDEV=1
endif
# Before the driver core kept the override, struct spi_device had its own
ifeq ($(shell grep -qw device_set_driver_override $(srctree)/include/linux/device.h && echo y),)
ccflags-y += -DOBMF_KBUILD_SPI_DRIVER_OVERRIDE
endif

obmf-tty := $(call obmf-sel,OBMF_TTY,$(obmf-core),OBMF_CORE)
obj-$(obmf-tty) += obmf_tty.o
obmf_tty-y := drivers/tty/obmf_tty.o

# The memory device host's image is an MTD device, as its Kconfig entry
# depends on MTD
obmf-memdev-host := $(call obmf-sel,OBMF_MEMDEV_HOST,$(and $(obmf-core),$(CONFIG_MTD)), \
	OBMF_CORE and a kernel with CONFIG_MTD)
obj-$(obmf-memdev-host) += obmf_memdev_host.o
obmf_memdev_host-y := drivers/usb/misc/obmf/obmf-memdev-host.o

obmf-mmio := $(call obmf-sel,OBMF_MMIO,$(obmf-core),OBMF_CORE)
obj-$(obmf-mmio) += obmf_mmio.o
obmf_mmio-y := drivers/usb/misc/obmf/obmf-mmio.o

# The gadget function needs a kernel with configfs gadgets, as its
# Kconfig entry (drivers/usb/gadget/Kconfig.obmf) depends on them, and
# the auxiliary bus, which the entry selects: the function puts its
# memory device on it
obmf-gadget := $(call obmf-sel,OBMF_GADGET,$(and $(CONFIG_USB_CONFIGFS),$(CONFIG_AUXILIARY_BUS)), \
	a kernel with CONFIG_USB_CONFIGFS and CONFIG_AUXILIARY_BUS)
ifeq ($(obmf-gadget),m)
# Before 6.19 a config_item_type took its item operations non-const
ifeq ($(shell grep -qE 'const struct configfs_item_operations' $(srctree)/include/linux/configfs.h && echo y),)
ccflags-y += -DOBMF_KBUILD_CONFIGFS_OPS_NONCONST
endif
obj-m += usb_f_obmf.o
usb_f_obmf-y := drivers/usb/gadget/function/f_obmf.o
# The gadget's configfs.h, as drivers/usb/gadget/function/Makefile has it;
# a per-file flag takes the object's path below this directory
# (target-stem, scripts/Makefile.lib)
CFLAGS_drivers/usb/gadget/function/f_obmf.o += -I$(srctree)/drivers/usb/gadget
endif

# The gadget's MTD driver needs the gadget function, whose read it calls,
# and a kernel with MTD, as its Kconfig entry
# (drivers/mtd/devices/Kconfig.obmf) depends on them
obmf-gadget-mtd := $(call obmf-sel,OBMF_GADGET_MTD,$(and $(obmf-gadget),$(CONFIG_MTD)), \
	OBMF_GADGET and a kernel with CONFIG_MTD)
obj-$(obmf-gadget-mtd) += mtd_obmf.o
mtd_obmf-y := drivers/mtd/devices/mtd_obmf.o

# The GPIO driver's interrupts need the gpiolib irqchip, which a kernel
# tree's Kconfig entry would select
obmf-gpio := $(call obmf-sel,OBMF_GPIO,$(and $(obmf-core),$(CONFIG_GPIOLIB_IRQCHIP)), \
	OBMF_CORE and a kernel with CONFIG_GPIOLIB_IRQCHIP)
obj-$(obmf-gpio) += gpio-obmf.o
gpio-obmf-y := drivers/gpio/gpio-obmf.o
