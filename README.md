# OBMF-ICP over USB: Linux drivers (evaluation drop 7)

This is a Linux driver for USB devices that implement the OCP Open
Boot and Management Framework Interface Consolidation Protocol
(OBMF-ICP 1.0.0) over USB (OBMF-ICP over USB 1.0). It discovers the
channels of the device through channel 0 and gives each channel that
has a function driver its own device on the auxiliary bus. Function
drivers for I2C controller, serial, GPIO and SPI controller channels
are included, and a memory device host driver that serves an image
to a device through a memory device channel the device consumes.
For the other end of that channel, a USB device running Linux, the
tree also has a USB gadget function that presents such a memory device
channel to the host and shows what it reads as a read-only MTD device.
The driver supports the register layout of OBMF-ICP 1.0.0 and that of
OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026), one of them chosen when it is
built ("Build", below).

As an option, the same driver also serves devices that speak LSTP 1.0.
Their messages are translated to OBMF-ICP where they enter and leave
the driver, so the function drivers and user space see OBMF-ICP only.

## Status

This is the seventh evaluation drop of work in progress toward upstream
Linux: drop 6 with one fix of the gadget function (`CHANGELOG.md`).
It is not a release. Module names, device names, sysfs, configfs
and debugfs files, and the in-kernel interface for function drivers can
still change, before or during upstream review. We share it to get your
feedback on the design, the requirements on devices and firmware
descriptions, and the behaviour on your hardware.

## Modules

| module | source | what it does | binds |
|---|---|---|---|
| `obmf.ko` | `drivers/usb/misc/obmf/` | the USB transport, the message layer, channel 0 and discovery, and the function devices; optionally the dialect support, LSTP, and the KUnit cases | the OBMF-ICP USB interface (class 0xef, subclass 0x09, protocol 0x01); LSTP interfaces when built with LSTP |
| `i2c-obmf.ko` | `drivers/i2c/busses/i2c-obmf.c` | one I2C adapter per I2C controller channel | auxiliary devices `obmf.i2c` |
| `obmf_tty.ko` | `drivers/tty/obmf_tty.c` | one `/dev/ttyOBMF<n>` per serial channel | auxiliary devices `obmf.serial` |
| `gpio-obmf.ko` | `drivers/gpio/gpio-obmf.c` | one GPIO chip per GPIO channel, with edge interrupts on its inputs | auxiliary devices `obmf.gpio` |
| `spi-obmf.ko` | `drivers/spi/spi-obmf.c` | one SPI controller per SPI channel | auxiliary devices `obmf.spi` |
| `obmf_memdev_host.ko` | `drivers/usb/misc/obmf/obmf-memdev-host.c` | one RAM-backed MTD device per memory device channel the device consumes; the device reads the image user space writes there | auxiliary devices `obmf.memdev_host` |
| `usb_f_obmf.ko` | `drivers/usb/gadget/function/f_obmf.c` | on a USB device: the gadget function, one OBMF-ICP over USB interface whose channels are memory devices the device reads from the host; while the host has a channel enabled, one auxiliary device per channel | a configfs gadget's `obmf` function (`functions/obmf.<name>`) |
| `mtd_obmf.ko` | `drivers/mtd/devices/mtd_obmf.c` | one read-only MTD device per memory device of the gadget function, named after its channel | auxiliary devices `usb_f_obmf.memdev` |

The function drivers and the memory device host use symbols of
`obmf.ko`, so load `obmf.ko` first. Out of tree, `gpio-obmf.ko` is
built only against a kernel with `CONFIG_GPIOLIB_IRQCHIP`,
`spi-obmf.ko` only against one with `CONFIG_SPI_MASTER`, and
`obmf_memdev_host.ko` only against one with `CONFIG_MTD`, unless the
build asks for them ("Build").

The gadget function and its MTD driver run on the USB device, not on
the host: they need no `obmf.ko`. `mtd_obmf.ko` uses symbols of
`usb_f_obmf.ko`, so load `usb_f_obmf.ko` first (a configfs gadget
loads it when its `obmf` function directory is made). Out of tree,
`usb_f_obmf.ko` is built only against a kernel with
`CONFIG_USB_CONFIGFS` and `CONFIG_AUXILIARY_BUS`, and `mtd_obmf.ko`
only against one that also has `CONFIG_MTD`, unless the build asks for
them ("Build").

**Memory device: bench BMC only.** Leave `obmf_memdev_host.ko` and
`mtd_obmf.ko` out of the build ("Build") unless you evaluate the
memory device on a bench BMC, and a bench USB device, whose boot
command line, module options and aliases, initramfs, mounts and
crash-log or UBI configuration you control and have checked. Each
registers an MTD device as a channel comes up, named after the channel
(for a channel with no valid name, after its parent:
`obmf.memdev_host.<id>`, on the device `usb_f_obmf.memdev.<I>`) and
given the lowest MTD device number free, and the kernel can hand it to
a storage consumer as it registers, before udev or a flash tool sees
it, or when that consumer starts later: by name or number
(`mtdparts=`, `mtdoops.mtddev=`, `pstore_blk.blkdev=`, `ubi.mtd=`), by
block or character device number or path (with `pstore_blk` built in
and `pstore_blk.best_effort=Y`, `pstore_blk.blkdev=31:3` is
`/dev/mtdblock3`), through an option given under a module alias, or
by a mount or `block2mtd`. On the host ours is writable RAM, so an
oops log or pstore records written to it change the image the device
reads; on the device it is read only, so they are lost. The checks in
`TESTING.md`, "Memory device host", help on such a bench; they do not
cover every way a kernel selects a storage device, so passing them
does not clear a board. A build without the modules leaves the copies
an earlier build installed, and an old memory device driver still
loaded, or built into the running kernel, binds a new channel with no
load at all: upgrade a board that ran an earlier drop as "Build" says,
before either side is connected. A `blacklist` line in a `.conf` file
of `/etc/modprobe.d/` is an optional extra control, not a fallback: it
stops the load by the device's alias, not a load as another module's
dependency, from an initramfs built without it or by hand, nor a
driver built into the kernel (`=y`).

