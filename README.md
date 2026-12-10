# OBMF-ICP over USB: Linux drivers (evaluation drop 8)

This is a Linux driver for USB devices that implement the OCP Open
Boot and Management Framework Interface Consolidation Protocol
(OBMF-ICP 1.0.0) over USB (OBMF-ICP over USB 1.0). It discovers the
channels of the device through channel 0 and gives each channel that
has a function driver its own device on the auxiliary bus. Function
drivers for I2C controller, serial, GPIO and SPI controller channels
are included, an MMIO window that reads and writes the window of an
MMIO channel the device produces, and a memory device host driver that
serves an image to a device through a memory device channel the device
consumes.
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

This is the eighth evaluation drop of work in progress toward upstream
Linux: drop 7 with the MMIO window, the reading of a device's
Interrupt IN endpoint and three more fixes on the host side
(`CHANGELOG.md`).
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
| `obmf_mmio.ko` | `drivers/usb/misc/obmf/obmf-mmio.c` | one character device `/dev/obmf-mmio<id>` per MMIO channel the device produces, read and written at an offset into the channel's window; with LSTP and out of tree, also an LSTP device's vendor MMIO channel | auxiliary devices `obmf.mmio` |
| `obmf_memdev_host.ko` | `drivers/usb/misc/obmf/obmf-memdev-host.c` | one RAM-backed MTD device per memory device channel the device consumes; the device reads the image user space writes there | auxiliary devices `obmf.memdev_host` |
| `usb_f_obmf.ko` | `drivers/usb/gadget/function/f_obmf.c` | on a USB device: the gadget function, one OBMF-ICP over USB interface whose channels are memory devices the device reads from the host; while the host has a channel enabled, one auxiliary device per channel | a configfs gadget's `obmf` function (`functions/obmf.<name>`) |
| `mtd_obmf.ko` | `drivers/mtd/devices/mtd_obmf.c` | one read-only MTD device per memory device of the gadget function, named after its channel | auxiliary devices `usb_f_obmf.memdev` |

The function drivers, the MMIO window and the memory device host use
symbols of `obmf.ko`, so load `obmf.ko` first. Out of tree,
`gpio-obmf.ko` is built only against a kernel with
`CONFIG_GPIOLIB_IRQCHIP`, `spi-obmf.ko` only against one with
`CONFIG_SPI_MASTER`, and `obmf_memdev_host.ko` only against one with
`CONFIG_MTD`, unless the build asks for them ("Build").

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

- `drivers/usb/misc/obmf/`: the core, the MMIO window and the memory
  device host, with their `Kconfig`, `Makefile` and `.kunitconfig`;
- `include/linux/usb/obmf.h`: the interface for function drivers, and
  the wire structures the host and the gadget function share;
- `drivers/i2c/busses/i2c-obmf.c`, `drivers/tty/obmf_tty.c`,
  `drivers/gpio/gpio-obmf.c` and `drivers/spi/spi-obmf.c`: the
  function drivers;
- `Documentation/ABI/testing/sysfs-bus-usb-devices-obmf`: the
  interface's `obmf/name` and `obmf/state`;
- `Documentation/ABI/testing/sysfs-class-misc-obmf-mmio`: the MMIO
  window's `window_base` and `window_size`;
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
| `OBMF_LSTP_VENDOR_MMIO=n` | with `OBMF_LSTP=y`: leaves an LSTP device's vendor MMIO channel unserved, as a kernel tree build does; unset, the MMIO window serves it |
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
| `OBMF_MMIO` | `obmf_mmio.ko` | `CONFIG_USB_OBMF_MMIO` |
| `OBMF_GADGET` | `usb_f_obmf.ko` | `CONFIG_USB_CONFIGFS_F_OBMF` (selects `CONFIG_USB_F_OBMF`, the module) |
| `OBMF_GADGET_MTD` | `mtd_obmf.ko` | `CONFIG_MTD_OBMF` |

The function drivers, the MMIO window and the memory device host need
the core: with `OBMF_CORE=n` they are left out, and one of them set to
`y` stops the build. The `gadget` and `memdev-host` profiles leave the
MMIO window out. A variable on the `make` line wins over the profile:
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
the MMIO window, the memory device host and their options, with the
entries of the I2C, serial, GPIO and SPI drivers (`I2C_OBMF`,
`OBMF_TTY`, `GPIO_OBMF`, `SPI_OBMF`); a kernel tree that takes them
moves each entry to the `Kconfig` of the directory its driver sits in.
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

