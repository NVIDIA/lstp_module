# SPDX-License-Identifier: GPL-2.0-only
#
# Build the OBMF-ICP modules against the running kernel's headers, or
# against KDIR. A Yocto module recipe passes the kernel tree as
# KERNEL_SRC; it is used when KDIR is not given.
#
#   make [KDIR=<kernel build tree>] [OBMF_PROFILE=<role>] [OBMF_<module>=y|n]
#        [OBMF_LAYOUT_1_0_0=y|n]
#   make modules_install [INSTALL_MOD_PATH=<root>]
#
# By default every module the kernel can take is built; Kbuild lists the
# variables that choose the modules and the profiles that set them for a
# role (gadget, memdev-host), and OBMF_LAYOUT_1_0_0 the register and GPIO
# entry layout: y (the default) for OBMF-ICP 1.0.0 before Errata 1, n for
# Errata 1 (3 Dec 2026).
# modules_install installs the modules the last build in this directory
# made (its modules.order).
#
# modules_install is kbuild's: the modules go to
# <root>/lib/modules/<kernel release>/updates/ (INSTALL_MOD_DIR).

KERNEL_SRC ?= /lib/modules/$(shell uname -r)/build
KDIR ?= $(KERNEL_SRC)

# "make modules modules_install" installs what it has just built
.NOTPARALLEL:

all modules:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

modules_install:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules_install

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

.PHONY: all modules modules_install clean