## The tree

The host sources sit where they would in a kernel tree:

- `drivers/usb/misc/obmf/`: the core and the memory device host, with
  their `Kconfig`, `Makefile` and `.kunitconfig`;
- `include/linux/usb/obmf.h`: the interface for function drivers, and
  the wire structures the host and the gadget function share;
- `drivers/i2c/busses/i2c-obmf.c`, `drivers/tty/obmf_tty.c`,
  `drivers/gpio/gpio-obmf.c` and `drivers/spi/spi-obmf.c`: the
  function drivers;
- `Documentation/ABI/testing/sysfs-bus-usb-devices-obmf`: the
  interface's `obmf/name` and `obmf/state`;
- `drivers/usb/gadget/function/f_obmf.c` and `u_obmf.h`: the gadget
  function, with `drivers/usb/gadget/Kconfig.obmf` and its KUnit
  suite under `drivers/usb/gadget/function/tests/`;
- `drivers/mtd/devices/mtd_obmf.c`: the gadget's MTD driver, with
  `drivers/mtd/devices/Kconfig.obmf` and its KUnit suite under
  `drivers/mtd/devices/tests/`;
- `Documentation/ABI/testing/configfs-usb-gadget-obmf`,
  `Documentation/ABI/testing/sysfs-bus-auxiliary-devices-usb_f_obmf`
  and `Documentation/usb/gadget-testing-obmf.rst`: the gadget
  function's configfs attributes, its auxiliary device's attributes,
  and how to set it up and test it: its testing section starts with
  the storage rule behind "Memory device: bench BMC only" (above), the
  upgrade before either side is connected and the checks before the
  memory device drivers load, and reads the MTD device through one
  open checked to be the device found.
- `compat/obmf-compat.h`: what an out-of-tree build needs from kernels
  older than the one the code is written for;
- `Kbuild` and `Makefile`: the out-of-tree build.

The tree holds no other build or check scripts.

## Build