## What changed since drop 7

`CHANGELOG.md` lists every change, the fixed and new known issues and
what was tested for every drop; this section describes the changes
you act on. What drop 7 and drop 6 changed, and what you act on for
them, is in `CHANGELOG.md`, "Drop 7" and "Drop 6".

Drop 8 over drop 7: code changes on the host side only; the gadget
function and its MTD driver are drop 7's.

- The MMIO window, new: `obmf_mmio.ko` gives each MMIO channel the
  device produces a character device, `/dev/obmf-mmio<id>`, with the
  window's base and size in `window_base` and `window_size` under
  `/sys/class/misc/obmf-mmio<id>/`. Offset k of the node is the device
  address `window_base` plus k. `<id>` is the number of the channel's
  function device, `obmf.mmio.<id>`, not the channel's number: find a
  channel's node as `TESTING.md`, "MMIO window", shows. Read and write
  it with one call of the size and at the offset you mean: a call that
  fits one transaction and does not cross 4 GiB is one transaction with
  that address and length, and a tool that reads ahead in large blocks
  reads more of the window than you asked for. `TESTING.md` reads a
  register with `dd` (`iflag=skip_bytes`) on a bench whose binding stays
  put, and says what a write needs: a tool that makes one positioned
  write and checks its count (in a test, GNU `dd` 9.4 wrote the rest of
  a short write with a second call). **Write only an address whose
  effect you know**: a write reaches the device's registers or memory.
  The node is root's, mode 0600, and 0400 or 0200 for a channel that
  takes one direction only; a udev rule may widen it.
- Errors of the window: a call returns the bytes of the transactions the
  device answered with Success and whose data it could copy; when a
  transaction after the first fails, the call returns the bytes done,
  and the next read or write of 1 byte or more on the same open file
  that reaches the driver's check, or its close, returns the error (not
  a bad buffer's `EFAULT`, a gone device's `ENODEV` or a stop for a
  signal; after an unbind or an unplug that next call gets `ENODEV`
  instead, and the error is dropped). `ETIMEDOUT`, `EIO`, `ENODEV`,
  `EPROTO`, `ETIME` and `EPIPE` leave the outcome open (`EPIPE` sent
  nothing when the endpoint was already halted, but a transfer that
  stalled may have reached the device, and the two give the same error):
  the device may have carried out the failed transaction. Check a write
  that may have been carried out by another path than the window (the
  device's own log or console, a vendor tool), above all for a register
  whose effect cannot be undone (one-time-programmable memory). Make one
  call at a time and check its result before the next; poll the window
  only where the known issue below is accepted. Take a call that fails
  with `ETIMEDOUT`, `EIO` or `EPIPE`, or one that returns fewer bytes
  than asked without ending exactly at the window's end (a short return
  that came with a signal included; its error comes at the next nonzero
  call on that open file that reaches the driver's check, or at its
  close, and some short returns keep none), as a failed USB transfer
  unless evidence that belongs to that call shows the device's own
  status (`EIO`) or a response timeout (`ETIMEDOUT`, which holds the
  channel): the log lines `channel <n>: device error <status>` and
  `channel <n>: no response in <ms> ms` name only the channel, so they
  count only when nothing else used it in between, and a missing counter
  or line never clears a failure. Then stop all traffic to the device,
  all its channels, first: every result of the window can belong to an
  earlier transaction, not only the next one, a check through the window
  can take the same shifted answer, and a request on another channel of
  the device can be affected too (a known issue, below). Keep the result
  as possibly wrong, close the file and check the error its close
  returns (the result stays suspect even when the close succeeds), then
  reconnect the device, or reset it and check the interface
  (`TESTING.md`, "Unbind, unplug and unload": by its current path, its
  `driver` link, a bind only if it has none, then a completed
  discovery), and send no more requests until a fresh discovery has
  completed. Before discovery the new binding waits, for at most about
  30 s, until 1 s passes with nothing late from the device; that does
  not clear what the device still owes. `TESTING.md`, "MMIO window",
  lists every error.
- With LSTP, out of tree: an LSTP device's vendor MMIO channel is
  served through the same node, a window the driver gives it at base
  0 of 0xffffffff bytes, which says nothing of the registers the
  device maps: read only the offsets the device's vendor documents.
  The byte at offset 0xffffffff cannot be reached (a new known issue).
  `OBMF_LSTP_VENDOR_MMIO=n` leaves the channel unserved.