Leave out the memory device modules ("Memory device: bench BMC
only"): give `OBMF_MEMDEV_HOST=n OBMF_GADGET_MTD=n` to every `make`
that builds, and in a kernel tree leave `CONFIG_USB_OBMF_MEMDEV_HOST`
and `CONFIG_MTD_OBMF` unset. Without them a plain `make` builds each
where the kernel has MTD, and once installed each loads by itself,
with no command, when its device is added. On a board that ran an
earlier drop, upgrade before a module of this drop loads and before
either side is connected, with both sides disconnected (`TESTING.md`,
"Build and load", gives the commands). Name the release and the module
root, `<root>`: the staging root of the board's image, given to the
install as `INSTALL_MOD_PATH`, or `/` for an install on the running
board itself, for its own kernel. Use the same two in each step: delete
any `obmf_memdev_host.ko*` and `mtd_obmf.ko*` under
`<root>/lib/modules/<release>/` (the `find` of `TESTING.md` follows
links, and stops the upgrade if it fails), install, run `depmod -b
<root> <release>` after the install (`modules_install` skips it, and
still succeeds, where the host has no `depmod` or the build no
`System.map`), and rebuild that release's initramfs where it held them.
Then check each side's running kernel, not its files: reboot into a
replaced kernel or image of a running release first, check that it is
the one running, that it is that release, and that neither driver is
registered on the auxiliary bus (`/sys/bus/auxiliary/drivers`); a check
that fails or cannot be made holds the connection. An old driver still
loaded, or built in, binds a new channel with no load. Unload one that
is loaded; boot a kernel or image without one that is built in or does
not unload. A read-only or managed image is replaced with one built
without them instead.

Out of tree, against the headers of the running kernel or of another
kernel build:

```sh
make OBMF_MEMDEV_HOST=n OBMF_GADGET_MTD=n   # /lib/modules/$(uname -r)/build
sudo make modules_install       # on the running board: /lib/modules/$(uname -r)/updates/
make clean
```

For another kernel, into the staging root `<root>` of its image, in this
order (`ARCH` and `CROSS_COMPILE` for a cross build only; first, on an
upgrade, the deletion above):

```sh
make OBMF_MEMDEV_HOST=n OBMF_GADGET_MTD=n KDIR=/path/to/kernel/build \
     ARCH=<arch> CROSS_COMPILE=<prefix>
cat /path/to/kernel/build/include/config/kernel.release   # <release>
make KDIR=/path/to/kernel/build ARCH=<arch> CROSS_COMPILE=<prefix> \
     INSTALL_MOD_PATH=<root> modules_install   # to <root>/lib/modules/<release>/updates/
depmod -b <root> <release>
make KDIR=/path/to/kernel/build clean
```

When `KDIR` is not given the Makefile takes `KERNEL_SRC`, so a Yocto
recipe with `inherit module` and `S` set to this directory needs no
install step of its own; give its `make` the two memory device switches
above, as any build; an upgrade takes the steps above, checked in the
deployed image and its packages, not the recipe's staging directory.
`make modules_install` installs the
modules the last build in this directory made (`modules.order`). After a
build with `KDIR=`, give `modules_install` and `clean` the same `KDIR=`,
and the install its `INSTALL_MOD_PATH`, as above: without `KDIR=` they
take the running kernel's tree, and the modules go under its release;
without `INSTALL_MOD_PATH` they go under the build host's own
`/lib/modules`.

The kernel must have `CONFIG_AUXILIARY_BUS=y`
(`REQUIREMENTS.md`). Without it the build stops before compiling,
with "the kernel has no CONFIG_AUXILIARY_BUS: enable a driver that
selects it".

Two kinds of kernel need a variable on the `make` line (below):

- The gadget function includes a header of the kernel's source tree
  (`drivers/usb/gadget/configfs.h`), which a kernel header package can
  lack (`KNOWN-ISSUES.md`). Against such
  headers, on a kernel with `CONFIG_USB_CONFIGFS`, build the host side
  only, `make OBMF_GADGET=n OBMF_GADGET_MTD=n OBMF_MEMDEV_HOST=n`, and
  build the device side against the configured source and build tree
  of the device's kernel.
- The build takes `obmf.ko`, `i2c-obmf.ko` and `obmf_tty.ko` whatever
  the kernel has (`KNOWN-ISSUES.md`): on a kernel without
  `CONFIG_USB` build the device side only, `make OBMF_PROFILE=gadget
  OBMF_GADGET_MTD=n`; without `CONFIG_I2C` add `OBMF_I2C=n`, without
  `CONFIG_TTY` add `OBMF_TTY=n`.

The switches go on the `make` line:

| switch | effect |
|---|---|
| `OBMF_LAYOUT_1_0_0=n` | builds for devices of the Errata 1 (3 Dec 2026) register layout; unset or `y`, the 1.0.0 layout (below) |
| `OBMF_DIALECTS=y` | builds the dialect support, for devices whose wire protocol is translated to OBMF-ICP |
| `OBMF_LSTP=y` | also binds LSTP devices; implies `OBMF_DIALECTS=y` |
| `OBMF_DEBUG=y` | builds the `dev_dbg()` messages in, for kernels without dynamic debug |
| `OBMF_KUNIT_TEST=y` | builds the KUnit cases into `obmf.ko`, with the LSTP cases when `OBMF_LSTP=y` is set too; the kernel needs `CONFIG_KUNIT` and `CONFIG_DTC`. **For test kernels only: do not load a KUnit build on a system that drives real devices** |
| `OBMF_PROFILE=memdev-host` | builds `obmf.ko` and `obmf_memdev_host.ko` only, for a host that serves a memory device: a bench BMC only ("Memory device: bench BMC only") |
| `OBMF_PROFILE=gadget` | builds `usb_f_obmf.ko` and `mtd_obmf.ko` only, for a USB device that reads a memory device from its host; add `OBMF_GADGET_MTD=n` except on a bench ("Memory device: bench BMC only") |

Without `OBMF_DIALECTS=y` or `OBMF_LSTP=y`, `obmf.ko` holds no dialect
code at all: it serves OBMF-ICP devices only. `Kbuild` also has an
`OBMF_CHECK_NAMES=y` switch, a source check for the maintainers; it
needs a script that is not in this drop, so leave it unset.

By default every module the kernel can take is built, but for the
core, I2C and serial modules, which are built whatever the kernel has
(above). One variable per module chooses otherwise: `y` builds
it and stops the build, before compiling, if the kernel lacks what it
needs (`OBMF_CORE` checks nothing, `OBMF_I2C` and `OBMF_TTY` only for
the core: none checks for the kernel's USB, I2C or TTY support,
above); `n` leaves it out.

| variable | module | in a kernel tree |
|---|---|---|
| `OBMF_CORE` | `obmf.ko` | `CONFIG_USB_OBMF` |
| `OBMF_I2C` | `i2c-obmf.ko` | `CONFIG_I2C_OBMF` |
| `OBMF_TTY` | `obmf_tty.ko` | `CONFIG_OBMF_TTY` |
| `OBMF_GPIO` | `gpio-obmf.ko` | `CONFIG_GPIO_OBMF` |
| `OBMF_SPI` | `spi-obmf.ko` | `CONFIG_SPI_OBMF` |
| `OBMF_MEMDEV_HOST` | `obmf_memdev_host.ko` | `CONFIG_USB_OBMF_MEMDEV_HOST` |
| `OBMF_GADGET` | `usb_f_obmf.ko` | `CONFIG_USB_CONFIGFS_F_OBMF` (selects `CONFIG_USB_F_OBMF`, the module) |
| `OBMF_GADGET_MTD` | `mtd_obmf.ko` | `CONFIG_MTD_OBMF` |

The function drivers and the memory device host need the core: with
`OBMF_CORE=n` they are left out, and one of them set to `y` stops the
build. A variable on the `make` line wins over the profile:
`make OBMF_PROFILE=memdev-host OBMF_I2C=y` adds the I2C driver (a
bench BMC only, as the profile). `cat modules.order` lists what was
built.

The gadget function and its MTD driver do not need the core:
`OBMF_CORE=n` leaves them as they are. `mtd_obmf.ko` needs the gadget
function: with `OBMF_GADGET=n` it is left out, and `OBMF_GADGET_MTD=y`
then stops the build. `make OBMF_PROFILE=gadget` builds the two device
modules only; add `OBMF_GADGET_MTD=n` except on a bench.
`OBMF_LAYOUT_1_0_0` applies to them as to the host ("The register
layout").

### The register layout

OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026) moves the channel 0 registers
from CONFIG_STATUS on, every channel's registers from CHANNEL_STATUS
on, and the 2-byte fields of a GPIO channel's configuration entry
(Table 77). A device reports the same version in either layout, so the
driver cannot tell which one a device uses: build the host for the
layout of the device's firmware. A loaded host module has one layout
for every device it binds, so devices of both layouts cannot share one
host.

| device firmware | in a kernel tree | out of tree |
|---|---|---|
| built before Errata 1 (the default of this drop) | `CONFIG_USB_OBMF_LAYOUT_1_0_0=y` | nothing, or `OBMF_LAYOUT_1_0_0=y` |
| built to Errata 1 (3 Dec 2026) | `# CONFIG_USB_OBMF_LAYOUT_1_0_0 is not set` | `OBMF_LAYOUT_1_0_0=n` |

`make` prints the layout it builds (`obmf: layout 1.0.0` or `obmf:
layout errata1`), and `modinfo -F layout obmf.ko` prints the layout of
a built module: check it before installing.

The gadget function has the same choice, and
must be built for the same layout as the host it is plugged into:

| the host | build the gadget function with |
|---|---|
| built for the 1.0.0 layout (the default of this drop, and every earlier drop) | `CONFIG_USB_F_OBMF_LAYOUT_1_0_0=y` (the default); out of tree, nothing or `OBMF_LAYOUT_1_0_0=y` |
| built for Errata 1 (3 Dec 2026) | `CONFIG_USB_F_OBMF_LAYOUT_1_0_0` not set; out of tree, `OBMF_LAYOUT_1_0_0=n` |

The function names its layout when it binds:
"obmf: OBMF-ICP register layout 1.0.0" or "... errata1", and
`modinfo -F layout usb_f_obmf.ko` prints the layout a built module
has: check it before installing. Two different layout words in the
host's and the device's logs mean a mixed pair: build both for one
layout. With a mixed pair no channel is expected to bind, so the
device's MTD device never appears.

The driver names its layout when it binds: the bind line reads
"OBMF-ICP 1.0 device '<name>' (layout 1.0.0): ..." or "(layout
errata1)", and a failed discovery "discovery failed (layout <layout>):
<errno>". A host built for the other layout than the device's mostly
binds no channel, or fails its discovery: channel numbers "ignored" at
bind ("channel <i>: header gives number <j>, ignored"), then a bind
line with no channel, or "discovery failed (layout errata1): -EIO". A
host built for 1.0.0 can also read the vendor configuration region of
a device built to Errata 1 as a channel 1. Check the layout first when
a device that bound before binds no channel, or a channel it does not
have.
The layout changes nothing for LSTP devices. The 1.0.0 option is for
the transition: a later drop makes Errata 1 the default, and the
option then goes away.

The Errata 1 build also follows Errata 1 where the host switches and
resets a memory device channel: a switch is an apply (CHANNEL_ENABLE
with APPLY_CONFIGURATION), put off while another party's configuration
change is pending on the device ("channel <n>: switch deferred, other
party's change"); a channel whose RUNTIME_CONFIG_SUPPORTED reads 0 is
switched by the device ("channel <n>: runtime configuration not
available"); and after a channel reset the host switches the channel
on again when it has an image committed, unless the device switches it
then, or a suspend, a transport failure or the device's loss cut the
reset short. `KNOWN-ISSUES.md` lists what this means for a device that
another party configures too.

Provisioning a device (writing its manufacturing configuration and
locking it) while this driver is bound to it is not supported in this
drop, in either build. Unbind the driver from the interface before the
first manufacturing configuration write, keep it unbound, and do not let
the tool or udev attach it again until the global commit is done; then
check each channel's CHANNEL_STATUS: CONFIGURATION_LOCKED, and on an
Errata 1 device also CHANNEL_ENABLED and RUNTIME_CONFIG_SUPPORTED.
`KNOWN-ISSUES.md` lists the issues this avoids.

In a kernel tree, `drivers/usb/misc/obmf/Kconfig` describes `obmf.ko`,
the memory device host and their options, with the entries of the
I2C, serial, GPIO and SPI drivers (`I2C_OBMF`, `OBMF_TTY`,
`GPIO_OBMF`, `SPI_OBMF`); a kernel tree that takes them moves each
entry to the `Kconfig` of the directory its driver sits in.
`.kunitconfig` builds every suite. `REQUIREMENTS.md` covers the kernel
versions and the Kconfig options.

`spi-obmf.ko` has the module parameter `auto_bind_spidev` (default
off), in the out-of-tree build only. **It is for development and
debugging only, not for production**: with `auto_bind_spidev=1`, each
chip select of an SPI channel that has no firmware description of its
clients gets a spidev device. Describe SPI clients in device tree or
ACPI instead (`REQUIREMENTS.md`). `OBMF_SPI_SPIDEV=n` on the `make`
line leaves the parameter out.

The modules are out of tree and unsigned, so the first `insmod`
taints the kernel. `TESTING.md` covers loading and checking them.

## What changed since drop 5

`CHANGELOG.md` lists every change, the fixed and new known issues and
what was tested for every drop; this section describes the changes
you act on.

Drop 7 over drop 6: code changes in the gadget function only. The
gadget function is validated for one USB device controller, the Aspeed
vhub device controller (aspeed-vhub), by these checks only: a reading
of the mainline aspeed-vhub driver, KUnit with a stand-in controller,
and a USB/IP software controller (usbip-vudc) in QEMU, where drop 6
hung in the drain and this drop did not. Confirmation on the target
hardware, with its vendor kernel, is pending: no hardware USB device
controller was tested with this drop. `KNOWN-ISSUES.md` lists what
applies on other controllers.

- The fix addresses the aspeed-vhub pull-down requeue loop behind the
  reported hang at an unbind of the gadget (`echo > UDC`) or a
  reboot, present in drop 6: a receive request of the current
  interface setting that the controller gives back cancelled, shut
  down or aborted while it drains the endpoint is no longer queued
  again from its completion (`CHANGELOG.md`, drop 7).
- A receive transfer of the current interface setting that the
  controller cancels, shuts down or aborts now waits for the host's
  next selection of the interface. On a controller that ends a
  transfer so on a link that stays up (dwc3 after a bus error, lpc32xx
  or the Xilinx controller after a DMA error), the function receives
  nothing once both receive requests have ended so (on lpc32xx one DMA
  error may be enough: after it, lpc32xx does not start the next
  queued request), until the host selects the interface again. The
  function has no counter or log line for the waiting requests; the
  lpc32xx and Xilinx controller drivers log the DMA error itself.
  Reconnect or re-enumerate the device so that the host selects the
  interface again (a `SET_CONFIGURATION` or `SET_INTERFACE` that
  succeeds, or an unbind and bind of the gadget); a bus reset alone,
  without that selection, leaves the device unconfigured
  (`KNOWN-ISSUES.md`).
- Three known issues of drop 6's gadget function on other controllers
  are new in `KNOWN-ISSUES.md`: on dwc3, the Xilinx controller and
  PXA25x, a receive transfer given back inside the queue call can hang
  the function on its own lock; on dwc2, a read sent while the host
  has the bus suspended fails at once; on Tegra XUDC, a drain after a
  babble or a stopped endpoint can still requeue without end: do not
  use the gadget function on Tegra XUDC until a later drop.
- One known issue on the host side, present in every earlier drop,
  is new in `KNOWN-ISSUES.md`: a bulk IN error as the host starts
  reception can fail a system resume or a bind; bind the interface
  again through sysfs, or replug the device.
- One known issue of drop 6's host side with LSTP devices is new in
  `KNOWN-ISSUES.md`: the late answer to a request that timed out is
  translated back with another request's lengths. No wrong data
  reaches a caller; read a GPIO channel's `protocol_errors` that rose
  with its `timeouts` as this issue. OBMF-ICP devices and builds
  without LSTP are not affected.
- Another known issue of drop 6's host side with LSTP devices is new
  in `KNOWN-ISSUES.md`: the late answer to a configuration read at
  discovery or an I2C bus recovery that timed out is translated as if
  it answered a translated request. No wrong data reaches a caller;
  read a count of 1 in `protocol_errors` on channel 0 next to the log
  line "discovery: late response, retrying" as this issue. OBMF-ICP
  devices and builds without LSTP are not affected.
- One rule in `ASSUMPTIONS.md` changed, in the assumption on how
  readers find this driver's MTD devices: a provisioning that writes
  the MTD device at its `add` event (a udev rule, for example) runs
  one writer at a time, under a lock, since a bind during its run can
  add a device; a write by hand or on the bench still keeps every MTD
  device on that side as it is from the pick to the end of the write.

Please confirm on your BMC that unbinding the gadget (`echo > UDC`)
completes, that the BMC boots again after a reboot, and that host
traffic resumes after the gadget is bound again.

Everything below came with drop 6, over drop 5, and is in this drop
too.

The memory device host, new in this drop:

- `obmf_memdev_host.ko` serves each memory device channel the device
  consumes (DEVICE_ROLE 1, OBMF-ICP 1.0.0, 5.12, Table 59) from a
  RAM-backed MTD device under the channel's auxiliary device,
  `/sys/bus/auxiliary/devices/obmf.memdev_host.<id>/mtd/`, named after
  the channel. Pad the image to the MTD device's size (the `size` of
  its `mtd<n>` there), then write every byte of it and close the
  device: the close commits it. Read it only through one open checked
  to be the MTD device you found, and write it only through a writable
  open made again from such a checked open and checked the same way
  before a byte goes; never by its path with
  `flashcp`, `dd`, `cat`, `cmp` or a shell `>`, nor through the MTD
  core's nvmem view of it: when ours goes, another MTD device, another
  channel's or one of the board's own flash, can take its number
  before the path is opened (`TESTING.md`, "Memory device host", pads
  the image and writes it so, refusing an image larger than the MTD
  device).
  An erase does not count as written: after a write of fewer bytes
  than the size nothing is committed, the image served before stays,
  and before the first image the only sign is the line `no image
  committed 300 s after bind`. Find the MTD device under its parent,
  not by its number or name alone.
- The memory device host and the gadget's MTD driver are for a bench
  BMC only. A plain `make` builds them where the kernel has MTD; the
  build commands of this README pass
  `OBMF_MEMDEV_HOST=n OBMF_GADGET_MTD=n` and leave them out; its profile
  examples `make OBMF_PROFILE=memdev-host` and
  `make OBMF_PROFILE=gadget`, marked bench only in the table of "Build",
  build them ("Memory device: bench BMC only", "Build"). On such a
  bench, `TESTING.md`, "Memory device host", has checks of the names and
  numbers the kernel may select an MTD device by; they help, but do not
  clear a board. The MTD device takes the channel's name, or for a
  channel with no valid name (none, not valid UTF-8, or holding a
  character below U+0020 or U+007F) its parent's,
  `obmf.memdev_host.<id>`.
- The host switches the channel on only with a committed image, so the
  device reads a channel without one only when the channel is still on
  from before the bind and the switch-off at bind is put off or fails
  (answered busy until an image is in place; `KNOWN-ISSUES.md`); a new
  image takes the channel off, answers every read of the old image and
  switches it on again with the new one. The image is lost when the
  driver unbinds: write it again after each bind (a udev rule on the MTD
  device's `add` can do that, one run at a time under a lock:
  `ASSUMPTIONS.md`). In the Errata 1 build a channel whose
  RUNTIME_CONFIG_SUPPORTED reads 0 is the device's to switch: it may
  read before the first image, answered busy, and a new image goes in
  place while it may read (`KNOWN-ISSUES.md`).
- When an answer to the device cannot be sent on such a channel, the
  host resets that channel alone (CHANNEL_RESET, OBMF-ICP 1.0.0, 5.15,
  Table 65), keeping it on while it is on with its image in place
  (in the Errata 1 layout it switches the channel on again after the
  reset, unless the device switches it then, or a suspend, a transport
  failure or the device's loss cut the reset short); a device that
  drops the request it waited for before it answers the reset write
  goes on. Other channels are not touched. A device that answers the
  reset write first can get the data of another read after the reset
  (`KNOWN-ISSUES.md`), from the reset itself on, before any line is
  logged. With firmware whose order is not known, or known to answer
  first, an evaluation that relies on the bytes served leaves no room
  for this automatic reset: once the channel has lost an answer
  (`channel <n>: answer not sent`, the reset's trigger; the interface's
  `events/answer_not_sent`, `events/channel_reset` and
  `events/channel_reset_failed` count each one, also those the rate
  limit keeps out of the log, but for the whole interface: a rise of
  one that the log does not attribute to a channel holds every memory
  device channel of the interface), take no memory device read since
  then as right until the USB device was reset or replugged, the image
  committed again and the bytes the device reads checked. Neither a
  `channel <n>: reset` line, its absence nor `obmf/state` reading
  `live` shows that they are right.

The gadget function and its MTD driver, new in this drop:

- On a USB device that runs Linux, `usb_f_obmf.ko` presents the
  memory device channels made in its configfs directory
  (`functions/obmf.<name>/memdev.<N>`, with `channel_name`,
  `device_size`, `erase_size` and `max_read_size`), and `mtd_obmf.ko`
  shows each one the host enables as a read-only MTD device under
  `/sys/bus/auxiliary/devices/usb_f_obmf.memdev.<I>/mtd/`, named after
  the channel. Find it under its parent, by the parent's `name`
  attribute, not by its number or name alone: each enable gives a new
  auxiliary device and a new MTD device.
- With the memory device host of this drop on the other end, the
  device's MTD device appears when the first image is committed on the
  host, goes and comes back with each new image (`remove`, then `add`),
  and stays across a reset of the channel; in the
  Errata 1 layout a reset of the channel removes it, and it comes back
  when the host enables the channel again, which this drop's host does
  after the reset while it serves an image, retried as any switch,
  except after a reset that a suspend, a transport failure or the
  device's loss cut short (after a suspend the resume writes the reset
  again; after a transport failure or the device's loss nothing more
  is written to the channel). Reads of it return the
  image committed last, `EBUSY` while the host has none, and `ENODEV`
  once the device has gone; see `CHANGELOG.md` for every errno.
- `Documentation/ABI/testing/configfs-usb-gadget-obmf` has the full
  text of the attributes and of what a read returns.

A held channel after a timeout:

- After a request gets no response in time, nothing else is sent on
  its channel until the late response comes; no timer ends the wait.
  A request meanwhile fails with `EBUSY` after its own timeout, with
  one line per held period (`channel <n>: reply owed, request
  refused`). A device that never sends the late response keeps the
  channel held until the USB device is reset or replugged. Do not
  rebind the interface instead: that ends the hold on the host only,
  and the device may still send the response, to the new binding
  (`KNOWN-ISSUES.md`). On channel 0 that also means no channel can be
  switched on, off or reset (`KNOWN-ISSUES.md`).

A device that needs a reset:

- `/sys/bus/usb/devices/<interface>/obmf/state` reads `needs_reset`
  while the device needs a reset of the USB device to work again: a
  transport error stopped it, a channel 0 request was refused for a
  response that never came, or a channel reset after an unsent answer
  failed, before it was sent or before the device confirmed it; else
  `live`. A change the driver samples wakes `poll()` on the file and
  sends a uevent on the interface (`ACTION=change`, `OBMF_STATE=live` or
  `OBMF_STATE=needs_reset`), so a udev rule can reset the USB device;
  the driver itself never resets it. The notice is best effort: the
  driver samples the value when its work runs and notifies it only if
  it differs from the last one it notified, so a state that comes and
  goes before then wakes and sends nothing, a cause that begins or ends
  while the file stays `needs_reset` sends nothing, and a uevent that
  cannot be sent is not sent again, its value counting as notified.
  Read the file when you start to watch, after each wake
  or uevent, and at intervals if you take uevents only: it says what
  holds now. The kernel log has a line at each event that sets a cause
  (the refused request's and the failed reset's lines rate limited),
  which can come again while the cause holds, but not whether that cause
  still holds. A held channel 0 ends by itself when its response comes,
  and a failed channel reset when an answer is sent on that channel or a
  later reset of it succeeds; the file then reads `live` again unless
  another cause still holds. A device whose configuration cannot be read
  is released: its signal is the interface's unbind uevent, after a
  "discovery failed" line.
  `Documentation/ABI/testing/sysfs-bus-usb-devices-obmf` has the full
  text.

I2C bus recovery:

- An I2C channel whose configuration has BUS_RECOVERY_SUPPORTED (Table
  79) gets the I2C core's bus recovery. When a transfer fails with the
  I2C timeout (0x40) or Bus Busy (0x42) status, the driver reads
  I2C_CONTROLLER_STATUS (Table 69): with SDA held low (SDA_LOW_TIMEOUT)
  and the device's automatic recovery off (AUTO_BUS_RECOVERY_ENABLE
  clear), it starts one recovery: CLEAR_STATUS, then
  TRIGGER_BUS_RECOVERY, then BUS_RECOVERY_SUCCESS or
  BUS_RECOVERY_FAILED read for up to 100 ms. The transfer still returns
  its own error; the client retries as it would. SCL held low alone,
  and SDA held low with the device's automatic recovery on, are only
  logged. The driver never changes AUTO_BUS_RECOVERY_ENABLE: it stays as
  the device sets it. Each outcome has a line and a counter in the
  interface's `events/` (`CHANGELOG.md`). That is the host's own
  trigger, on OBMF-ICP channels only: on LSTP adapters the host starts
  no recovery. Another kernel caller can still ask the I2C core for one
  (`i2c_recover_bus()`) on any channel that offers it, LSTP channels
  included, whatever the device's automatic recovery setting; and a
  device with automatic recovery on runs its own. A recovery can cut
  another controller's transfer on a shared bus: keep the channel the
  only I2C controller on its bus (`KNOWN-ISSUES.md`), from before
  `i2c-obmf.ko` loads with the device present, as the adapter can
  reach its bus as it registers (firmware-described or detected
  clients). A shared bus takes both of these: no kernel caller of the
  recovery for the channel's adapter (on an OBMF-ICP channel,
  BUS_RECOVERY_SUPPORTED turned off in its configuration removes it;
  an LSTP channel always offers recovery to the I2C core, so every
  kernel caller of `i2c_recover_bus()` for its adapter is excluded),
  and the firmware's own recovery safe on that bus, or not available,
  as its author says.