- The Interrupt IN endpoint is read: a device that sends its GPIO
  Interrupt Notify there now delivers its GPIO interrupts (a known issue
  since drop 6, fixed). A bind line "interrupt in endpoint with
  wMaxRdInterruptSize 0, not read", `wMaxRdInterruptSize <n> over the
  interrupt in endpoint's <m> bytes, not read` or `wMaxRdInterruptSize
  <n> without an interrupt in endpoint` means that the device's
  descriptors do not meet OBMF-ICP over USB 1.0, 5.2, and that the
  endpoint is not read: report it with the firmware's version. `channel
  <n>: response on interrupt in, dropped` means that the device sent a
  response on the endpoint the binding keeps for notifications; the
  request it may answer then times out unless a valid answer comes on
  bulk IN.
- Three more known issues of drop 7 on the host side are fixed: a bulk
  IN error as the host starts reception (a receive transfer submitted
  twice, or a submission refused by the clear of a halt) no longer fails
  the OBMF-ICP interface's bind or resume, and with LSTP devices the
  late answer to a request that timed out is no longer translated with
  another request's lengths, nor, after a configuration read at
  discovery or an I2C bus recovery, as a translated answer: the
  `protocol_errors` counts that drop 7 asked you to read as these issues
  no longer come from them.
- Five known issues changed. A transaction of the MMIO window whose send
  fails holds nothing, so if the device took it anyway its late answer
  can complete the window's next transaction: a read can return another
  address's data, and a write can be reported done; while calls follow
  each other before the device answers, each can take the answer of the
  one before (Low, not seen in any run; send one request at a time, and
  scan or poll only where the issue is accepted; after such a failure
  stop all traffic to the device, as above, unless evidence that belongs
  to that request shows the device's own status or a response timeout;
  its fix is planned for a later drop); the issue of a late response
  after a timeout names the window as one more user of that path and
  gives the same advice after a failed USB transfer. The window is among
  the function drivers that exist, and with LSTP, out of tree, the
  vendor MMIO channel is no longer dropped but served through the
  window. After a failed bind or an unbind, a reset of the USB device
  alone does not bind the interface again: reconnect the device, or
  reset it and then check the interface (`TESTING.md`, "Unbind, unplug
  and unload": by its current path, its `driver` link, a bind only if it
  has none, then a completed discovery). The fixes that drop 7's
  `KNOWN-ISSUES.md` planned for the next drop, or after it, but for the
  four fixed here, are planned for a later drop.
- New known issues, found by reading the code and not seen on a device
  (KUnit, with the USB transfers stubbed, shows the first one's failures
  when they are injected); their fixes are planned for the next drop. On
  an OBMF-ICP device whose interface has an Interrupt IN endpoint that
  the driver reads, a failure on that endpoint stops the device's
  OBMF-ICP interface and all its functions (Medium): when the host
  controller refuses the endpoint's first transfer (error -28, for
  example from an EHCI controller with no periodic bandwidth left) the
  bind or the OBMF-ICP interface's resume fails, and ten counted errors
  on the endpoint (failed attempts to clear a halt among them), each
  within 10 s of the one before and with no good transfer between, fail
  every later request of every function with `EIO` ("transport failed:
  -EIO, device stopped"). LSTP devices and devices without the endpoint
  are not affected. To see whether your device is affected, find its
  OBMF-ICP interface (class ef, subclass 09, protocol 01) and identify
  the USB device it belongs to by its current bus and device number (the
  `busnum` and `devnum` files of the interface's parent directory in
  sysfs); `lsusb -v -s <busnum>:<devnum>` lists that device's
  descriptors (`lsusb -v -d <vid>:<pid>` lists every unit with those
  IDs). In its output take the interface by its number and the alternate
  setting in use (the interface's `bInterfaceNumber` file, in
  hexadecimal, and its `bAlternateSetting` file), and in that alternate
  setting the first endpoint with "Transfer Type Interrupt" and an IN
  address, and the interface's OBMF-ICP functional descriptor. The
  driver reads that endpoint when the descriptor gives a
  wMaxRdInterruptSize that is not 0 and fits what the endpoint moves in
  one service interval; where `lsusb` does not decode that descriptor,
  take the field from its raw bytes or from the device's documentation.
  A bind line "not read" (`TESTING.md`, "The bind log") shows that it is
  not read; absence of such a line proves nothing, since a bind that
  fails before that check prints none. Leaving the endpoint unread does
  not by itself fail the bind; another step of the bind can still fail
  it. If the driver reads one, tell us: a device descriptor without the
  Interrupt IN endpoint, with its wMaxRdInterruptSize 0 as OBMF-ICP over
  USB 1.0, 5.2 asks, avoids the issue, since the driver then reads no
  interrupt endpoint (whether the device then sends its GPIO Interrupt
  Notify on the bulk endpoints depends on its firmware, so check that
  path); where the host controller refuses the endpoint (a failed bind
  with error -28), connecting the device to another host controller, or
  disconnecting other interrupt or isochronous devices from the same
  controller, may let the device bind; after "transport failed" or a
  failed bind, reconnect the device, or reset it and then check the
  interface (`TESTING.md`, "Unbind, unplug and unload": by its current
  path, its `driver` link, a bind only if it has none, then a completed
  discovery; `<interface>` is the name in the driver's log lines, such
  as `1-1:1.0` in "obmf 1-1:1.0: transport failed: ..."): a reset alone
  does not bind an interface the driver released or never bound, and the
  device does not see a bind without the reset. Four Low ones: a device
  that stalls a receive endpoint as the host starts reading, with the
  start delayed, can fail the bind or the OBMF-ICP interface's resume
  when the start's Interrupt IN transfer is refused (a bulk IN start
  does not fail them), or have one message lost or repeated (for bulk
  IN, in every earlier drop too); a GPIO request other than an Interrupt
  Notify or an Interrupt Notify Datagram on the Interrupt IN endpoint is
  not counted in `int_in_unexpected` and gets no "unexpected request on
  interrupt in" line (it is otherwise handled as on bulk IN); the line
  of a device MMIO write says "acknowledged" before the answer is
  attempted, and stays when the answer fails (an "answer not sent" line
  may follow, rate-limited and not when the device went, and can belong
  to another answer on the same channel; neither line proves what the
  device received; not with LSTP devices); and on a device whose MMIO
  transaction limit for a direction is below 8 bytes, the window cuts a
  longer call into pieces of the limit from the call's address, which
  can split an aligned register (with a limit of 3, 5, 6 or 7 bytes, or
  of 2 or 4 bytes and a call that does not start on a multiple of it;
  from 4 GiB on the limit is the Long transactions' own, which can be
  smaller, and the Long pieces of a call that crosses 4 GiB start at 4
  GiB; a split can still return Success): read and write such a device's
  registers one register per call, at its address and width, and only
  where its full width fits both the rest of the window and the
  direction's limit at that device address, without crossing 4 GiB; do
  not use the window for an access that must be made at a width the
  limit cannot carry. `KNOWN-ISSUES.md` has each.
- A new known issue of the tests only, present in drops 2 to 7 too
  (Low): a KUnit case of the host suite that waits, with a bound of the
  guest's time, for an event that must happen can fail, with no driver
  defect, when its QEMU guest runs without KVM on a loaded host and
  stalls. Rerun the suite, or the failing case, on a quiet host or where
  `kunit.py` can use KVM; the KUnit suites in this drop, the host's and
  the gadget function's and MTD driver's, have other checks whose result
  depends on how much guest time passes, and the same applies to them.
  Its fix is planned for the next drop; `KNOWN-ISSUES.md` has it.

The gadget function is drop 7's, validated as `CHANGELOG.md`, "Drop
7", says: confirmation on the target hardware is pending. Please
confirm on your BMC that unbinding the gadget (`echo > UDC`)
completes, that the BMC boots again after a reboot, and that host
traffic resumes after the gadget is bound again.

## What was tested

These modules, built from this tree. Run on this drop's code: our
release test, in three runs, none of them one passing run: with the
1.0.0 layout a first run, in which one KUnit case failed at a timed
poll, a known issue of the tests (`KNOWN-ISSUES.md`), and which was
stopped before its lock debugging run, and a rerun of its KUnit runs
alone, in which none failed; with Errata 1 one run, in which none
failed. This drop's results below name the run each comes from: the host
KUnit suites, the gadget function's and its MTD driver's, the builds,
the install and the build profiles; and the 5 KUnit cases of the LSTP
vendor MMIO channel, in a test build with its out-of-tree switch. No run
on a device. Each result below that names drop 7 or drop 6 was not run
again on this drop's code: the host side differs from theirs by the MMIO
window, the Interrupt IN endpoint and the three other fixes; the gadget
function and its MTD driver do not differ.

- KUnit on x86_64 at Linux v7.3-rc6, this drop: single CPU, the 1.0.0
  counts from the rerun (in the first run one case of the native suites
  failed at a timed poll, a known issue of the tests) and the Errata 1
  counts from its run: the native suites, with the I2C, serial, GPIO and
  SPI drivers, the MMIO window and the memory device host built in, 460
  cases, with the 1.0.0 layout 445 passed and 15 skipped, with Errata 1
  all passed; with LSTP 566 cases, 551 passed and 15 skipped, and all
  passed; the same with KASAN, UBSAN and debug objects, with lock
  debugging and with `FORTIFY_SOURCE`; no kernel report. Among them the
  new cases of the MMIO window, of the Interrupt IN endpoint and of the
  three host fixes of drop 7's known issues: from the same rerun and
  Errata 1 run, 48 with LSTP (42 without), each passed in both layouts,
  none skipped: 22 in `obmf-mmio` and 1 in `obmf-ctrl` for the MMIO
  window; 16 in `obmf-usb`, 2 in `obmf-gpio` and 1 in `obmf-core` for
  the Interrupt IN endpoint and the bulk IN fix; 6 in `obmf-lstp` for
  the late answers, with LSTP only. The 5 cases of the LSTP vendor MMIO
  channel (4 in `obmf-lstp`, 1 in `obmf-lstp-fn`), which an in-tree
  build does not build, ran in a test build of this drop's code (before
  three comment changes) that adds the out-of-tree switch: 571 cases
  with them, 566 without, all passed but the 15 Errata 1 cases that the
  1.0.0 layout skips.
- Builds with `W=1 C=1`, this drop: from the first 1.0.0 run, which
  failed at a KUnit case (above), and from the Errata 1 run: against
  Linux v7.3-rc6 (x86_64, with KASAN and with `FORTIFY_SOURCE`),
  v6.18.34 (x86_64) and the Raspberry Pi 6.12 kernel (arm64, two
  configurations), without and with LSTP, 10 in each layout, 0 warnings;
  the install and the `memdev-host` and `gadget` profiles, each in both
  layouts; the build stop on a kernel without the auxiliary bus.
- Drop 7's result: the fix of the unbind hang in a QEMU guest at
  v7.3-rc6 with KASAN, lock debugging and two CPUs: the gadget
  function on usbip-vudc, read by the memory device host over
  `vhci_hcd` under traffic. With drop 6's gadget function the unbind
  row, the detach row and the row of 40 alternating unbinds and
  detaches each hung in the drain (the last at its first unbind); with
  this one those three and a row with no event passed, no kernel
  report; the USB/IP client retried its reconnect once in the detach
  row and nine times in the alternating row, by reading a USB/IP
  effect.
- Drop 7's and drop 6's results: the memory device host against the
  gadget function and its MTD driver (of drop 7 for the memory device
  and two-channel scenarios; drop 6's for the layout check and the
  channel switch and reset scenarios), both in one QEMU guest at
  v7.3-rc6 with KASAN and lockdep, over `dummy_hcd`, with the 1.0.0
  layout and with Errata 1 on both sides: the memory device scenarios
  (bind, image and new image, read-only access, an image past the end,
  host rebind, link loss and gadget teardown, two gadgets, partitions,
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
- Drop 6's result: the host against a model of a device in the same
  guest: in each layout 13 scenarios (bind, I2C, serial, unplugs,
  rebind, unload, channels the device has off, the layout, and twice
  the model in the other layout: no channel bound), all passed; with
  Errata 1 also 2 on the I2C and serial channels' enable, passed, and
  28 memory device scenarios: 27 passed, and 1 failed by the known
  issue of a read answered across a channel reset (`KNOWN-ISSUES.md`):
  its model answers the channel reset write before it resets (our
  gadget function resets first). No kernel report.
- The gadget function and its MTD driver, this drop, from the 1.0.0
  rerun and the Errata 1 run above: KUnit at Linux v7.3-rc6 with both
  layouts, 95 cases, 84 of them the gadget function's, also run alone (1
  skipped without the MTD driver built in), and in each layout the cases
  of the other layout's rules skipped (with the MTD driver 3 in the
  1.0.0 build, 9 in the Errata 1 build; the gadget function alone 4 in
  the 1.0.0 build, 10 in the Errata 1 build).
- Drop 7's builds: the gadget function built with `W=1 C=1` against
  Linux v7.3-rc6 and v6.18.34 (x86_64) and the Raspberry Pi 6.12 kernel
  (arm64), its MTD driver against the Raspberry Pi 6.12 kernel, 0
  warnings, and the `gadget` profile against Linux v7.3-rc6.
- Drop 6's result, on hardware: the 1.0.0 build on Linux 6.12 (arm64,
  a Raspberry Pi 5) with a development microcontroller board running
  LSTP firmware and then OBMF-ICP firmware: I2C, serial, GPIO reads
  and writes with one output looped to one input, unbinds, a USB reset
  and three cable pulls on each (idle, during I2C reads, with every
  function in use), and on LSTP SPI through spidev, where the LSTP
  firmware's SPI issues of `KNOWN-ISSUES.md` showed as described. No
  hardware run set up or received a GPIO interrupt: GPIO interrupts
  were tested only with emulation, in the KUnit suites, whose fake
  transport plays the device.

No run on Errata 1 hardware is recorded: the Errata 1 build is tested
with KUnit, against our own gadget function and against the model only.

Not tested yet: the MMIO window and the Interrupt IN endpoint on a
device (KUnit runs the MMIO window on the fake message transport that
plays the device, and the Interrupt IN endpoint in the USB driver with
its USB transfers and core calls stubbed, injected failures included);
the memory device host against a device other than our gadget function
and the model; the I2C bus recovery on a device (KUnit runs it on the
fake transport); `obmf/state` and its uevents on a device; a held
channel after a real response timeout on a device; the channel reset of
a memory device channel on a device; the gadget function on a hardware
USB device controller (it has run only on `dummy_hcd`, and on usbip-vudc
in QEMU for the unbind fix); a mixed pair of layouts on hardware; a
build against a kernel header package, and the `TESTING.md` recipes as a
whole (their copy steps were replayed into a clean Linux v7.3-rc6 tree
and checked with the preprocessor only, and the image padding on files);
and, still from drop 5: SPI clients described through a firmware node
(device tree or ACPI), a function driver's unbind while the device does
not answer or answers slowly, on a device (KUnit runs it on the fake
transport), writes to SPI flash, GPIO interrupts on a device, GPIO
consumers described through a firmware node, the report lines on a
device, system sleep and resume on a device, a failed discovery on a
device, the USB transport's error handling on a device (transfer errors,
a real stall, the failure after repeated errors), the per-message bulk
OUT transfers on a device that takes no data or stalls its bulk OUT
endpoint, a transport failure and the serial hang-up on a device, module
autoload, two OBMF-ICP hardware devices on one host, a kernel with KASAN
at run time on a device, a `clock-frequency` that differs from the
channel's speed, and the out-of-tree KUnit build.

`TESTING.md` describes how to repeat these checks on your hardware.

## Documents

| file | what |
|---|---|
| `ARCHITECTURE.md` | the layers, how a channel becomes a device, the request and device request flows, the MMIO window, the memory device host, the gadget function and its MTD driver, the dialect support, lifetime and power management, the counters |
| `REQUIREMENTS.md` | kernel versions, Kconfig and build switches, the register layout, the USB match, what the driver needs from a device (its MMIO channels and Interrupt IN endpoint included), what the gadget function needs from its kernel and its host, how to describe function devices in device tree and ACPI, the interfaces to user space |
| `KNOWN-ISSUES.md` | what is wrong or missing, why, and what closes each item |
| `ASSUMPTIONS.md` | where the specifications leave a point open: the reading this driver takes, the options, what a device needs, and what closes each item |
| `TESTING.md` | KUnit, build and load, what the kernel log shows, I2C, serial, GPIO, SPI, MMIO window and memory device checks, the gadget function and its MTD driver, unbind and unplug, the counters, what to send with a report |
| `CHANGELOG.md` | per drop: what was added, changed and fixed, the known issues closed, opened and changed, and what it was tested on |

The specification sections these documents cite are those of
OBMF-ICP 1.0.0 (and, for the Errata 1 layout, OBMF-ICP 1.0.0 Errata 1
(3 Dec 2026)) and
OBMF-ICP over USB 1.0, and for LSTP devices of LSTP 1.0.

When a report is about a known issue or an assumption, please quote its
number from `KNOWN-ISSUES.md` or `ASSUMPTIONS.md`, and attach what
`TESTING.md` "What to send with a report" lists. Include `obmf/state`
and the interface's `events/` counters.