Errnos that differ from drop 5:

- `EBUSY` from any function driver: a request on a channel held for a
  late response (above).
- `ESHUTDOWN` from the GPIO, SPI and serial
  drivers: a request in progress when the interface unbinds or the
  device is unplugged (before: `ENODEV`); a request after that still
  fails with `ENODEV`, as does one the USB core refuses before the
  disconnect runs. I2C clients still see `ENODEV`.
- `ENODEV` instead of `EIO`: a send the USB core refuses because the
  host controller has stopped (it is being removed, as when a dock is
  unplugged, or has died), or because the device is already marked
  gone.
- Fewer `EPROTO`: a response longer than its fields is taken, cut to
  what the request expects; a GPIO or IPMI response whose command byte
  differs from the request's in bits [7:4] is now `EPROTO`.

The register layout: the default build is for devices of the 1.0.0
layout, as all earlier drops were; a device built to Errata 1 (3 Dec
2026) needs the option of "The register layout", above.

Device requests that come before the host has read the channels (serial
input right after the device is plugged in, reset or bound again) are
now answered once the channels are read (a GPIO Interrupt Notify
Datagram, and on an LSTP device any GPIO interrupt, needs no answer and
is dropped); before, they were dropped and the device's channel waited.
If the bind fails first, one line says so ("<n> device requests not
answered: reset the device"): reset the USB device or replug it. An
unbind before the channels are read leaves them unanswered too, with no
line: reset or replug then as well.

## What was tested

These modules, built from this tree. The gadget function's KUnit
runs, with its new cases for the fix of the unbind hang, and the
usbip-vudc run below are this drop's, run on its code before a
comment-only revision of the fix, and so are the host suites (418
cases, 518 with LSTP, passed except the 15 cases that the 1.0.0 layout
skips, no kernel report: `CHANGELOG.md`, "Tested on"), and so are
the builds (W=1, on five kernels, each in both layouts, 0 warnings);
the memory device and two-channel scenarios against the gadget
function below were run again on this drop's code, with drop 6's
result in every row. Drop 6's results, not run again: the layout
check and the channel switch and reset scenarios against the gadget
function, the host against a model of a device, and the hardware
runs; the host side's code is the same, the gadget function's differs
by the fix.

- The fix of the unbind hang in a QEMU guest at v7.3-rc6 with KASAN,
  lock debugging and two CPUs: the gadget function on usbip-vudc, read
  by the memory device host over `vhci_hcd` under traffic. With drop
  6's gadget function the unbind row, the detach row and the row of 40
  alternating unbinds and detaches each hung in the drain (the last at
  its first unbind); with this one those three and a row with no event
  passed, no kernel report; the USB/IP client retried its reconnect
  once in the detach row and nine times in the alternating row, by
  reading a USB/IP effect.
- KUnit on x86_64 at Linux v7.3-rc6: the native suites with the I2C,
  serial, GPIO and SPI drivers and the memory device host built in,
  and with LSTP, each with the 1.0.0 layout and with Errata 1: 418
  cases without LSTP, 518 with it, all passed with Errata 1, and with
  the 1.0.0 layout all but the 15 cases of the Errata 1 layout's
  rules, which that build skips; also with KASAN and debug
  objects, with lock debugging and with `FORTIFY_SOURCE`, no kernel
  report.
- Builds with `W=1 C=1` against Linux v7.3-rc6 (x86_64, with KASAN and
  with `FORTIFY_SOURCE`), v6.18.34 and the Raspberry Pi 6.12 kernel
  (arm64), without and with LSTP, and the `memdev-host` profile: 0
  warnings; the build stop on a kernel without the auxiliary bus.
- The memory device host against the gadget function
  and its MTD driver (of this tree for the memory device and
  two-channel scenarios; drop 6's for the layout check and the channel
  switch and reset scenarios), both in one QEMU guest at v7.3-rc6
  with KASAN and lockdep, over `dummy_hcd`, with the 1.0.0 layout and
  with Errata 1 on both sides: the memory device scenarios (bind,
  image and new image, read-only access, an image past the end, host
  rebind, link loss and gadget teardown, two gadgets, partitions,
  module removal under a reader, a read held after a host timeout,
  races with a reader running), 47 in each layout: with 1.0.0, 40
  passed, 4 skipped (superseded by the host's present switching) and 3
  showed the known issue of a memory device that cannot be switched
  while the host holds channel 0 (`KNOWN-ISSUES.md`); with Errata 1,
  41 passed, the same 4 and 1 more skipped (its premise is not reached
  in that layout) and 1 showed that issue; and the two-channel
  scenarios (among them a channel reset after an answer the host could
  not send, with the device kept and the reader's reads all served in
  the 1.0.0 layout, the device removed and added again with Errata 1),
  9 in each layout, all passed; the layout check in each layout,
  passed; with Errata 1 also 6 scenarios of the channel switch and
  reset, 5 passed and 1 not built (a suspend between the reset and the
  switch on). No kernel report.
- The host against a model of a device in the same guest: in each
  layout 13 scenarios (bind, I2C, serial, unplugs, rebind, unload,
  channels the device has off, the layout, and twice the model in the
  other layout: no channel bound), all passed; with Errata 1 also 2 on
  the I2C and serial channels' enable, passed, and 28 memory device
  scenarios: 27 passed, and 1 failed by the known issue of a read
  answered across a channel reset (`KNOWN-ISSUES.md`): its model
  answers the channel reset write before it resets (our gadget
  function resets first). No kernel report.
- The gadget function and its MTD driver: KUnit at Linux v7.3-rc6 with
  both layouts, 95 cases, 84 of them the gadget function's, also run
  alone (1 skipped without the MTD driver built in), and in each layout
  the cases of the other layout's rules skipped (with the MTD driver 3
  in the 1.0.0 build, 9 in the Errata 1 build; the gadget function
  alone 4 in the 1.0.0 build, 10 in the Errata 1 build); the gadget
  function built with `W=1 C=1`
  against Linux v7.3-rc6 and v6.18.34 (x86_64) and the Raspberry Pi 6.12
  kernel (arm64), its MTD driver against the Raspberry Pi 6.12 kernel, 0
  warnings, and the `gadget` profile against Linux v7.3-rc6.
- On hardware: the 1.0.0 build on Linux 6.12 (arm64, a Raspberry
  Pi 5) with a development microcontroller board running LSTP firmware
  and then OBMF-ICP firmware: I2C, serial, GPIO reads and writes with
  one output looped to one input, unbinds, a USB reset and three cable
  pulls on each (idle, during I2C reads, with every function in use),
  and on LSTP SPI through spidev, where the LSTP firmware's SPI issues
  of `KNOWN-ISSUES.md` showed as described. No hardware run set up or
  received a GPIO interrupt: GPIO interrupts were tested only with
  emulation, in the KUnit suites, whose fake transport plays the
  device.

No Errata 1 hardware was available: the Errata 1 build is tested with
KUnit, against our own gadget function and against the model only.

Not tested yet: the memory device host against a device other than
our gadget function and the model; the I2C bus recovery
on a device (KUnit runs it on the fake transport); `obmf/state` and
its uevents on a device; a held channel after a real response timeout
on a device; the channel reset of a memory device channel on a device;
the gadget function on a hardware USB device controller (it has run
only on `dummy_hcd`, and on usbip-vudc in QEMU for the unbind fix); a mixed pair of layouts
on hardware; a build against a kernel header package, and the
`TESTING.md` recipes as a whole (their copy steps were replayed into
a clean Linux v7.3-rc6 tree and checked with the preprocessor only,
and the image padding on files); and, still from drop 5: SPI clients
described through a firmware node (device tree or ACPI), a function
driver's unbind while the device does not answer or answers slowly,
on a device (KUnit runs it on the fake transport), writes to SPI
flash, GPIO interrupts on a device, GPIO consumers described through
a firmware node, the report lines on a device, system sleep and
resume on a device, a failed discovery on a device, the USB
transport's error handling on a device (transfer errors, a real
stall, the failure after repeated errors), the per-message bulk OUT
transfers on a device that takes no data or stalls its bulk OUT
endpoint, a transport failure and the serial hang-up on a device, module
autoload, two OBMF-ICP hardware devices on one host, a kernel with KASAN
at run time on a device, a `clock-frequency` that differs from the
channel's speed, and the out-of-tree KUnit build.

`TESTING.md` describes how to repeat these checks on your hardware.

## Documents

| file | what |
|---|---|
| `ARCHITECTURE.md` | the layers, how a channel becomes a device, the request and device request flows, the memory device host, the gadget function and its MTD driver, the dialect support, lifetime and power management, the counters |
| `REQUIREMENTS.md` | kernel versions, Kconfig and build switches, the register layout, the USB match, what the driver needs from a device, what the gadget function needs from its kernel and its host, how to describe function devices in device tree and ACPI, the interfaces to user space |
| `KNOWN-ISSUES.md` | what is wrong or missing, why, and what closes each item |
| `ASSUMPTIONS.md` | where the specifications leave a point open: the reading this driver takes, the options, what a device needs, and what closes each item |
| `TESTING.md` | KUnit, build and load, what the kernel log shows, I2C, serial, GPIO, SPI and memory device checks, the gadget function and its MTD driver, unbind and unplug, the counters, what to send with a report |
| `CHANGELOG.md` | per drop: what was added, changed and fixed, the known issues closed, opened and changed, and what it was tested on |

The specification sections these documents cite are those of
OBMF-ICP 1.0.0 (and, for the Errata 1 layout, OBMF-ICP 1.0.0 Errata 1
(3 Dec 2026)) and
OBMF-ICP over USB 1.0, and for LSTP devices of LSTP 1.0.

When a report is about a known issue or an assumption, please quote its
number from `KNOWN-ISSUES.md` or `ASSUMPTIONS.md`, and attach what
`TESTING.md` "What to send with a report" lists. Include `obmf/state`
and the interface's `events/` counters.
