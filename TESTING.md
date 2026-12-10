# Testing

How to check the driver on your own machine and device, and what to
send with a report. The commands need root where they show `sudo`.

## KUnit

The unit tests run in a kernel tree with `kunit.py`. They need Linux
v7.3-rc6 or later, because the in-tree build has no compat header.
Copy the core driver, its two headers and the function drivers into
the tree and hook them in. `drivers/usb/misc/obmf/Kconfig` has the
entries of the function drivers too, so only the Makefile lines are
added where each driver lives:

```sh
cd linux
cp -r <drop>/drivers/usb/misc/obmf drivers/usb/misc/
cp <drop>/include/linux/usb/obmf.h <drop>/include/linux/usb/obmf-v100.h \
   include/linux/usb/
cp <drop>/drivers/i2c/busses/i2c-obmf.c drivers/i2c/busses/
cp <drop>/drivers/tty/obmf_tty.c drivers/tty/
cp <drop>/drivers/gpio/gpio-obmf.c drivers/gpio/
cp <drop>/drivers/spi/spi-obmf.c drivers/spi/
echo 'source "drivers/usb/misc/obmf/Kconfig"' >> drivers/usb/misc/Kconfig
echo 'obj-$(CONFIG_USB_OBMF) += obmf/' >> drivers/usb/misc/Makefile
echo 'obj-$(CONFIG_I2C_OBMF) += i2c-obmf.o' >> drivers/i2c/busses/Makefile
echo 'obj-$(CONFIG_OBMF_TTY) += obmf_tty.o' >> drivers/tty/Makefile
echo 'obj-$(CONFIG_GPIO_OBMF) += gpio-obmf.o' >> drivers/gpio/Makefile
echo 'obj-$(CONFIG_SPI_OBMF) += spi-obmf.o' >> drivers/spi/Makefile
```

`.kunitconfig` builds every suite, with the dialect support and LSTP:

```sh
./tools/testing/kunit/kunit.py run --arch=x86_64 \
	--kunitconfig=drivers/usb/misc/obmf/.kunitconfig
```

The native suites alone (a later `--kconfig_add` wins over the
`.kunitconfig`):

```sh
./tools/testing/kunit/kunit.py run --arch=x86_64 \
	--kunitconfig=drivers/usb/misc/obmf/.kunitconfig \
	--kconfig_add CONFIG_OBMF_DIALECTS=n \
	--kconfig_add CONFIG_OBMF_LSTP=n \
	--kconfig_add CONFIG_OBMF_LSTP_KUNIT_TEST=n
```

The suites are `obmf-core`, `obmf-ctrl`, `obmf-bus`, `obmf-report` and
`obmf-usb` (with the Interrupt IN endpoint's cases, which run the USB
driver with its USB transfers and core calls stubbed, injected failures
included); `obmf-i2c`, `obmf-tty`, `obmf-gpio`, `obmf-spi`,
`obmf-memdev-host` and `obmf-mmio`, which run the I2C, serial, GPIO and
SPI drivers, the memory device host and the MMIO window on the fake
message transport that plays the device (the GPIO interrupt cases too:
the fake transport sends the interrupt events a device would);
`obmf-dialect` with the dialect support; `obmf-lstp` and `obmf-lstp-fn`
with LSTP. These are the host's suites only: the gadget function's and
its MTD driver's are in the next section. An in-tree build has no LSTP
vendor MMIO channel (its switch, `OBMF_LSTP_VENDOR_MMIO`, exists only
out of tree), so these commands do not build that channel's cases; this
drop's results for them come from a test build that adds the switch
(`CHANGELOG.md`, drop 8).

Both runs build the 1.0.0 layout, the default. For the Errata 1
(3 Dec 2026) layout add:

```sh
	--kconfig_add CONFIG_USB_OBMF_LAYOUT_1_0_0=n
```

Each layout skips the cases of the other layout's rules: the 1.0.0 build
skips 15 cases marked "Errata 1 layout only", the Errata 1 build none.
For this drop, at Linux v7.3-rc6 on x86_64: with the `.kunitconfig` as
it is, 566 cases, 551 passed and 15 skipped with the 1.0.0 layout, 566
passed with Errata 1; the native suites alone, 460 cases, 445 passed and
15 skipped with the 1.0.0 layout, 460 passed with Errata 1; the 1.0.0
build skips the 15 cases named above. The 1.0.0 counts are from a rerun
of the KUnit runs of our release test: in its first run, stopped early,
one case of the native suites failed at a timed poll, the known issue of
the tests below. The Errata 1 counts are from one run. No kernel report
in any of them. Every test that is not skipped must pass. A case that
fails at a check whose result depends on how much guest time passes,
when QEMU runs the guest without KVM on a loaded host, can be a known
issue of the tests (`KNOWN-ISSUES.md`): rerun it on a quiet host or with
KVM, where it must pass. Some cases make a driver warn or fail a probe
on purpose; on kernels that can suppress a warning during a test the log
does not show them, on older ones it does, and only the results count.
The test drivers bind only devices the tests create. The serial cases
that check the kernel log read it from the console tracepoint, which the
`.kunitconfig` enables with `CONFIG_FTRACE=y`; on a kernel without
tracepoints or printk they are skipped.

The KUnit build is for test kernels only: do not load a kernel or
module built with the KUnit cases on a system that drives real
devices.

Out of tree, `make OBMF_KUNIT_TEST=y` against a kernel with
`CONFIG_KUNIT` and `CONFIG_DTC` builds the core suites into
`obmf.ko`, and loading the module runs them; the `obmf-i2c`,
`obmf-tty`, `obmf-gpio`, `obmf-spi`, `obmf-memdev-host` and
`obmf-mmio` suites and the LSTP cases of those drivers need them built
in, so they are
not part of it. That path has not been run yet.

## KUnit: the gadget function and its MTD driver

The gadget function's and the MTD driver's suites run in a kernel tree
with `kunit.py`, like the host's; the out-of-tree build has no switch
for them. Copy the device sources and the two shared headers into the
tree and hook them in:

```sh
cd linux
cp <drop>/include/linux/usb/obmf.h <drop>/include/linux/usb/obmf-v100.h \
   include/linux/usb/
cp <drop>/drivers/usb/gadget/Kconfig.obmf drivers/usb/gadget/
cp <drop>/drivers/usb/gadget/function/f_obmf.c \
   <drop>/drivers/usb/gadget/function/u_obmf.h drivers/usb/gadget/function/
cp -r <drop>/drivers/usb/gadget/function/tests drivers/usb/gadget/function/
cp <drop>/drivers/mtd/devices/Kconfig.obmf <drop>/drivers/mtd/devices/mtd_obmf.c \
   drivers/mtd/devices/
cp -r <drop>/drivers/mtd/devices/tests drivers/mtd/devices/
echo 'usb_f_obmf-y := f_obmf.o' >> drivers/usb/gadget/function/Makefile
echo 'obj-$(CONFIG_USB_F_OBMF) += usb_f_obmf.o' >> drivers/usb/gadget/function/Makefile
echo 'obj-$(CONFIG_MTD_OBMF) += mtd_obmf.o' >> drivers/mtd/devices/Makefile
```

and add `source "drivers/usb/gadget/Kconfig.obmf"` to
`drivers/usb/gadget/Kconfig` before its `legacy/Kconfig` line, and
`source "drivers/mtd/devices/Kconfig.obmf"` at the end of
`drivers/mtd/devices/Kconfig`, inside its menu. Then:

```sh
./tools/testing/kunit/kunit.py run --arch=x86_64 \
	--kunitconfig=drivers/mtd/devices/tests/.kunitconfig \
	--kernel_args panic_on_warn=1
```

runs both suites, `usb_f_obmf` and `mtd_obmf`;
`drivers/usb/gadget/function/tests/.kunitconfig` runs the gadget
function's alone, where one case, which needs the MTD driver built in,
is skipped. Both `.kunitconfig` files turn on spinlock debugging. Add
`--kconfig_add CONFIG_MTD_PARTITIONED_MASTER=y` for that option, and
`--kconfig_add CONFIG_USB_F_OBMF_LAYOUT_1_0_0=n` for the Errata 1 (3 Dec
2026) layout. Each layout skips the gadget function's cases of the other
layout's rules ("the 1.0.0 layout's rule": 9 cases in the Errata 1
build; "the Errata 1 layout's rule": 3 in the 1.0.0 build). Every other
test must pass. A case that fails at a check whose result depends on how
much guest time passes, when QEMU runs the guest without KVM on a loaded
host, can be a known issue of the tests (`KNOWN-ISSUES.md`): rerun it on
a quiet host or with KVM, where it must pass. The suites need no USB
device controller: they drive the function on fake endpoints and the MTD
driver on a fake auxiliary device. They run at Linux v7.3-rc6 as they
are. At 6.18, add `ccflags-y += -include <path>/compat/obmf-compat.h` to
both directories' `Makefile`, and `-DOBMF_KBUILD_CONFIGFS_OPS_NONCONST`
to the gadget function's: before 6.19 a configfs item type takes its
item operations as non-const.

This drop's results, from the rerun of the KUnit runs of our release
test with the 1.0.0 layout and from its Errata 1 run, on the gadget
function's and the MTD driver's sources, which this drop has unchanged
from drop 7: at Linux v7.3-rc6 on x86_64, single CPU, without KASAN or
lockdep (spinlock debugging on), with `panic_on_warn`: the gadget
function's suite alone 84 cases, 80 passed and 4 skipped with the 1.0.0
layout, 74 passed and 10 skipped with Errata 1; no kernel report. The
two suites together, in the same configuration: 95 cases, 92 passed and
3 skipped with the 1.0.0 layout, 86 passed and 9 skipped with Errata 1,
with `CONFIG_MTD_PARTITIONED_MASTER` off and on; no kernel report.

In drop 7's runs, the gadget function's suite on 4 CPUs with KASAN and
lockdep: the 1.0.0 layout had one test failure in each run (2 runs, 79
passed, 4 skipped, 1 failed: `f_obmf_test_reset_at_udc`, a check in the
test itself, its fix planned for a later drop), with no kernel reports;
Errata 1 skips that test (1 run, 74 passed, 10 skipped). Two cases of
the same suite, `f_obmf_test_in_cancel_refill` (new in drop 7) and
`f_obmf_test_out_held`, can fail falsely under a schedule no run has
shown, more likely with preemption or several CPUs: each clears an
injected refusal of a receive request before it stops the function's
retry work, which can queue that request in between; a failure of the
test only, whose fix is planned for a later drop.

## Build and load

The memory device modules, `obmf_memdev_host.ko` and `mtd_obmf.ko`, are
for a bench BMC only (`README.md`, "Memory device: bench BMC only"):
build without them, as below, and in a kernel tree leave
`CONFIG_USB_OBMF_MEMDEV_HOST` and `CONFIG_MTD_OBMF` unset. Without these
switches `make` builds each where the kernel has MTD, `modules_install`
installs it with the rest, and once installed it loads by itself when
its device is added.

On a board that ran an earlier drop, upgrade first: before a module of
this drop loads, before the device is connected and before a driver is
bound again, with the host and the device disconnected. An old memory
device driver still loaded, or built into the running kernel, binds a
channel that comes up by itself, with no load and no installed file.
Name the release and the root the modules go to, and use the same two
in each step: for an install on the running board itself, for its own
kernel, `$(uname -r)` and `/`; for another kernel, its build
directory's `include/config/kernel.release` and the staging root of its
image, given to the install as `INSTALL_MOD_PATH` (without it
`modules_install` installs under the build host's own `/lib/modules`):

1. Delete the copies an earlier build installed under that root and
   release: `modules_install` leaves them in place. Remove each file
   the `find` prints (`sudo rm <file>`); it prints nothing once they
   are gone, or where the root has no directory for that release. It
   lists at least the files `depmod` finds: it follows links, the
   release directory's own too, but not its `build` and `source` links.
   If it prints `find failed:
   stop`, stop: the list is not complete.
2. After the install, or after the deletion where you install nothing,
   run `depmod` for that root and release: `modules_install` skips it,
   and still succeeds, where the host has no `depmod` or the build no
   `System.map`. Rebuild that release's initramfs where it held the old
   copies.
3. Check the running kernel, not its files. Where the upgrade replaced
   the kernel or image of a release that is running, `uname -r` names
   the old build as well as the new one: reboot into the replacement
   first, and check that it is the one running (`uname -v` prints its
   build's version). Then `uname -r` is that release, and the last line
   below prints `neither registered`: neither driver is registered on
   the auxiliary bus, where each is listed under its module name, with
   or without a device, from its load, or from boot when built in. Any
   other output, or none, holds the connection until that line is
   printed. The check prints no name: a name the `/proc/modules` line
   prints is loaded; unload it (`sudo modprobe -r obmf_memdev_host`)
   and check again. One registered that `/proc/modules` does not list
   is built in, and one that does not unload stays: both stay until
   the board boots a kernel or image without it. Boot that and check
   again, before the device is connected.

A board that runs a read-only or managed image is upgraded by
replacing that image with one built without the old copies; reboot
into it and check its running kernel as step 3 says.

On the running board, for its own kernel (`/`, `$(uname -r)`):

```sh
make OBMF_MEMDEV_HOST=n OBMF_GADGET_MTD=n
D=/lib/modules/$(uname -r)
[ ! -e "$D" ] || find -L "$D" \( -path "$D/build" -o -path "$D/source" \) \
     -prune -o \( -name 'obmf_memdev_host.ko*' -o -name 'mtd_obmf.ko*' \) \
     -print || echo 'find failed: stop'
sudo make modules_install # optional: "insmod" below needs no install
sudo depmod $(uname -r)
```

For another kernel, into the staging root of its image (`ARCH` and
`CROSS_COMPILE` for a cross build only):

```sh
make OBMF_MEMDEV_HOST=n OBMF_GADGET_MTD=n KDIR=<kernel build directory> \
     ARCH=<arch> CROSS_COMPILE=<prefix>
cat <kernel build directory>/include/config/kernel.release # <release>
D=<root>/lib/modules/<release>
[ ! -e "$D" ] || find -L "$D" \( -path "$D/build" -o -path "$D/source" \) \
     -prune -o \( -name 'obmf_memdev_host.ko*' -o -name 'mtd_obmf.ko*' \) \
     -print || echo 'find failed: stop'
make KDIR=<kernel build directory> ARCH=<arch> CROSS_COMPILE=<prefix> \
     INSTALL_MOD_PATH=<root> modules_install
depmod -b <root> <release>
```

On each side's running kernel, before the device is connected:

```sh
uname -r # <release>
grep -E '^(obmf_memdev_host|mtd_obmf) ' /proc/modules
A=/sys/bus/auxiliary/drivers
[ -r "$A" ] && [ -x "$A" ] && [ ! -e "$A/obmf_memdev_host" ] &&
[ ! -e "$A/mtd_obmf" ] && echo 'neither registered'
```

Other builds:

```sh
make OBMF_MEMDEV_HOST=n OBMF_GADGET_MTD=n OBMF_LSTP=y OBMF_DEBUG=y # with LSTP, with debug messages
cat modules.order # what this build made, which modules_install installs
```

After a build with `KDIR=`, give every later `make` in this directory
the same `KDIR=` (`make KDIR=<kernel build directory> clean`, and the
install above, with its `INSTALL_MOD_PATH`): without it `make` takes
the running kernel's tree, and `modules_install` installs under that
kernel's release.

`gpio-obmf.ko` is built only against a kernel with
`CONFIG_GPIOLIB_IRQCHIP`, `spi-obmf.ko` only against one with
`CONFIG_SPI_MASTER`, `obmf_memdev_host.ko` only against one with
`CONFIG_MTD`; `obmf_mmio.ko` is built with `obmf.ko`
(`OBMF_MMIO=n` leaves it out). Against a kernel with configfs gadgets
(`CONFIG_USB_CONFIGFS`) the gadget function, `usb_f_obmf.ko`, is built
too, and with `CONFIG_MTD` its `mtd_obmf.ko` (see "The gadget
function"); the host does not load them. The kernel must be configured
as `REQUIREMENTS.md` says.

Two cases need a switch on the `make` line:

- The gadget function includes a header of the kernel's source tree,
  `drivers/usb/gadget/configfs.h`, which a kernel header package can
  lack (`KNOWN-ISSUES.md`). Against such
  headers, on a kernel with `CONFIG_USB_CONFIGFS`, build the host
  modules only:

  ```sh
  make OBMF_GADGET=n OBMF_GADGET_MTD=n OBMF_MEMDEV_HOST=n
  ```

  and build the device modules against the configured source and
  build tree of the device's kernel (`make OBMF_PROFILE=gadget
  OBMF_GADGET_MTD=n KDIR=<that tree>`).
- The out-of-tree build queues `obmf.ko`, `i2c-obmf.ko` and
  `obmf_tty.ko` whatever the kernel has (`KNOWN-ISSUES.md`): on
  a kernel without `CONFIG_USB` build the device side only, `make
  OBMF_PROFILE=gadget OBMF_GADGET_MTD=n`; without `CONFIG_I2C` add
  `OBMF_I2C=n`, without `CONFIG_TTY` add `OBMF_TTY=n`.

Build `obmf.ko` and this tree's function drivers in one build and
install them together; rebuild a function driver kept outside this tree
against this tree's `include/linux/usb/obmf.h`. A function module built
from an earlier drop is not supported: the structures it shares with
`obmf.ko` change between drops, and such a module can load and misread
its channel's description.

Mark the log and load the modules, core first. `insmod` loads no
dependency: where the kernel has I2C or MTD as modules
(`CONFIG_I2C=m`, `CONFIG_MTD=m`), load them first, or install the
modules on the running board, built for its own kernel, as above
(`sudo make modules_install`, then `sudo depmod $(uname -r)`) and
load each with `modprobe` by its name instead (`sudo
modprobe obmf`, `i2c-obmf`, ...), which loads what it depends on.
Where an I2C channel shares its bus with another controller, make the
checks of "I2C" first: the adapter can reach its bus as it registers.
The memory device host is loaded in "Memory device host", after its
checks, not here:

```sh
echo "obmf-start $(date -Is)" | sudo tee /dev/kmsg
sudo modprobe -a i2c-core mtd       # only those the kernel has as modules
sudo insmod obmf.ko
sudo insmod i2c-obmf.ko
sudo insmod obmf_tty.ko
sudo insmod gpio-obmf.ko
sudo insmod spi-obmf.ko             # or with auto_bind_spidev=1: "SPI"
sudo insmod obmf_mmio.ko            # the MMIO window: "MMIO window"
```

The device can be plugged in before or after. The modules are out of
tree and unsigned, so the first load taints the kernel; record
`/proc/sys/kernel/tainted` for a report.

## The bind log

After discovery, `obmf` logs one line per device at info level: the
protocol and its version, the device name, and each channel with its
kind, number and name. A channel that no function driver in this drop
serves (IPMI, for example) is marked `(no driver)`. A line that would
grow too long ends in `and <n> more`. An OBMF-ICP device:

```text
obmf 1-1:1.2: OBMF-ICP 1.0 device 'MyDevice' (layout 1.0.0): I2C ch1 'I2C', serial ch2 'UART', GPIO ch3 'GPIO'
```

An LSTP device:

```text
obmf 1-1:1.2: LSTP 1 device 'MyDevice': SPI ch1 'spi', I2C ch2 'I2C', GPIO ch3 'gpio', IPMI ch4 'SSIF' (no driver), serial ch5 'UART'
```

On a good bind nothing else from `obmf` appears at the default log
level, except a `channel <n>: ... ignored` warning for each channel
the driver refuses (see the table below).

The details are debug messages. On a kernel with
`CONFIG_DYNAMIC_DEBUG`, switch them on at load time with
`sudo insmod obmf.ko dyndbg=+p`, or later, before the device is
plugged in, with:

```sh
echo 'module obmf +p' | sudo tee /sys/kernel/debug/dynamic_debug/control
```
 On other kernels, build with
`OBMF_DEBUG=y`. A good OBMF-ICP bind then shows one line per channel
and one for the device:

```text
obmf 1-1:1.2: MMIO read responses: 2-byte head, then data
obmf 1-1:1.2: channel 1: type 0x4 role 0 name 'I2C' status 0x21 control 0x1 limits 504/504 config 2
obmf 1-1:1.2: channel 2: type 0x3 role 0 name 'UART' status 0x21 control 0x1 limits 504/504 config 7
obmf 1-1:1.2: OBMF-ICP 1.0 device 1234:0001 'MyDevice', 2 channels
```

The first line says which channel 0 read response layout the device
uses: the two-byte transaction head before the data, or data only.
An LSTP device shows:

```text
obmf 1-1:1.2: channel 1: LSTP type 0x3 name 'I2C' limits 509/512 config 11
obmf 1-1:1.2: channel 2: LSTP type 0x4 name 'UART' limits 511/511 config 15
obmf 1-1:1.2: LSTP 1 device 'MyDevice', 2 channels
```

LSTP type 0x3 is I2C, 0x4 is UART and 0x2 is GPIO. A GPIO pin the
LSTP configuration marks as an LED is a hole in the chip, and a
channel of LEDs only gets no chip; either way a debug line says
`channel <n>: <m> LED lines left out`.

Messages that point to a problem:

| message | meaning |
|---|---|
| `no OBMF-ICP functional descriptor`, `unsupported OBMF-ICP version`, `transfer sizes ... too small`, `no bulk endpoints` | the interface was refused; nothing binds |
| `discovery failed (layout <layout>): <errno>` (on an LSTP device `discovery failed: <errno>`), `channel 0 changed during discovery` | channel 0 could not be read; nothing binds, and the driver releases the interface (a replug, or a reset of the USB device and then the interface check of "Unbind, unplug and unload", tries again; a bind without the reset is not seen by the device, `KNOWN-ISSUES.md`; the interface's counters go with it, so keep this line). With the debug messages on, a reply of neither layout first logs `channel 0: <n> bytes, <m> or <m+2> expected` |
| `device busy` | an LSTP device stayed busy during discovery; nothing binds |
| `channel <n>: not enabled, ignored`, `channel <n>: configuration not valid, ignored`, `channel <n>: not enabled, configuration not valid, ignored` | the device left that channel disabled or without a valid configuration (set both in its manufacturing configuration); the others bind |
| `channel <n>: ... ignored` (other reasons) | one channel's header was refused; the others bind |
| `<n> more configuration warnings not logged` | a bind logs its first ten configuration warnings (the `ignored` lines above and below, a node that does not fit, a function device not added); this line counts the rest |
| `channel <n>: health <h>, error indicator <e>` | at bind the channel reported HEALTH_STATUS 3 (not ready) or 15 (channel error), or set its error indicator; it binds anyway |
| `no device name, label ...`, `no channel name, label ...` | the device left a name empty; harmless |
| `transport failed: <errno>, device stopped` | repeated USB errors; replug the USB device, or reset it and then check the interface as "Unbind, unplug and unload" says: by its current path, its `driver` link, a bind only if it has none, then a completed discovery (a reset alone does not bind an interface the driver released or never bound); an unbind and bind without the reset can take a response the device still owed the old binding, see `KNOWN-ISSUES.md`. An open tty is hung up, and opening it fails with `EIO` until the interface is bound again |
| `bulk in stalled`, `bulk out stalled` | the device stalled an endpoint; the driver clears the halt and goes on. On the OUT endpoint the request that met the stall fails, and so do the messages queued behind it and those sent until the halt is cleared (`EPIPE`, on I2C and SPI `EIO`; a serial port drops their characters, `dropped <n> bytes: -EPIPE`, see `KNOWN-ISSUES.md`) |
| `bulk in clear halt failed: <errno>`, `bulk out clear halt failed: <errno>` | clearing the halt failed; the driver tries again after 250 ms, and ten failures in a row end in `transport failed`. Until an OUT clear succeeds every send fails with `EPIPE` |
| `interrupt in stalled`, `interrupt in clear halt failed: <errno>`, `interrupt in overflow: more than <n> bytes` | the device's Interrupt IN endpoint, read on an OBMF-ICP device that has one (`REQUIREMENTS.md`): a stall is cleared as on bulk IN, and the driver goes on; ten errors of the endpoint, each within 10 s of the one before and with no good transfer between, end in `transport failed` |
| `interrupt in endpoint with wMaxRdInterruptSize 0, not read`, `wMaxRdInterruptSize <n> over the interrupt in endpoint's <m> bytes, not read`, `wMaxRdInterruptSize <n> without an interrupt in endpoint` | at probe, the Interrupt IN endpoint and wMaxRdInterruptSize of the functional descriptor do not agree (OBMF-ICP over USB 1.0, 5.2): the endpoint is not read, which does not by itself prevent the bind (a later step of the bind can still fail it); GPIO interrupts it sends on that endpoint do not arrive. The driver looks only at the first Interrupt IN endpoint of the interface's alternate setting in use, and a bind that fails before this check prints none of these lines: their absence does not show that the endpoint is read (`KNOWN-ISSUES.md` says how to check a device) |
| `channel <n>: response on interrupt in, dropped` | the device sent a response on the Interrupt IN endpoint, which carries notifications only (OBMF-ICP over USB 1.0, 6); the request it may answer times out unless a valid answer comes on bulk IN |
| `channel <n>: unexpected request on interrupt in, delivered` | the device sent on the Interrupt IN endpoint a request of a channel that is neither GPIO nor I3C, or an I3C request other than an event; it is handled as one from bulk IN |
| `no response during unbind, device stopped` | the device stopped answering during an unbind of the USB interface |
| `channel <n>: no response in <ms> ms` | a request timed out; its function driver got `ETIMEDOUT`. A timeout status from the device (0x02, or 0x40 on I2C, I3C and serial channels) is not logged and gives the function driver `ETIME`; I2C clients, GPIO users, SPI clients and a serial break see `ETIMEDOUT` for both. On a serial port every request waits the same, the default timeout (1 s) plus twice its characters' time on the wire. After a timeout the channel is held: nothing else is sent on it until the late response comes, which is counted in `rx_late` and answers only the request that timed out, or until a transport failure, a stop of the device, an unbind of the interface or an unplug ends the hold; no timer ends it. A request on the held channel waits up to its own timeout, then fails with `EBUSY`, nothing sent, counted in the channel's `held_refused`; the first refusal of each held period logs `channel <n>: reply owed, request refused` |
| `channel <n>: device error <status>` | the device failed a request with a status that says it could not do it (invalid, permanent error, unknown channel, or a code this driver does not know); the statuses a function driver acts on (busy, timeout, NACK) print nothing |
| `channel <n>: bad response, <len> bytes`, `channel <n>: bad response` | a reply that does not fit its request |
| `malformed message: short, ...`, `malformed message: size over the transfer, ...`, `malformed message: trailing bytes, ...`, `message for unknown channel <n>`, `channel <n>: bad device request, ...` | a message from the device the driver could not take |
| `channel <n>: answer not sent: <errno>` | the answer to a device request failed to go out; a send that timed out or stalled may still have reached the device |
| `channel <n>: device request queue full, request refused` | a device request found no free record, as when the device sent requests faster than the host answered them or a record could not be allocated: the host dropped it and owes it the default answer, which it tries once no request is queued on the channel and a channel reset discards (a serial write gets a NACK of count 0, so the device can send it again; a GPIO Interrupt Notify gets success and is dropped, so a device that receives that answer does not send the interrupt again: see `KNOWN-ISSUES.md`, "a GPIO Interrupt Notify that meets a full device-request queue is answered success and dropped"); `request dropped` for one that needs no answer. `dreq_max_depth` (see "Counters") shows how close a channel came |
| `channel <n>: request not answered`, `channel <n>: device request kept at unbind` | a function driver left a device request unanswered; the core sent the default answer |
| `dropped <n> bytes: <errno>` | the device answered a serial write with an error status other than busy or a timeout, or with a malformed answer, or the write failed in the transport (`-EPIPE` after a bulk OUT stall, `-ENOMEM`); those characters are not sent again; they count in the port's `tx_dropped` (see "Counters") |
| `transmit stalled: <reason>, <n> characters waiting` | for 5 s the device has refused (`refused`), answered busy (`busy`), answered with a timeout status (`timeout status`) or not answered (`no answer`) the next serial write; one line per stall; the characters stay and go out once the device takes them. A port held off by flow control (CTS) for 5 s gets the same line |
| `<n> characters not sent at close, discarded` | the last close found characters the device had not taken; with a write in flight, the line comes once it is answered or times out |
| `line speed 0`, `configuration data too short`, `request limit <n> too small` | a serial channel's configuration or limits were refused; it has no tty |
| `unsupported line <d><p><s>, using 8N1` | a serial channel's data bits, parity or stop bits are out of range; the tty runs at 8N1 |
| `configuration data too short`, `GPIO_COUNT <n> above 4096`, `configuration data too short for <n> lines`, `GPIO_INDEX <i> listed twice`, `channel limits <req>/<resp> too small` | a GPIO channel's configuration or limits were refused; it has no GPIO chip |
| `<n> lines out of range, left out` | that many GPIO lines had a direction, default output, drive or bias out of range; they are holes in the chip, the others work |
| `cannot set line <n>: <errno>`, `cannot set lines: <errno>` | a GPIO Set failed; the driver keeps the values set before for the lines of the message that failed and of those after it, which a device that applied part of that message may no longer have on its pins (see "GPIO") |
| `cannot configure the interrupt of line <n>: <errno>` | a GPIO line's interrupt configuration (a trigger, or turning it off) failed: the device refused it, did not answer in time or answered in a form the host does not take (`EPROTO`), or it was not sent (`EBUSY`, a held channel); what the line does next depends on which (see "GPIO") |
| `channel <n>: node <name> ignored` | a child node with the channel's `reg` has another name than its channel kind's: `i2c`, `serial`, `gpio`, `spi`, `memdev` or `mmio` |
| `unsupported LSTP version <n>` | the LSTP device is not version 1; nothing binds |
| `channel <n>: short config (<n>), ignored`, `channel <n>: over budget, ignored` | an LSTP channel's configuration was too short, or its slices too many; the others bind |
| `channel <n>: <k> SPI devices, 2 used` | an LSTP SPI channel lists more chip selects than an LSTP command can name; the controller gets the first two |

An error is printed by name (`-EPROTO`), or as a number (`-71`) on a
kernel built without `CONFIG_SYMBOLIC_ERRNAME`. Each line is rate
limited and also counted; see "Counters". During discovery the
response and message lines stay quiet: a reply left from an earlier
binding is expected there, and discovery runs its pass again.

Then the devices:

```sh
IF=$(ls /sys/bus/usb/drivers/obmf | grep ':'); echo "IF=$IF"
cat /sys/bus/usb/devices/$IF/obmf/name
ls /sys/bus/auxiliary/devices/
grep . /sys/bus/auxiliary/devices/obmf.*/channel \
	/sys/bus/auxiliary/devices/obmf.*/name
ls -l /sys/bus/auxiliary/devices/obmf.*/driver
```

With more than one bound interface, set `IF` to the one under test.

On an OBMF-ICP device the bind line names, after the device name, the
register layout the driver was built for: `(layout 1.0.0)`, the
default, or `(layout errata1)` for a build for Errata 1 (3 Dec 2026),
with `OBMF_LAYOUT_1_0_0=n`. A failed discovery names it too,
`discovery failed (layout <layout>): <errno>`, and `modinfo -F layout
obmf.ko` prints the word of a built module. An LSTP device's lines
name no layout. Nothing on the wire tells the two layouts apart: when
a device binds no channel, or a channel it does not have, check the
word first (`README.md` says what a device of the other layout shows).

`discovery: late response, retrying`, a warning, means that a read of
channel 0 during discovery got no answer in time and the answer came
during one more wait: discovery runs once more and the bind goes on.
Without that answer the bind fails with `discovery failed (layout
<layout>): -ETIMEDOUT`.

A device request that comes before discovery has read the channel
table (data waiting on a serial channel, for example) is kept, one
per channel, and answered once the table is read, as on a channel no
driver serves: serial data gets the NACK of no characters taken,
which the device may send again, and a GPIO Interrupt Notify gets
success; a GPIO Interrupt Notify Datagram kept this way, and on an
LSTP device any GPIO interrupt, needs no answer and is dropped,
counted in the channel's `rx_dropped`. The interface's `rx_early` counts
them (see "Counters"); after a bind of such a device it may be above
0, and nothing is logged. A bind that fails answers none of them, and
says so once:

```text
obmf 1-1:1.2: 1 device requests not answered: reset the device
```

The count is taken when the bind fails: a GPIO Interrupt Notify Datagram
among them (on an LSTP device, any GPIO interrupt) waits for nothing,
and a request that comes after the line is not counted. The device then
waits for those answers until the USB device is reset or replugged; an
unbind and bind of the interface do not end it. To bind the interface
again, replug the USB device, or reset it and then check the interface
as "Unbind, unplug and unload" says (a bind only if it has no driver): a
reset alone does not bind the interface again.

After a request on channel 0 gets no response, channel 0 is held as
any channel is (see `no response in` above). Until the response
comes, no channel can be switched on, off or reset: a memory device
channel's switch fails (`not switched on: -EBUSY`, see "Memory device
host"), and the first refused request logs `channel 0: reply owed,
request refused`.

On a channel the host switches (the memory device channel, see "Memory
device host"), an answer the host could not send (`channel <n>: answer
not sent: <errno>`) is followed by a reset of that channel alone. The
other channels go on. Answers lost while a reset is already due make one
reset, and a reset logs one of these lines, rate-limited per line for
all devices:

```text
obmf 1-1:1.2: channel 1: reset: 0 device requests discarded
obmf 1-1:1.2: channel 1: reset failed: -ETIMEDOUT
```

The number is the device requests read on the channel and not yet
answered, which the reset drops; the device must drop them too, before
it answers the reset write (`ASSUMPTIONS.md`). The channel's
`reset_discarded` adds them up at each reset, a failed one and one a
suspend ended (which logs no line) included; requests that came between
the lost answer and the device's answer to the reset write are dropped
too, counted in `reset_dropped`, not in the line. The channel's
`channel_resets` counts the resets that succeeded, and
`events/channel_reset` and `events/channel_reset_failed` count the
resets reported, also those the rate limit kept out of the log. After a
failed reset the channel is served as it is. Once the interface is
live, or suspended, a lost answer on such a channel makes a reset of it
due, one at a time: an answer lost while one is due is covered by that
one, a reset due at a suspend runs after the resume, and none runs once
the device is stopped or gone; one lost while the host binds is
followed by none (`KNOWN-ISSUES.md`). On an LSTP device, and
on a channel the host does not switch, a lost answer resets nothing:
the device may wait for it until the USB device is reset or replugged.

The reset line says that the reset ran, not that the memory device's
reads are right again. A device that answers the CHANNEL_RESET write
before it drops the channel's old requests can have one of them answered
after the reset, and each later read of the same size then gets the data
of the read before it (`KNOWN-ISSUES.md`). That can start at the reset
itself, before the reset line is logged, and the lines are rate-limited.
With firmware whose order is not known, or known to answer the write
first, take the channel's first lost answer as the start: from a
`channel <n>: answer not sent` on, or a rise of the interface's
`events/answer_not_sent`, `events/channel_reset` or
`events/channel_reset_failed` (they count every one, also those kept out
of the log, but for the whole interface, not per channel), do not trust
a memory device read the channel served; where the log does not name the
channel, take every memory device channel of the interface as affected.
Neither the reset line, its absence nor `obmf/state` reading `live`
shows that the bytes are right. Before trusting the reads again, reset
or replug the USB device, commit the image again, and check the bytes
the device reads. A failed reset needs the same.

The interface's `obmf/state` says whether the device needs a reset of
the USB device to work again:

```sh
cat /sys/bus/usb/devices/$IF/obmf/state           # live
udevadm monitor --kernel --property --subsystem-match=usb
```

It reads `live` on a working device, also while discovery runs, and
should stay `live` through every check of this document. It reads
`needs_reset` while one of these holds, each with its line in the log:
the device was stopped (`transport failed: <errno>, device stopped`);
channel 0 is held and a request was refused for it (`channel 0: reply
owed, request refused`); or a channel reset failed (`channel <n>: reset
failed: <errno>`). A held channel 0 ends when its response comes, and a
failed channel reset when a later reset of that channel succeeds or an
answer is sent on it; the file then reads `live` again unless another
cause still holds. A stopped device ends only when the interface is
bound again. A change of the value wakes `poll()` on the file and sends
a uevent with `ACTION=change` and `OBMF_STATE=live` or
`OBMF_STATE=needs_reset` on the interface, which `udevadm monitor` above
shows. The notice is best effort: the driver samples the value when its
work runs, and notifies it only if it differs from the last one it
notified, so a state that comes and goes before then (a channel 0
refusal whose late response follows at once) sends nothing, nor does a
new cause while the file stays `needs_reset`; a uevent that cannot be
sent is not sent again, and its value counts as notified. Read the file
when you start to watch, after each wake or uevent, and at intervals if
you take uevents only: the file says what holds now. The log has a line
at each event that sets a cause (some rate limited), which can come
again while the cause holds (a channel reset that fails again logs
again), and none when it ends: the lines say what happened, not whether
it still holds. The file and its uevents go with the interface's unbind
and come back after the next bind. The driver never resets the USB
device itself; reset it or replug it. A device whose configuration
cannot be read is released instead: the interface's unbind uevent, after
a `discovery failed` line.

I2C bus recovery logs lines of its own: see "I2C".

The build for Errata 1 switches a memory device channel with an apply
(see "Memory device host"), and logs these lines; the build for 1.0.0
logs none of them:

| message | meaning |
|---|---|
| `channel <n>: switch deferred, other party's change` | another party's configuration change was pending on the device, so the host wrote nothing and put its switch off; it checks again 200 ms later, then twice as late each time up to 10 s, and at once after a resume. Each check that finds the change pending counts in the channel's `switch_deferred` |
| `channel <n>: still deferred after <s> s, <c> checks` | the same switch is still put off; at most once a minute |
| `channel <n>: runtime configuration not available` | the channel's RUNTIME_CONFIG_SUPPORTED read 0, at bind, at a switch or after a channel reset: the device switches the channel, and the host writes no switch to it (`device_switched`), so a new image is put in place while the device may read it (`KNOWN-ISSUES.md`). A channel reset the device confirms, after which it reads 1, gives the switching back to the host |
| `channel <n>: left on, other party's change pending` | at an unbind, or when the driver binds and switches off a channel an earlier binding left on, another party's change was pending: the channel stays as the device has it |

## I2C

Find the adapter by the interface, not by its number:

```sh
sudo modprobe i2c-dev
for d in /sys/bus/i2c/devices/i2c-*; do
	readlink -f $d | grep -qF "/$IF/obmf.i2c." &&
		echo "${d##*-} $(cat $d/name)"
done
N=<the number printed>
```

Before `i2c-obmf.ko` loads with the device present, or the device is
plugged in with it loaded, make sure the channel is the only I2C
controller on its bus (`KNOWN-ISSUES.md`): the adapter can reach its bus
as it registers (clients the firmware describes or the I2C core
detects), and a bus recovery can cut another controller's transfer,
whether the host starts it on a stale status, another kernel caller asks
the I2C core for it, or the device's firmware runs its own. On a bus
shared with another controller, evaluate an OBMF-ICP channel only with
its bus recovery turned off in its configuration
(BUS_RECOVERY_SUPPORTED: this takes away both the host's trigger and the
I2C core's recovery) and with the firmware's author saying its automatic
recovery is safe there. An LSTP channel always offers bus recovery to
the I2C core, and no setting turns that off: evaluate it on a bus with
no other controller, unless every kernel caller of `i2c_recover_bus()`
for its adapter is excluded and the firmware's own recovery is safe
there.

Start with one read of a target you know, here 0x50:

```sh
sudo i2ctransfer -y $N r1@0x50; echo rc=$?
```

| output | meaning |
|---|---|
| one byte, rc=0 | the target answered |
| `No such device or address` | NACK: no target at that address |
| `Device or resource busy` | the device reported the bus busy; check the pull-ups before going on |
| `Connection timed out` | no response, or the device's I2C timeout; collect the logs |

A channel whose configuration offers bus recovery
(BUS_RECOVERY_SUPPORTED) recovers a bus held by a target: when a
transfer fails with the I2C timeout or Bus Busy status and the device
reports SDA held low with its own automatic recovery off, the driver
runs one recovery and logs `bus recovered`, `bus recovery failed on
the device`, `bus recovery failed: <errno>` or `bus recovery: no
result in <ms> ms`. That transfer still returns its own error; the
client tries again as it would. SCL held low (`SCL held low, no bus
recovery`), and SDA held low on a device that recovers the bus itself
(`SDA held low, the device recovers the bus`), get a line only. The
interface's `events/` counts each line (`i2c_*`, see "Counters").
That is the host's own trigger, on OBMF-ICP channels only: the host
starts none on an LSTP channel. Two other kinds of recovery reach the
bus: one another kernel caller asks the I2C core for
(`i2c_recover_bus()`), on any channel that offers bus recovery, LSTP
channels included, whatever the device's automatic recovery setting;
and the device's own automatic recovery, which its firmware runs when
it is on.
Without the option, or when the recovery fails, a held bus shows as
transfers that time out or report busy: unplug and replug the device
to recover it.

An EEPROM through the at24 driver tests the Write Read path:

```sh
sudo modprobe at24
echo 24c02 0x50 | sudo tee /sys/bus/i2c/devices/i2c-$N/new_device
ls -l /sys/bus/i2c/devices/$N-0050/driver      # at24
sudo cat /sys/bus/i2c/devices/$N-0050/eeprom > eeprom.bin
echo 0x50 | sudo tee /sys/bus/i2c/devices/i2c-$N/delete_device
```

Compare `eeprom.bin` with what you know the EEPROM holds. If at24
does not bind, and `modprobe` and `new_device` printed no error, its
probe failed. A failed one-byte test read leaves no line from at24:
`sudo i2ctransfer -y $N w1@0x50 0x00 r1` repeats that read and prints
its error by name. If the kernel log has the driver's `no response in`
line for the adapter's channel (`I2C ch<n>` in the bind line), logged at
`new_device`, the device did not answer the test read in time: the
channel is then held (that line in "The bind log" says what ends the
hold), and while it is, the repeat fails with `Device or resource busy`
without being sent, which is not the busy bus of the table above. If the
repeat works, read the kernel log for lines of the probe (`$N-0050`) or
of the driver; with none, the test read failed then and works now.

Check one address at a time first, through a call whose error you see
(the at24 read above, or `sudo i2ctransfer -y $N r1@<address>`, which
prints the error by name), and its result before the next. Scan the bus
only where the issue of a failed transfer the device took anyway
(`KNOWN-ISSUES.md`) is accepted: `i2cdetect` shows a failed transfer as
`--`, as an address that did not answer, and goes on to the next address
on the same channel, before the stop below can come. A scan must use
read probes, because the adapter has no SMBus Quick:

```sh
sudo i2cdetect -y -r $N
```

`i2cdetect` prints `--` for every error alike, so read the channel's
counters afterwards: NACKs and busy statuses count as `status_errors`,
and `timeouts` should stay 0; a scan cannot show which address a failure
came from. After a timeout the channel is held until the late response
comes, which is dropped and counted in `rx_late`; transfers meanwhile
fail with `EBUSY` after their own timeout, counted in `held_refused`
(see `no response in` in "The bind log"). A response the device sends
after an unbind and bind of the interface can still complete a request
of the new binding (`KNOWN-ISSUES.md`). Take a transfer that fails with
`ETIMEDOUT` or `EIO` as a failed USB transfer unless evidence that
belongs to that transfer shows a status the device answered (a NACK, a
busy bus, its own timeout or an error, each counted in `status_errors`,
an error also with the line `channel <n>: device error <status>`) or a
response timeout (the line `channel <n>: no response in <ms> ms`). Those
lines name a channel and a status or a wait, not a transfer: a line
shows the case only when nothing else used that channel (no other
program, no kernel driver of a device on that bus) between the transfer
and the line. Otherwise stop all traffic to the device, on every
channel, first; keep the result as possibly wrong; reset or reconnect
the device and check the interface ("Unbind, unplug and unload" says
how), and send no more requests until a fresh discovery has completed. A
late response to it can complete the next transfer, and each later one
can take the response of the one before. The counters back a case up
only when read before and after the transfer with no other traffic on
the device; a counter or a line that is missing (no debugfs, a line the
rate limit dropped), or other traffic that could have moved them, never
clears a failure. If `held_refused` keeps rising, or `timeouts` rose and
the interface is to be bound again, reset the USB device or replug it,
and check the interface as "Unbind, unplug and unload" says, before
going on.

An open `/dev/i2c-N` delays an unplug or unload until it is closed
(`KNOWN-ISSUES.md`): do not leave an I2C tool running.

## Serial

```sh
T=/dev/$(ls /sys/bus/auxiliary/devices/obmf.serial.*/tty/); echo "T=$T"
stty -F $T -a
```

`stty` shows the device's line settings; they cannot be changed. For a
loopback, join the channel's transmit and receive lines on the
device side. Set the port up and read it in one command, so that no
echo is ever on, then send 100,000 random bytes and compare:

```sh
head -c 100000 /dev/urandom > tx.bin
(stty raw -echo clocal; cat) < $T > rx.bin &
sleep 0.5; cat tx.bin > $T
sleep 15; kill %1                 # 15 s covers 115200 baud
cmp tx.bin rx.bin && echo SAME
```

Host writes the device refuses (a NACK of none), answers busy, or
answers with a timeout status stay in the driver's 4096-byte buffer
and are sent again 10 ms after each such answer, with no limit. A
write the device does not answer in time is not sent again, as the
device may have taken its characters: the driver waits for the answer
the device owes, whose count says how many it took, and sends nothing
else on the port until it comes. Every write waits the same, the
default response timeout (1 s) plus twice its characters' time on the
wire. A write blocks once the buffer is full. A device that refuses,
answers busy or with a timeout status, or does not answer, for 5 s
gets one `transmit stalled` line (`refused`, `busy`, `timeout status`
or `no answer`), also when flow control holds it off. Report any
duplicated or missing bytes in `cmp` with the kernel log. The last
close waits up to 30 s for the characters the device has not taken,
then discards them with `characters not sent at close`; characters
whose answer is still owed are forgotten with no line, counted in
`tx_dropped`; `tcflush` discards them without a line.

A break; a break the device keeps refusing fails with `EIO`, and one
while the answer to a write is owed with `EBUSY`:

```sh
python3 -c 'import termios, os, sys
f = os.open(sys.argv[1], os.O_RDWR); termios.tcsendbreak(f, 0)' $T
```

If the serial channel has a firmware node, check that the serial
function device carries it and the tty does not:

```sh
S=$(readlink -f /sys/class/tty/${T#/dev/}/device); echo "S=$S"
readlink -f $S/of_node                 # device tree: the serial@<n> node
cat $S/firmware_node/path 2>/dev/null  # ACPI: the channel object
ls /sys/class/tty/${T#/dev/}/ | grep -c node   # 0: the tty has none
```

With the node disabled, the channel has no `obmf.serial` device and
no tty. A child with the channel's `reg` and another name logs
"channel <n>: node <name> ignored".

While the port is closed, the host refuses device writes that carry
characters, and the device is expected to keep them and send them
again. To check it, have the device send a known pattern while no
program has `$T` open, then open the port and read:

```sh
(stty raw -echo clocal; cat) < $T > rx-closed.bin &
sleep 5; kill %1
```

`rx-closed.bin` should start with the pattern. If it is missing or
cut, the device dropped what the host refused; see `KNOWN-ISSUES.md`.

The counters of the port, with the received and sent characters,
breaks, overruns, Carrier Down events (`dcd`) and the refusals for a
full buffer (`buf_overrun`):

```sh
python3 -c 'import fcntl, os, struct, sys
f = os.open(sys.argv[1], os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
b = fcntl.ioctl(f, 0x545D, bytes(80))  # TIOCGICOUNT
n = ("cts dsr rng dcd rx tx frame overrun parity brk "
     "buf_overrun").split()
print(dict(zip(n, struct.unpack("11i", b[:44]))))' $T
```

Carrier Down hangs the tty up only when `CLOCAL` is clear. With
`stty -F $T -clocal` and a program reading `$T`, a Carrier Down event
from the device ends the read, and `dcd` goes up by one.

## GPIO

Only on a device with a GPIO channel: the bind line then lists
`GPIO ch<n> '<name>'` and there is an `obmf.gpio.<id>` function
device. The host may have GPIO chips of its own; take the device's by
its interface and stop unless there is exactly one:

```sh
C=$(for d in /sys/bus/gpio/devices/gpiochip*; do
	readlink -f $d | grep -qF "/$IF/obmf.gpio." && echo ${d##*/}
done)
echo "C=$C"
[ $(echo $C | wc -w) -eq 1 ] || echo "STOP: not exactly one GPIO chip of the device"
gpioinfo $C                      # libgpiod 1.x; 2.x: gpioinfo -c $C
```

The chip has one line per GPIO_INDEX up to the highest the
configuration lists, named by GPIO_NAME. An index it does not list,
or one whose direction, default output, drive or bias is out of range,
is a hole: requesting it fails with "Invalid argument". The device
fixes each line's direction; asking a line for the other direction
fails with "Invalid argument" and sends nothing.

Read an input line, then set an output line. **Set only an output
whose pin is wired to nothing, or to what you put there for this
test.**

```sh
gpioget $C <input>               # 2.x: gpioget -c $C <input>
gpioset $C <output>=1            # 2.x: gpioset -c $C -t0 <output>=1
```

`gpioget` asks for an input, so on an output line it fails with
"Invalid argument"; libgpiod 2.x reads an output with `gpioget -a`.
An output reads back the value last set, from its default output on;
the device is not asked, so the reading is not the level of the pin.
A Set goes out as one Set Values message, or as several in line order
when it has more lines than one carries. When a message fails, the
driver keeps the values as set before for the lines of that message
and of those after it, which are not sent, and the new values for the
lines of the messages the device took; a device that applied part of
a failed message can leave a pin at another level (`ASSUMPTIONS.md`).
While the device is suspended or after `transport failed`, reading
an output fails as reading an input does. With an output wired to an
input, set the output and read the input to see the level on the pin.
Afterwards the channel's `timeouts` and `protocol_errors` should be 0;
a request the device refuses counts in `status_errors`.

`cannot set line <n>: <errno>`, or `cannot set lines: <errno>` for
several, is a Set that failed; the driver keeps the values set before
for the lines of the message that failed and of those after it (the
pins' levels may differ, above), and `events/gpio_set_failed` counts
it. A Set of an input, one the device refuses for the line, and a
device that is gone log nothing. Report the line with the channel's
counters.

An input gives edge interrupts; the level types are refused. `gpiomon`
on an input sends the interrupt configuration (Set Interrupt Config)
when it starts and when it stops, and prints an event for each edge
the device reports:

```sh
gpiomon -r $C <input>            # 2.x: gpiomon -c $C -e rising <input>
```

A level trigger, or `gpiomon` on an output, fails with "Invalid
argument". The device reports no line state, so `gpiomon` prints the
edge the line was set up for; on both edges, the kernel reads the
line to tell which. An edge the device reports for a line nobody
watches counts in `events/gpio_irq_unused`. A configuration that fails
logs `cannot configure the interrupt of line <n>: <errno>` and counts
in `events/gpio_irq_config_failed`; the line does not say whether the
device took it. After a first trigger refused or not sent, that line
gives no events until its configuration changes again and the device
takes it; after a refused change the line keeps the trigger the device
took before. After no answer in time, or an answer the host does not
take (`EPROTO`), the device may have taken it: the line stays armed
and the next change is sent whatever it is. After a failed turn-off
the line is masked and what the device still reports for it is only
counted. `ASSUMPTIONS.md` gives these cases ("a Set Interrupt Config
trigger the device refuses ...").
The driver takes a GPIO Interrupt Notify from bulk IN, and on an
OBMF-ICP device whose Interrupt IN endpoint it reads ("The bind log")
from that endpoint too; a GPIO interrupt that a device sends on an
endpoint the driver leaves unread does not arrive. GPIO interrupts in
this drop, on either endpoint, were tested only with emulation, in the
KUnit suites, whose fake transport plays the device: no run on hardware
set up or received one. Please report what your device does.

## SPI

An SPI channel with `spi-obmf.ko` loaded shows in the bind line
without `(no driver)`, and has an `obmf.spi.<id>` function device with
one SPI controller below it:

```sh
for a in /sys/bus/auxiliary/devices/obmf.spi.*; do
	readlink -f $a | grep -qF "/$IF/" && echo "$a: $(ls $a | grep '^spi[0-9]')"
done
ls /sys/class/spi_master/
dmesg | grep -i 'obmf.spi'       # a refused configuration says why here
```

Clients come from the channel's firmware description
(`REQUIREMENTS.md`). Without one, nothing binds to the controller.
For a first check on a bench, and **for development and debugging
only**, the out-of-tree module can give each chip select a spidev
device. The parameter is read at load only. The commands below load
the module with it; a module already loaded without it, as in "Build
and load", is unloaded first, which needs no program using its
devices (if `rmmod` fails, nothing more runs); a module loaded with it
is left as it is:

```sh
sudo modprobe spidev
if ! grep -q '^spi_obmf ' /proc/modules; then
	sudo insmod spi-obmf.ko auto_bind_spidev=1
elif [ "$(cat /sys/module/spi_obmf/parameters/auto_bind_spidev)" != Y ]; then
	sudo rmmod spi_obmf && sudo insmod spi-obmf.ko auto_bind_spidev=1
fi &&
ls /sys/bus/spi/devices/ /dev/spidev*
```

`spi<B>.<cs>` is chip select `<cs>` of controller `<B>`; each is bound
to `spidev` and has `/dev/spidev<B>.<cs>`. Any spidev tool sends
messages; for example, with the kernel's
`tools/spi/spidev_test`:

```sh
spidev_test -D /dev/spidev<B>.0 -s <clock> -p '\x9f\x00\x00\x00' -v   # write and read 4 bytes
```

`<clock>` is the channel's clock in Hz. `spidev_test` always sets a
clock (500 kHz without `-s`) and a mode (mode 0 unless its mode
options are given: `-H` for CPHA, `-O` for CPOL, `-C` for a chip
select active high, `-L` for least significant bit first, `-3` for
3-wire, `-Z` for its high impedance turnaround, `-l` for loopback,
`-F` for the receive-only CPHA flip, `-M` for MOSI idle low), and the controller refuses a clock below
the channel's and any mode but the channel's: give the channel's
clock and the options of each bit set in the channel's mode. The
driver's probe line, a debug line, names both: switch it on with
`sudo rmmod spi_obmf && sudo insmod spi-obmf.ko auto_bind_spidev=1
dyndbg=+p` (the `insmod` runs only if the unload succeeds; dynamic
debug as for `obmf.ko` above) and read `<n> devices, <hz> Hz, mode <m>,
<len> bytes a transfer` in `dmesg`. Without dynamic debug, the spidev
device answers `SPI_IOC_RD_MAX_SPEED_HZ` (and `SPI_IOC_RD_MODE32`)
with the channel's clock (and mode) until a user changes them.

On a SPI NOR flash this reads the JEDEC ID (command 0x9F) without
changing the chip. A write, a read, a write and read, and a message
of several transfers with `cs_change` in the middle all go out as one
request per transfer, with the chip select released after the last
one. A transfer longer than the controller's `max_transfer_size` is
split by the SPI core with the chip select held. Refused before
anything is sent, with "Invalid argument" and only a debug line (dynamic
debug): a first or last transfer without data, a transfer without
data that has `cs_change`, a delay between words, a delay on a
transfer that releases the chip select (one with `cs_change`, or the
last), a transfer without data with a delay right after one that
releases the chip select, and `cs_off`. A client that asks for another mode or for a clock below
the channel's fails at setup with "Invalid argument", and the SPI core
logs an error line, `Failed to setup device: -22` (or `setup:
unsupported mode bits <bits>` for mode bits the channel does not
have); the driver's own reason is a debug line. One that asks for chip
select setup or hold times fails the same way, the driver's reason an
error line. A faster clock is lowered to the channel's by the SPI core.
flashrom's `linux_spi` programmer needs its `spispeed=` option set to
the channel's clock when that clock is above flashrom's default speed.

A failed request gives the errno of its status: no answer in time, or a
timeout status, "Connection timed out"; busy, or a channel held for an
answer the device still owes (below), "Device or resource busy"; a size
the device refuses "Message too long"; a request LSTP firmware does not
support "Operation not supported"; other device errors "Input/output
error"; a malformed answer "Protocol error" (counted in
`events/bad_response`); after `transport failed` "Input/output error";
an unplugged device "No such device", the transfer in progress when it
went also "Cannot send after transport endpoint shutdown". After an
error the driver tries to release the chip select with a request that
carries no data, unless the transfer failed with "No such device" or
"Cannot send after transport endpoint shutdown"; LSTP firmware that
refuses that request logs `chip select <n> not released: -EIO` after a
failed transfer (`KNOWN-ISSUES.md`), and after `transport failed` the
same line follows a failed transfer, with the release not sent. While
the channel is held after a request got no answer in time (see
`no response in` in "The bind log"), a transfer waits up to its own
timeout for that answer and, if it does not come, fails with "Device or
resource busy" without being sent, counted in `held_refused`, and so
does the release that follows, which then logs
`chip select <n> not released: -EBUSY`, with no busy answer from the
device. The release right after a transfer the device took and did not
answer in time (the `no response in` line), which fails with "Connection
timed out", meets the hold too: unless the answer comes within the
release's wait, it is refused the same way and logs
`chip select <n> not released: -EBUSY`. On LSTP, a write answered with
success and data succeeds; with dynamic debug the driver logs
`channel <n>: write, <len> bytes ignored` (`ASSUMPTIONS.md`). An unbind
of `obmf.spi.<id>`, or of the USB interface, ends within the SPI core's
wait (about 5 s) whatever the device does, as long as no client driver
sends at its removal and the host cancels a timed-out transfer in under
about 0.5 s (`ASSUMPTIONS.md`): the SPI core removes the clients first,
and each message a removed client left queued fails with "Cannot send
after transport endpoint shutdown" (`ESHUTDOWN`) without being sent,
with one `SPI transfer failed: -108` line from the SPI core on the
client for each. A client driver that sends at its removal (a flash
driver undoing a mode, for example) adds its own commands' time. With a
device that does not answer, the message in flight fails with
"Connection timed out" ("Device or resource busy" if the channel was
already held, as above); an unbind of `obmf.spi.<id>` then takes about 2
to 4 s (about 4 s if the device takes the requests and does not answer,
about 2 s if it does not take them, bulk OUT NAKed) and the log has one
`chip select <n> not released: <errno>` warning, while an unbind of the
USB interface stops the device at the first such failure, on this
channel or another (`no response during unbind, device stopped`, as
"Unbind, unplug and unload" says), a message still waiting for an answer
then failing with "Cannot send after transport endpoint shutdown", and
once the device is stopped the release is neither sent nor logged; a
release already waiting on the channel's hold when the unbind starts, if
its wait runs out before the device is stopped, is refused busy and
logged (`chip select <n> not released: -EBUSY`), and that refusal stops
the device. With a device that answers, nothing of ours is logged. A
longer unbind, `problem destroying queue`, or an oops is a finding.

The SPI driver's own lines, each a finding on a working device: at
bind `configuration data too short`, `<n> devices`, `clock <rd>/<wr>
Hz`, `mode <m> not supported`, `<r>/<w> bits per word not supported`
or `channel limits <q>/<r> too small` (the channel gets no
controller); `chip select <n> not released: <errno>` when the release
after a failed transfer fails too (after a failed transfer on LSTP
firmware that refuses the release, expected: `KNOWN-ISSUES.md`); `chip select setup and hold times
not supported` at a client's setup; and with `auto_bind_spidev=1`, `no
spidev on chip select <n>`. A good bind logs nothing at the default
level; with dynamic debug the probe line gives the chip selects, the
clock, the mode and the transfer limit.

Unbind the controller with its clients:

```sh
echo obmf.spi.<id> | sudo tee /sys/bus/auxiliary/drivers/spi_obmf/unbind
echo obmf.spi.<id> | sudo tee /sys/bus/auxiliary/drivers/spi_obmf/bind
```

## MMIO window

Only on a device with an MMIO channel it produces (OBMF-ICP 1.0.0,
5.3): the bind line then lists `MMIO ch<n> '<name>'`, and there is an
`obmf.mmio.<id>` function device. `obmf_mmio.ko` binds it and gives
the channel's window a character device, `/dev/obmf-mmio<id>`. A
plain `make` builds the module with the core; the `gadget` and
`memdev-host` profiles and `OBMF_MMIO=n` leave it out. Load it after
`obmf.ko` (`sudo insmod obmf_mmio.ko`, "Build and load") and remove it
before `obmf.ko` (`sudo rmmod obmf_mmio`). A channel the device
consumes or shares gets no node. With LSTP, out of tree, an LSTP
device's vendor MMIO channel gets a node too (below).

`<id>` is the function device's number, not the channel's, and it can
change at a reset or a reconnect: take the node again after one. The
blocks below are for a bench whose binding stays put: while one runs,
nothing (you, a script, udev, another program) resets, replugs, unbinds
or binds the device under test, or uses its MMIO node. They open the
node by its name, which holds nothing of the binding: after an unbind
and a bind, or a reset, the same name can belong to a new binding, with
the same number. Take the node by its interface and channel, and stop
unless there is exactly one (set `CH` first; the blocks below run
nothing without the node):

```sh
CH=<channel>
M=$(for d in /sys/class/misc/obmf-mmio*; do
      readlink -f $d/device | grep -qF "/$IF/obmf.mmio." &&
        [ "$(cat $d/device/channel)" = "$CH" ] && echo ${d##*/}
    done)
if [ $(echo $M | wc -w) -ne 1 ]; then
  echo "STOP: not exactly one MMIO node: '$M'"
else
  echo "M=$M"
  cat /sys/class/misc/$M/window_base /sys/class/misc/$M/window_size
  ls -l /dev/$M
fi
```

`window_base` is MMIO_WINDOW_BASE_ADDRESS (in hexadecimal) and
`window_size` MMIO_WINDOW_SIZE (in decimal, bytes), as the device gave
them at discovery (Table 75). An LSTP vendor MMIO channel has no
window: the driver reports 0x0 and 4294967295 for it, which say
nothing of the registers the device maps (the last paragraph of this
section). Offset k of the node is the device address `window_base`
plus k. The node is root's, mode 0600; 0400
when the window takes no writes and 0200 when it takes no reads: a
MAX_MMIO_WRITE_SIZE or MAX_MMIO_READ_SIZE of 0, or channel limits too
small for one transaction that way, and for a window that reaches past
4 GiB, too small for a Short or a Long one. A call in the missing
direction fails with `EPERM` and sends nothing. A udev rule may widen
the mode.

Read the window with `dd`, one call per register, of its width and at
its offset: a tool that reads ahead in large blocks (`xxd`, `hexdump`,
`cat`) on the node reads more of the window than you asked for, and a
read can have an effect too (a register that clears when it is read).
The block below needs a `dd` that takes `iflag=skip_bytes` (GNU `dd`
does) and a shell whose arithmetic is 64-bit, to hold addresses at and
above 4 GiB (the block checks it). It takes one 4-byte register and runs
nothing until you set its first lines: `OFF`, the register's offset in
hexadecimal, for a register the device's documentation says can be read
without effect, and the read chunks from the debug line (below) that the
binding now in place printed when it bound: `read <r>` and `<lr>` as `R`
and `LR`; without that line (debug messages off at that bind), leave
them unset and the block stops. It records the binding first: the
function device's path, which holds the interface and the function's
number, and the node's inode number (on devtmpfs, the usual `/dev`, a
new binding's node is a new file, with a new number); it stops unless
the function is on `IF` and is channel `CH`. Before any I/O the block
stops unless the window has 4 bytes from `OFF`, the four device
addresses from `window_base` + `OFF` lie on one side of 4 GiB, and the
chunk in force there (the Short one below 4 GiB, the Long one from 4 GiB
on) is 4 bytes or more: then the call is one transaction of 4 bytes.
`dd` makes that one positioned call; the block reports a failure, a
short read or an error at the close, and does not repeat the call. Right
after the call the block records the binding again, and if it changed,
stops without showing the data: the call may have reached another
binding, so treat its result as suspect. The read goes to a private file
the shell creates (`mktemp`, removed at the end): `dd` runs as root but
opens only the node.

```sh
(
OFF=     # a 4-byte register the documentation says reads without effect
R= LR=   # read <r> and <lr> from the debug line (below)
stop() { echo "STOP: $*"; exit 1; }
[ $((1 << 32)) = 4294967296 ] || stop "the shell's arithmetic is not 64-bit"
[ -c "/dev/$M" ] || stop "no MMIO node /dev/$M"
echo "$OFF" | grep -Eqx '0x[0-9a-fA-F]{1,8}' || stop "set OFF (0x...)"
echo "$R $LR" | grep -Eqx '[0-9]+ [0-9]+' || stop "set R and LR"
[ -n "$IF" ] && [ -n "$CH" ] || stop "set IF and CH (above)"
bound() {
  echo $(readlink -f /sys/class/misc/$M/device) $(stat -c %i /dev/$M)
}
P=$(bound)
case "$P" in
*/"$IF"/obmf.mmio.*" "[0-9]*) ;;
*) stop "/dev/$M is not a function of $IF: $P" ;;
esac
[ "$(cat /sys/class/misc/$M/device/channel)" = "$CH" ] ||
  stop "/dev/$M is not channel $CH"
B=$(cat /sys/class/misc/$M/window_base) &&
  S=$(cat /sys/class/misc/$M/window_size) || stop "no window"
A=$((B + OFF)) G=$((1 << 32))
[ $((OFF + 4)) -le $((S)) ] || stop "fewer than 4 bytes left at OFF"
if [ $A -lt $G ]; then
  [ $((A + 4)) -le $G ] || stop "the 4 bytes cross 4 GiB"
  C=$R
else
  C=$LR
fi
[ $C -ge 4 ] || stop "a chunk of $C bytes would split the 4 bytes"
T=$(mktemp) || stop "no private file"
trap 'rm -f "$T"' EXIT
sudo dd if=/dev/$M bs=4 count=1 skip=$((OFF)) iflag=skip_bytes \
  status=none > "$T" || stop "dd failed (above); not repeated"
[ "$(bound)" = "$P" ] || stop "the binding changed: the read is suspect"
L=$(wc -c < "$T")
[ $L -eq 4 ] || stop "$L of 4 bytes read; not repeated"
xxd "$T"
)
```

**Write only an address whose effect you know**: a write reaches the
device's registers or memory, and some of them cannot be undone
(one-time-programmable memory). There is no block for a write. A write
needs the same checks as the read (the node by its interface and
channel, the binding recorded before the call and checked right after
it, the 4 bytes inside the window and on one side of 4 GiB, a
`write <w>` or `<lw>` chunk of 4 or more), and a tool that makes one
positioned write of the register's 4 bytes and checks the count it
returns, such as a small program that calls `pwrite()` once. `dd` is not
such a tool: GNU `dd` 9.4, run with
`bs=4 count=1 conv=notrunc oflag=seek_bytes iflag=fullblock` against a
stand-in for the node whose first `write()` of the 4 bytes returned 2,
wrote the other 2 bytes with a second call and exited 0, and on the
window each write call sends its own transactions. A failure, a short
count or a changed binding leaves the write's outcome open (below).

A call no larger than one transaction carries, and not across 4 GiB, is
one transaction with the call's address and length: a Short Read or
Short Write below 4 GiB, a Long Read or Long Write (an 8-byte address)
from 4 GiB on. A larger call is split into transactions of at most one
chunk. With a chunk of 8 bytes or more each transaction but the call's
last ends at an 8-byte aligned device address, so no aligned register of
up to 8 bytes is split. With a chunk below 8 bytes (the `read <r>`,
`write <w>`, `<lr>` or `<lw>` of the debug line below; a Long chunk can
be below 8 when the Short one is not) a call is split into pieces of the
chunk from the call's address (the Long pieces of a call that crosses 4
GiB from 4 GiB), which can split an aligned register, and a split can
still return Success: read and write such a device's registers one
register per call, at its address and width, and only where its full
width fits both the rest of the window from that offset and the chunk at
that device address (the Long one from 4 GiB on), without crossing 4
GiB, as the read block above checks for a 4-byte register (a write needs
the same checks); do not use the window for an access that must be made
at a width the chunk cannot carry. No transaction crosses 4 GiB. The
chunk: a read carries at most the lesser of MAX_MMIO_READ_SIZE and the
channel's response payload limit less the 2-byte head, and needs its
whole request (8 bytes Short, 12 Long, the command included) within the
request payload limit; a write carries at most the lesser of
MAX_MMIO_WRITE_SIZE and the request payload limit less 6 bytes (Short)
or 10 (Long). From 8 bytes up each is rounded down to a multiple of 8. A
Long request is 4 bytes longer, so its write chunk can be smaller. With
the debug messages on, the bind prints `window <base> size <size>, read
<r>, write <w> per transaction, <lr>, <lw> per Long one` (from
`obmf.mmio.<id>`; the Long ones are 0 for a window that does not reach
past 4 GiB and for a direction without transactions). On a file whose
device is still there and that keeps no error, in a direction the window
takes, a read at or past the window's end returns 0 bytes, a write of 1
byte or more there fails with `ENOSPC`, and a call across the end is cut
at it. A seek to the end is taken; a seek past it or before offset 0
fails with `EINVAL`. A read or write of 0 bytes returns 0 and sends
nothing, at any offset.

**Errors.** A call returns the bytes of the transactions the device
answered with Success (but for one whose data the call could not copy,
below), and moves the offset by them. When a transaction after the first
fails, the call returns the bytes done, and the failure's error is kept
in that open file, but not a buffer's `EFAULT` or a gone device's
`ENODEV` (below): the next read or write of 1 byte or more on the same
file that reaches the driver returns it once, sends nothing and leaves
the offset at the failed address (after an unbind or an unplug that call
gets `ENODEV` instead, below); if no such call comes, the close returns
it. A call of 0 bytes, a call refused before it reaches the driver (a
buffer outside the caller's address space, below) and a call a signal
stops while it waits for another caller's call leave it there, and
another open file of the window does not see it. A
failure in the first transaction is the call's error at once, and
nothing is kept. A buffer outside the caller's address space is refused
with `EFAULT` before the call reaches the driver, nothing sent. A buffer
the driver cannot copy to or from (a page that cannot be mapped, for
example) ends the call with the bytes done before, or fails it with
`EFAULT` when there are none, and keeps nothing: a write sends nothing
of the transaction whose data it could not read, but a read has already
done that transaction, so its data is lost, not counted in the bytes
returned, and a register that clears on read has lost its value. A
signal between two transactions ends the call with the bytes done,
nothing kept; a signal while the call waits for another caller's call to
end restarts it or fails it with `EINTR`.

| error | cause |
|---|---|
| `EINVAL` | the device: address out of range (0x40); an offset below 0 |
| `EACCES` | the device: access denied for privilege level (0x41) |
| `EBUSY` | the device is busy (0x03), or the channel is held for an answer the device still owes (below) |
| `ETIME` | the device reports a timeout of its own (0x02) |
| `ETIMEDOUT` | no answer within the host's wait, or the transfer did not end within it |
| `EMSGSIZE` | the device refuses the transaction's size (0x06) |
| `EIO` | invalid (0x01), permanent error (0x04) or an unknown status; a transfer error; every call that would send a transaction after `transport failed` |
| `ECHRNG` | the device does not know the channel (0x05) |
| `EPROTO` | a malformed answer |
| `EPIPE` | the bulk OUT endpoint is halted: the transaction was not sent; or its transfer stalled (below) |
| `EAGAIN` | the device is suspended |
| `ENOMEM` | no memory for the transfer |
| `ENODEV` | the driver unbound or the device went, during the transaction or before |
| `EPERM` | the direction has no transactions (above) |
| `ENOSPC` | a write at or past the window's end |
| `EFAULT` | the call's buffer cannot be read or written (above) |

`ETIMEDOUT`, `EIO`, `ENODEV`, `EPROTO`, `ETIME` and `EPIPE` leave the
outcome open: the device may have carried out the failed transaction (a
write whose answer came malformed may have been carried out, and a
read's data is lost then; a transfer that stalled may have reached the
device, and gives the same `EPIPE` as a send refused while the endpoint
was halted). Check a write that may have been carried out by another
path than the window (the device's own log or console, a vendor tool),
above all for a register whose effect cannot be undone
(one-time-programmable memory). An `EFAULT` of a read whose data the
driver could not copy to the buffer follows a transaction that was done,
its data lost (above); an `EFAULT` given before the call reaches the
driver sent nothing. The others are a refusal or a transaction never
sent.

After a transaction was sent and got no answer in time (`ETIMEDOUT`) the
channel is held for that answer: a later call that would send a
transaction waits up to its own wait for the late answer; if it comes
in time, the call goes on, with its own full wait, else it fails with
`EBUSY`, sending nothing. The hold ends when the late answer comes, the
transport fails, or the interface is unbound or unplugged. A
transaction whose transfer to the device fails holds nothing, whether
the transfer does not end within the wait (`ETIMEDOUT` too), ends in an
error (`EIO`) or stalls (`EPIPE`). If the device took the transaction
anyway, its late answer can answer the next call: a read can return
another address's data, and a write can be reported done with another
transaction's answer (`KNOWN-ISSUES.md`); while calls follow each other
before the device answers, each can take the answer of the one before.

So, on a device where this issue is not accepted, make one call at a
time and check its result before the next; poll the window only where
the issue is accepted (a polling loop sends its next call before a
failure can be acted on). Take a call that fails with `ETIMEDOUT`, `EIO`
or `EPIPE` as a failed USB transfer unless it is shown to be one of the
cases below, and take every call that returns fewer bytes than asked as
such a failure, unless the bytes returned end exactly at the window's
end (a call cut there); a short return that came with a signal is no
exception. Then stop all traffic to the device, on every channel, first;
keep the result, as possibly wrong; close the file and check the error
the close returns (a failed transaction's error comes at the next
nonzero call on that open file that reaches the driver's check, or at
its close, and some short returns keep none), and keep the result as
possibly wrong even when the close succeeds; reset or reconnect the
device and check its interface, and send no more requests until a fresh
discovery has completed. Every result of the window can belong to an
earlier transaction, not only the next one, a check made through the
window can take the same shifted answer, and a request on another
channel of the device can be affected too. These cases follow their own
path, each only on evidence that belongs to the failed call itself: a
device status (`EIO`); a response timeout (`ETIMEDOUT`), which holds the
channel, as above. The lines `channel <n>: device error <status>` and
`channel <n>: no response in <ms> ms` name a channel and a status or a
wait, not a call: such a line shows the case only when nothing else used
that channel (no other program, no other open file of the window)
between the call and the line. The channel's counters (`tx_errors`,
`status_errors`, `timeouts`, "Counters") back a case up only when read
before and after the call with no other traffic on the device; a counter
or a line that is missing (no debugfs, a line the rate limit dropped),
or other traffic that could have moved them, never clears a failure.
Reconnect the device, or reset it and then check the interface as
"Unbind, unplug and unload" says. Before discovery the new binding waits
until 1 s passes with no late answer, no message for an unknown channel
and no early device request, for at most about 30 s; it drops the late
answers and keeps an early device request, one per channel, to answer
later, so the wait does not clear what the device still owes: check that
discovery completes and the right function devices come back.

After `transport failed` every call that would send a transaction fails
with `EIO`, sending nothing, until the interface goes.

After an unbind or an unplug, a read or write of 1 byte or more on a
file still open that reaches the driver's check fails with `ENODEV` and
drops an error the file kept, so its close returns 0; a call that starts
while the unbind runs can still get the kept error first. If no such
call comes, the close returns the kept error. A read or write of 0 bytes
still returns 0, and a seek still works. A call in progress ends before
its next transaction. A call holds the window's lock while it copies to
or from its buffer, and an unbind or an unplug waits for that lock: a
page fault on the buffer that waits (memory a userfaultfd serves, for
example) holds the unbind until the fault ends; for a userfaultfd,
killing the caller ends it.

**Lines and counters** (from `obmf.mmio.<id>`; the counters in
`/sys/kernel/debug/usb/obmf/$IF/events/`, see "Counters"). The window
binds whatever the status it reports.

| file | line |
|---|---|
| `mmio_disc_not_ready` | `window not ready at discovery, accesses may fail`: MMIO_WINDOW_READY was 0 when the core read the channel's status, which can be long before the bind |
| `mmio_disc_size_error` | `window size error set by the device at discovery` |
| `mmio_partial` | none: a call returned fewer bytes than asked after a failure, and kept the error |
| `mmio_device_write` | `device write of <len> bytes at <address> acknowledged`: the device sent a write on the channel; the host tries to answer it Success (with the 2-byte head only when the channel's answer limit holds it), its data not delivered. The line and the count come before the answer is attempted and stay when it fails; a `channel <n>: answer not sent: <errno>` line may follow, rate-limited and not when the device went, and can belong to another answer on the same channel, so match it by channel and by the transaction in the device's log. Neither line, nor its absence, proves what the device received: a device-side log does, and a USB trace shows what went over the bus (`KNOWN-ISSUES.md`). On a 32-bit host the line of a write from 4 GiB on says `at 4 GiB or above` in place of the address |
| `mmio_device_refused` | `device request <byte 0> of <len> bytes refused`: the device sent a read, a reserved transaction or a write without data; the line comes before the host tries to answer it Invalid (0x01), with the 2-byte head only when the channel's answer limit holds it; an answer that fails to go out is reported as for `mmio_device_write` |

The answers carry the 2-byte head of OBMF-ICP 1.0.0 Table 5, unless the
channel's response payload limit is below 2 bytes: then they carry none.
Each line has its own rate limit, and its counter counts the lines the
limit kept out too. Before the driver binds, and while it is unloaded,
the core answers every request of the device on the channel busy.

The channel gets no node, with one of these lines, when its
configuration is shorter than the 12 bytes of Table 75
(`configuration of <n> bytes, 12 needed`), its window size is 0
(`window size 0`), or no transaction fits either way (`sizes <r>/<w>,
limits <req>/<resp>: too small`). Report these with the firmware's
version.

With LSTP, out of tree, an LSTP device's vendor MMIO channel (LSTP 1.0,
4.7) is an MMIO channel: `obmf_mmio.ko` serves it as
`/dev/obmf-mmio<id>`, found as above. LSTP gives the channel no window,
so the driver gives it one at base 0 of 0xffffffff bytes (`window_base`
0x0, `window_size` 4294967295), offsets 0 to 0xfffffffe: the byte at
0xffffffff cannot be reached (`KNOWN-ISSUES.md`). Its MMIO read and
write sizes are 0xffff, so the channel's bulk packets alone size each
transaction (the chunk above). That window is the driver's and says
nothing of the registers the device maps: read only the offsets the
device's vendor documents. `make OBMF_LSTP_VENDOR_MMIO=n` leaves the
channel unserved. A late answer on LSTP is checked by its length only.

Record the node, `window_base`, `window_size`, the debug line and the
`events/mmio_*` counters before and after the test.

## Memory device host

The memory device modules are for a bench BMC only (`README.md`,
"Memory device: bench BMC only"): build, install and load
`obmf_memdev_host.ko` only on a BMC whose boot command line, module
options and aliases, initramfs, mounts and crash-log or UBI
configuration you control and have checked. The kernel can hand an
MTD device to a storage consumer as it registers or is added, before
udev or a flash tool sees it, or when that consumer starts later, and
the host's MTD device is writable RAM: a channel's MTD device
named as an mtd-id of `mtdparts=` is partitioned, and one a crash-log
or pstore setting selects gets the kernel's oops log or pstore
records, which change the image being staged and which the device can
then read. A match is a selection: the consumer takes our device, and
its attach, its writes or its log may then fail.

The checks below help on such a bench; they do not cover every way a
kernel can select a storage device, so passing them does not clear a
board. They miss a block device number or path (with `pstore_blk`
built in and `pstore_blk.best_effort=Y`, `pstore_blk.blkdev=31:3` or
`1f03` is `/dev/mtdblock3`, as is another node or link to that
device), an option given under a module alias (`alias crashlog
mtdoops` with `options crashlog mtddev=3`), a mount or a `ubiattach`
by MTD number or node, and `block2mtd`. A setting you cannot read, or
a target you cannot resolve to a board MTD device, counts as a failed
check. Check again after the device is reconfigured or replaced.

- Names: each MTD device takes its channel's name, as the device
  sends it; a channel with no name, or with one that is not valid
  UTF-8 or holds a character below U+0020 or U+007F, gives its MTD
  device the parent's name, `obmf.memdev_host.<id>`. No such name may
  equal or contain the name
  of one of the board's own flash MTD devices or a name its scripts
  search `/proc/mtd` for, nor equal an mtd-id of `mtdparts=` or the
  text given to `mtdoops.mtddev=` or `pstore_blk.blkdev=`, a number
  included (a name is compared first). A name need not be in
  `/proc/mtd` to match.
- Numbers: both options also take an MTD device number, and the MTD
  core gives each new MTD device without a DT alias `mtd<n>` the
  lowest number free, so a number that is free when ours registers can
  become ours. `mtdoops` also keeps the number of a device
  it found by name after that device is removed. So a number given to
  either option, and a name given to `mtdoops.mtddev=`, must belong to
  one of the board's own MTD devices that is added before ours and is
  never removed. The same holds for a number given as a path,
  `pstore_blk.blkdev=/dev/mtdblock<n>` with `pstore_blk.best_effort=Y`
  (opened when pstore_blk loads), and for `ubi.mtd=` (a name, a number
  or `/dev/mtd<n>`, read when UBI attaches: at its module's load, or at
  late init when built in, so it reaches ours where UBI attaches after
  our modules).
- The pstore MTD back end (`mtdpstore`, built where `CONFIG_MTD_PSTORE`
  is set): wherever it can run, check its effective
  `pstore_blk.blkdev=` before our MTD device can register, also where
  no crash log device is attached or ever was, and where the block back
  end is on beside it. A device it matches by name or number while it
  has none attached, and then cannot use (smaller than twice its
  `kmsg_size`, 128 KiB at the default, or of an erase or write size it
  cannot take: the gadget function's default channel, 64 KiB with 4 KiB
  erase blocks, is one), crashes the kernel when that device is removed
  or the back end unloads; and while the board's device is attached, a
  name match by ours moves the match to ours, so our removal detaches
  pstore from the board's device. Keep our names, and our numbers in
  any form it reads as a number (`3`, `0x3`, `03`), out of it.

The options come from the kernel command line, from a module option
(also one given later: `modprobe mtdoops` attaches to an MTD device
already there), or, for `pstore_blk.blkdev=`, from the kernel
configuration (`CONFIG_PSTORE_BLK_BLKDEV`). List what is set, and the
board's MTD devices with their numbers, and read each line whole: the
kernel takes `-` and `_` alike in a parameter's name, and
`cmdlinepart.mtdparts=` as well as `mtdparts=`; `modprobe -c` shows
the root file system's configuration, not an initramfs's:

```sh
cat /proc/cmdline
modprobe -c | sed '/^# End of configuration files/q' | grep -E '^(alias|options|install) '
sudo grep -s . /sys/module/mtdoops/parameters/mtddev /sys/module/pstore_blk/parameters/blkdev /sys/module/pstore_blk/parameters/best_effort
grep -s PSTORE_BLK /boot/config-$(uname -r) || zgrep -s PSTORE_BLK /proc/config.gz
cat /proc/mtd
```

Where a check fails or cannot be made, leave the module out
(`README.md`, "Build"). On the bench, once the checks pass, load it:

```sh
sudo insmod obmf_memdev_host.ko
```

A `blacklist obmf_memdev_host` line in a `.conf` file of
`/etc/modprobe.d/` is an optional extra control, not a fallback: it
stops the load by the device's alias, not a load as another module's
dependency, from an initramfs built without it or by hand, nor a
driver built into the kernel (`=y`). To add it without overwriting a
file there:

```sh
echo 'blacklist obmf_memdev_host' | sudo tee -a /etc/modprobe.d/obmf-memdev-host.conf
```

A memory device channel the device consumes shows in the bind line as
`memory ch<n> '<name>'`, without `(no driver)`:

```text
obmf 1-1:1.2: OBMF-ICP 1.0 device 'MyDevice' (layout 1.0.0): memory ch1 'fru'
```

With `obmf_memdev_host.ko` loaded, its `obmf.memdev_host.<id>` function
device has one MTD device below it, named after the channel. Find it
under its parent, by the interface and the channel number, not by its
number or name alone, nor by a literal `.0`, which is only the first
function device bound and can be another device's. The first line below
prints the `channel` file of each function device of `$IF` with channel
1, and `<dir>` is that file's parent, the function device's directory;
it must print one line: with none or more than one, stop. `mtdK` is its
MTD device. Pick `<dir>` again after each connect, bind or channel
switch: a directory picked before one can be another channel's, and
`mtdr` and `mtdw` check the directory given, not the channel:

```sh
grep -lx 1 /sys/bus/usb/devices/$IF/obmf.memdev_host.*/channel # <dir>/channel
ls <dir>/mtd # mtdK mtdKro
grep . <dir>/mtd/mtdK/name <dir>/mtd/mtdK/size <dir>/mtd/mtdK/erasesize
```

The size is the channel's DEVICE_SIZE in bytes, the erase size its
ERASE_SIZE, which counts KB, in bytes. A configuration the driver cannot
serve fails its probe with an error line, the reason after the driver
core's `error <errno>:`: `configuration of <n> bytes too short`,
`ERASE_SIZE <e> not a power of two`,
`DEVICE_SIZE <s> not a multiple of <e> KB`, `MAX_READ_SIZE 0`,
`DEVICE_SIZE <s> above 1048576`; the channel then has no MTD device. Two
warnings leave it served: `memory declared writeable, served read only`,
and `reads limited to <n> bytes, MAX_READ_SIZE <m>` when the channel's
answer limit is below its largest read.

MTD device numbers are reused: when an MTD device goes (an unbind, a
disconnect, a new image, a channel switched off or, in the Errata 1
layout, reset), the next one registered, another channel's or one of the
board's own flash, takes the lowest number free, and an open of
`/dev/mtdK`, or of its nvmem view `/sys/bus/nvmem/devices/mtdK/nvmem`,
reaches whichever device has that number then. Never read or write the
path with another tool (`flashcp`, `dd`, `cat`, `cmp`, a shell `<` or
`>`): each opens it again, and `dd of=` and `>` create a regular file
where the node has gone. Read and write it only through `mtdr` and
`mtdw` below: give them the MTD device's directory found above,
`<dir>/mtd/mtdK`, then the command to run; they take nothing from an
earlier command line. Each resolves that directory, takes it only if its
name is `mtd` and digits, notes its inode number, checks that
`/dev/mtdK` is a character device, so that a FIFO or other file there
cannot hold the open, and opens it for reading; `mtdw` then opens it
again for writing through `/proc/self/fd/4`, so that no file is
created where the node has gone.
After each open, before a byte moves, it checks that the open file is a
character device with the device number in the directory's `dev`, and
that the directory still has the inode number noted: the kernel removes
an MTD device's directory before it frees its number, and a new
directory gets another inode number. Only then does it run the command
on that open file (for `mtdw`, the write open). Any failed step stops it
with `<path>: not opened as the device found`, or the shell's own error
for an open that fails, and a non-zero status, before a byte moves.
The functions assume `/dev` managed as usual (devtmpfs, no one else
making nodes there): the check before the open can race with a node
replaced at that moment, which the checks after the open still refuse,
unless it is one whose open blocks.

What the checks do not cover: with `CONFIG_MTD_PARTITIONED_MASTER` the
read open keeps the device's number until it closes, so `mtdw`'s write
open reaches the device checked. Without it, when the device goes and
another takes its number between the two opens, the write open reaches
that other device: `mtdw` refuses it before writing, but closing it
still runs that device's sync. With the option or without it, write with
no other writer on the board: on a host's memory device the record of
the bytes written is the device's, not a writer's, and a writer's close
syncs the whole device, so two writers can mix their images, and either
one's close commits a full stage whoever wrote it. With no other
writer, the sync of a refused write open commits nothing: a device's
record of the bytes written fills only through writes, and the close
or bind that finds it full commits and clears it. And keep every MTD
device on that side as it is from the pick to the end of the write (no
connect, bind, channel switch or flash change). On a kernel with 32-bit
inode numbers a sysfs inode number can come back after about two billion
new sysfs entries: the check suits a bench procedure, not a lasting
identity. Define both in the shell you work in:

```sh
mtdr() { sudo sh -c 'P=$1; shift
f() { echo "$P: not opened as the device found" >&2; exit 1; }
c() { v=$(cat "$D/dev") && case $v in
  *[!0-9:]*|:*|*:|*:*:*) false;; *:*) ;; *) false;; esac &&
  w=$(printf %x:%x "${v%:*}" "${v#*:}") &&
  [ -c "/proc/self/fd/$1" ] &&
  r=$(stat -Lc %t:%T "/proc/self/fd/$1") && [ "$r" = "$w" ] &&
  J=$(stat -c %i "$D") && [ "$J" = "$I" ]; }
D=$(readlink -f "$P") && [ -n "$D" ] || f
N=${D##*/}
case $N in mtd|mtd*[!0-9]*) f;; mtd*) ;; *) f;; esac
I=$(stat -c %i "$D") && [ -n "$I" ] || f
[ -c "/dev/$N" ] || f
exec 4<"/dev/$N" || f
c 4 || f
"$@" <&4' sh "$@"; }
mtdw() { sudo sh -c 'P=$1; shift
f() { echo "$P: not opened as the device found" >&2; exit 1; }
c() { v=$(cat "$D/dev") && case $v in
  *[!0-9:]*|:*|*:|*:*:*) false;; *:*) ;; *) false;; esac &&
  w=$(printf %x:%x "${v%:*}" "${v#*:}") &&
  [ -c "/proc/self/fd/$1" ] &&
  r=$(stat -Lc %t:%T "/proc/self/fd/$1") && [ "$r" = "$w" ] &&
  J=$(stat -c %i "$D") && [ "$J" = "$I" ]; }
D=$(readlink -f "$P") && [ -n "$D" ] || f
N=${D##*/}
case $N in mtd|mtd*[!0-9]*) f;; mtd*) ;; *) f;; esac
I=$(stat -c %i "$D") && [ -n "$I" ] || f
[ -c "/dev/$N" ] || f
exec 4<"/dev/$N" || f
c 4 || f
exec 3<>/proc/self/fd/4 || f
c 3 || f
"$@" >&3' sh "$@"; }
```

Pad the image to the MTD device's size and write it whole; closing
the device commits it. Each step runs only if the one before
succeeded: an empty image or one larger than the MTD device, a failed
copy or padding, or a padded file of another size stops before the
write:

```sh
SIZE=$(cat <dir>/mtd/mtdK/size) && LEN=$(stat -c %s image.bin) &&
[ "$LEN" -gt 0 ] && [ "$SIZE" -gt 0 ] &&
if [ "$LEN" -gt "$SIZE" ]; then echo "image.bin: $LEN bytes, mtdK: $SIZE" >&2; false; fi &&
cp image.bin image.pad &&
head -c $((SIZE - LEN)) /dev/zero > image.zero &&
tr '\000' '\377' < image.zero >> image.pad &&
[ "$(stat -c %s image.pad)" -eq "$SIZE" ] &&
mtdw <dir>/mtd/mtdK cat image.pad && mtdr <dir>/mtd/mtdK cmp image.pad - && echo staged
```

`staged` says that the host's MTD device holds the image and that the
write was closed; it does not say that the device is served it: the
host compares its staged copy, and a switch that fails (below) leaves
the device on the earlier image, or with none. Check on the device what
it is served ("The gadget function").

The host switches the channel on at the first commit, so the device
reads only a whole image (a channel the device switches, below, or one
still on from before the bind whose switch-off at bind was put off or
failed, is read before that, answered busy); the host logs nothing at
the default level.
The device's side is in "The gadget function". The channel's
`rx_device_requests` and `tx_answers` rise as the device reads. A read
before the first image is answered busy and counted in
`events/memdev_not_ready`, with no line. With no image 300 s after the
bind the host logs once `no image committed 300 s after bind`.

Write a new image the same way: the host switches the channel off,
answers the reads of the old image, puts the new one in place and
switches the channel on again. The same bytes again change nothing.
Fewer bytes than the size, or an erase, commit nothing, and the device
keeps the image it has; a write past the end fails with `ENOSPC`.
Write only whole images, through `mtdw` as above.

Read through `mtdr`, the MTD device gives back the bytes written to it
(0xff where never written or erased), not the image the device is
served: after a short write it holds the new bytes while the device
still reads the image committed before. Check the device's side for
what it is served.

A switch the device refuses or does not answer is tried 5 times, 200
ms apart, then logged once by the function device, and counted in
`events/switch_failed`:

```text
obmf_memdev_host obmf.memdev_host.0: channel 1: not switched on: -ETIMEDOUT
```

The next commit, or a reset of the channel, tries again. While channel 0
is held, each try waits its own timeout and is refused, the line reads
`not switched on: -EBUSY`, and later commits are refused the same way
until the late answer comes (see "The bind log"). A read the driver
cannot serve is refused with its status and logged,
`request refused: status <s>, address <a>`, counted in
`events/memdev_refused`.

In the build for Errata 1 a switch is an
apply: CHANNEL_ENABLE written with APPLY_CONFIGURATION, taken once
CHANNEL_ENABLED reads as written (`ARCHITECTURE.md`, "Enabled
channels, and the channels the host switches"). On a device that no
other party configures this shows nothing more: the same commits, the
same device side, no line, and the channel's `switch_deferred`,
`device_switched`, `own_apply_pending` and `own_reset_pending` read 0.
While another party's configuration change is pending, a commit's
switch is put off (`switch deferred, other party's change`, see "The
bind log"): the device keeps the image it has until the change is
done, then gets the new one. A switch whose apply was written but not
seen complete leaves the host's later switches of the channel put off,
with no line, while the device still shows that apply pending (each
check counted in `own_apply_pending`); the same after a channel reset
the device did not confirm (`own_reset_pending`). A channel whose
RUNTIME_CONFIG_SUPPORTED reads 0 is switched by the device (`runtime
configuration not available`), and a new image is put in place while
the device may be reading it (`KNOWN-ISSUES.md`).

After an answer to the device that could not be sent once the interface
is live, the host resets the channel (`channel <n>: reset: ...`, see
"The bind log"). In the 1.0.0 layout the reset keeps a channel that is
on with its image on, and the device keeps reading, unless a new image
was waiting to replace it: then the reset switches the channel off. In
the Errata 1 layout the reset leaves the channel as the device's own
configuration has it. In both cases the host, with an image committed,
then switches a channel it took as off on again with the image last
committed (in the Errata 1 layout, not a channel the device switches
after the reset), unless the 1.0.0 reset failed, or a suspend, a
transport failure or the device's loss cut the reset short. A bench
cannot cause a lost answer at will; the unit tests run it. If a reset
fails (`reset failed`), `obmf/state` reads `needs_reset` (see "The bind
log"). With firmware whose order is not known, or known to answer
the reset write first, no read the channel served from its first
lost answer on is trusted, whether the reset then succeeds or fails,
until, as "The bind log" says, the USB device was reset or replugged,
the image committed again and the bytes the device reads checked.

Unbind and bind the driver alone:

```sh
echo obmf.memdev_host.<id> | sudo tee /sys/bus/auxiliary/drivers/obmf_memdev_host/unbind
echo obmf.memdev_host.<id> | sudo tee /sys/bus/auxiliary/drivers/obmf_memdev_host/bind
```

The unbind switches off a channel the host switches, and the image is
lost: after the bind the MTD device is a new one (find it again) and the
channel stays off until an image is written again. A switch-off the
device refuses or does not answer logs `channel <n>: not switched off:
<errno>`; in the Errata 1 layout, another party's change pending at the
unbind leaves the channel on (`left on, other party's change pending`).
Close every program that has `/dev/mtdK` open before an unbind or an
unload (`KNOWN-ISSUES.md`, the MTD core's module reference).

After these checks `events/switch_failed`, `events/memdev_refused`,
`events/memdev_no_image` and the channel's `timeouts` read 0.

## The gadget function

The gadget function and its MTD driver are the memory device's device
side: like the host's, for a bench only (`README.md`, "Memory device:
bench BMC only"), on a USB device whose boot command line, module
options and aliases, initramfs, mounts and crash-log or UBI
configuration you control and have checked. First make the checks of
"Memory device host" on the device's kernel: the device's MTD device
takes the channel's `channel_name` as it registers (by default the
directory's name, `memdev.<N>`; with an empty one the parent's,
`usb_f_obmf.memdev.<I>`) and a number as the host's does, and it is
read only, so an oops log or pstore records directed to it are lost.
Where a check fails or cannot be made, build without `mtd_obmf.ko`
(`OBMF_GADGET_MTD=n`; in a kernel tree leave `CONFIG_MTD_OBMF` unset).
On a device that ran an earlier drop, upgrade it as "Build and load"
says before it is connected, for its own release and root: the old
copies deleted, `depmod` and its initramfs after, and its running
kernel checked (`sudo modprobe -r mtd_obmf` unloads one that is loaded).
The optional `blacklist mtd_obmf` line goes in a `.conf` file of its
own on the device (`echo 'blacklist mtd_obmf' | sudo tee -a
/etc/modprobe.d/obmf-mtd.conf`). The host's MTD device takes the same
name when the host serves the channel, or with an empty
`channel_name` its own parent's, `obmf.memdev_host.<id>`.

Then build the device modules and load them. The build needs the
configured source and build tree of the device's kernel, not only its
headers ("Build and load"); `insmod` loads no dependency, so load
`libcomposite` and, where it is a module, `mtd` first:

```sh
make OBMF_PROFILE=gadget KDIR=<the device kernel's tree>   # usb_f_obmf.ko mtd_obmf.ko
echo "obmf-start $(date -Is)" | sudo tee /dev/kmsg
sudo modprobe libcomposite          # configfs gadgets, when a module
sudo modprobe mtd                   # when a module (CONFIG_MTD=m)
sudo insmod usb_f_obmf.ko
sudo insmod mtd_obmf.ko             # after the checks above
```

Build them for the layout of the host: `make OBMF_PROFILE=gadget
OBMF_LAYOUT_1_0_0=n KDIR=<the device kernel's tree>` for a host built
for Errata 1; `modinfo -F layout usb_f_obmf.ko` prints `1.0.0` or
`errata1`.
Make a gadget with the function and one channel, as
`Documentation/usb/gadget-testing-obmf.rst` shows (it gives the storage
rule and the checked read; it does not list the settings above), and
bind it to the USB device controller.
Mount configfs if it is not mounted, and give `UDC` the controller
that is cabled to the host, one of `ls /sys/class/udc`:

```sh
mountpoint -q /sys/kernel/config || sudo mount -t configfs none /sys/kernel/config
cd /sys/kernel/config/usb_gadget
sudo mkdir g1 && cd g1
echo 0x1d6b | sudo tee idVendor       # your own IDs
echo 0x0104 | sudo tee idProduct
sudo mkdir configs/c.1 functions/obmf.usb0
sudo mkdir functions/obmf.usb0/memdev.1
echo fru | sudo tee functions/obmf.usb0/memdev.1/channel_name
echo 8192 | sudo tee functions/obmf.usb0/memdev.1/device_size
sudo ln -s functions/obmf.usb0 configs/c.1/
echo <udc> | sudo tee UDC           # from ls /sys/class/udc
```

On the host, load `obmf.ko` and `obmf_memdev_host.ko` and write the
image to the host's MTD device (see the memory device host's checks).
The device's log then shows, in this order: the layout line when the
function binds (`obmf: OBMF-ICP register layout 1.0.0`, or `errata1`);
then, once the host has committed its first image and switched the
channel on, `obmf: channel 1 "fru": memory device online, 8192 bytes`.
Check the device side, with `mtdr` of "Memory device host" defined on
the device too. Find the auxiliary device by the gadget's UDC (`<udc>`
above), whose `gadget` link in sysfs is that gadget's device, and the
channel number, not by a literal `.0`. The `grep` line prints the
`channel` file of each of its auxiliary devices with channel 1, and
`<dir>` is that file's parent, the auxiliary device's directory; it must
print one line: with none or more than one, stop. `mtdM` is its MTD
device. Pick `<dir>` again after each connect, bind or channel switch: a
directory picked before one can be another channel's, and `mtdr` and
`mtdw` check the directory given, not the channel:

```sh
grep -lx 1 /sys/class/udc/<udc>/gadget/usb_f_obmf.memdev.*/channel # <dir>/channel
cat <dir>/name # fru
ls <dir>/mtd # mtdM mtdMro
n=$(stat -c %s image.bin) && [ "$n" -gt 0 ] &&
mtdr <dir>/mtd/mtdM cmp -n "$n" image.bin - # no output
grep . <dir>/mtd/mtdM/type <dir>/mtd/mtdM/flags # rom, 0x1000: no MTD_WRITEABLE (0x400)
```

`cmp -n` compares the first `$n` bytes, the size of `image.bin`, which
must be measured and not empty. The bytes past it read as the padding
written with it on the host, which commits only an image of its MTD
device's whole size; to check them too, compare `image.pad` without
`-n`.

Write a new image on the host: the device logs `... memory
device offline`, then `... online` again, and the auxiliary and MTD
devices are new ones (`remove`, then `add` in `udevadm monitor`).
Unbind and bind the host's `obmf_memdev_host`: the device's MTD device
goes, and comes back once the image is written again on the host.

The counters are in `/sys/kernel/debug/usb/<gadget device>/` and its
`ch1/` (`ARCHITECTURE.md`, "Counters"); after these checks
`ch1/timeouts`, `ch1/status_errors` and `rx_malformed` read 0. With
dynamic debug, `echo 'module usb_f_obmf +p' | sudo tee
/sys/kernel/debug/dynamic_debug/control` also logs each change of
CHANNEL_ENABLE (`obmf: host set CHANNEL_ENABLE`) and each read sent
again after a channel reset.

To stop: `echo "" | sudo tee UDC` in the gadget's directory; the MTD
device goes, and a reader that holds it open gets `ENODEV`. Unload
`mtd_obmf` before `usb_f_obmf`, after every reader has closed its MTD
device (`KNOWN-ISSUES.md`, the MTD core's module reference).

### What we ran without hardware

Besides KUnit, the memory device host and the gadget function ran
against each other in one QEMU guest at Linux v7.3-rc6 with KASAN and
lockdep, the gadget on `dummy_hcd`'s device controller and the host on
its host controller, with both layouts (the host and the gadget built
for the same one). None of these was run again on this drop's code: the
first two sets below were run again on drop 7's code, with drop 6's
result in every row; the third is drop 6's:

- the memory device scenarios, 47 in each layout (with 1.0.0, 40
  passed, 4 skipped as superseded by the host's present switching, and
  3 showed the known issue of `KNOWN-ISSUES.md` that a memory device
  cannot be switched while the host holds channel 0; with Errata 1, 41
  passed, the same 4 and 1 more skipped, its premise not reached in
  that layout, and 1 showed that issue): the bind and the names of both
  MTD devices, an image read back, the device side read only
  (`EACCES` on a write open, an erase, the nvmem view), an image past
  the device size (`ENOSPC` on the host), new images under readers
  (each read one whole image, or `ENODEV` at a replacement), the host
  driver unbound and bound again, the link lost and back
  (`soft_connect`, the `UDC` attribute, the host's port), two gadgets,
  module removal while an MTD device is held, a read held after a host
  timeout, a 4096-byte `max_read_size`, partitions of both MTD
  devices, and, with a reader running, the MTD driver reloaded, a USB
  reset of the device, the gadget torn down and the host driver
  unloaded and bound again, also many times in a row;
- the two-channel scenarios, 9 in each layout, all passed: two
  channels on one gadget, each
  read in parallel, one channel's host driver unbound or given a new
  image while the other reads, two gadgets with the same channel
  name, configfs changes while bound, and a channel reset after an
  answer the host could not send, with the device kept and every read
  served in the 1.0.0 layout and, in the Errata 1 layout, the device
  removed and added again;
- drop 6's: the layout check in each layout, passed, and with Errata
  1, 6 scenarios of the channel switch and reset: 5 passed and 1 not
  built (a suspend between the reset and the switch on).

No run had a kernel report.

For the fix of the unbind hang, the gadget function also ran on a
USB/IP software device controller (usbip-vudc) in a QEMU guest at
v7.3-rc6 with KASAN, lockdep and two CPUs, read by the memory device
host over `vhci_hcd` under traffic, on drop 7's code before a
comment-only revision of the fix (the gadget function's code of this
drop too), in four rows: an unbind, a detach,
40 alternating unbinds and detaches, and a row with no event. Drop 6's
gadget function hung in the drain in each of the three rows with an
event; drop 7's passed all four, with no kernel report. The USB/IP
client retried its reconnect once in the detach row and nine times in
the alternating row, by reading a USB/IP effect, not the function's
(`CHANGELOG.md`, drop 7).

Reached only by KUnit: a channel 0 request the function refuses, the
read halved after a 0x41, and a host's run-time configuration change
refused (our host sends no change; in the Errata 1
layout its switches are applies of the configuration in force).

The gadget function has no configuration lock (it reports
MANUF_CONFIG_LOCK_SUPPORTED 0), so the runs against it do not reach
the host's handling of a device that supports one. In the Errata 1
layout, 11 of the 28 memory device scenarios against the model of a
device (`CHANGELOG.md`) run with a model that supports it.

Not run on hardware: the gadget function has run only on software device
controllers (`dummy_hcd`, usbip-vudc). A hardware USB device
controller's completion timing and endpoint budget, a real link's errors
and timing, the cable, a USB hub between the two, the board's own MTD
devices beside ours and the `mtdblock<n>` devices `CONFIG_MTD_BLOCK`
adds, and udev rules on the device have not been tried.

## Unbind, unplug and unload

A software unbind and bind:

```sh
echo -n $IF | sudo tee /sys/bus/usb/drivers/obmf/unbind
echo -n $IF | sudo tee /sys/bus/usb/drivers/obmf/bind
```

Repeat it during traffic, only where the issue of a failed transfer the
device took anyway (`KNOWN-ISSUES.md`) is accepted, for example with a
loop of I2C reads or the serial loopback running, and also unplug the
device during traffic. The transfers in progress fail, an open tty is
hung up, and the interface binds again on replug. After
`transport failed` an open tty is hung up too, and opening it fails with
`EIO` until the interface is bound again. An oops, a warning, or a task
that hangs is a finding.

After `transport failed`, a failed bind or an unbind, reconnect the
device, or reset it. After the reset or the reconnect, find the device's
OBMF-ICP interface by its current path,
`/sys/bus/usb/devices/<interface>`: the interface is the name in the
driver's log lines, such as `1-1:1.2` in `obmf 1-1:1.2: ...` (the `IF=`
line of "The bind log" lists only bound interfaces, so take the name
from the log; after a reconnect, the name the device has now). Read its
`driver` link: if it points to `obmf`, the interface is bound; if there
is no link and the interface is there, bind it. A reset alone does not
bind an interface the driver released or never bound, and the device
does not see a bind without the reset (`KNOWN-ISSUES.md`). After the
reset, set `IF` on the block's first line:

```sh
IF=      # the interface, from the driver's log lines
D=/sys/bus/usb/devices/$IF
if [ -z "$IF" ] || [ ! -e "$D" ]; then
  echo "STOP: set IF to the interface; it must be present"
else
  E=
  [ -e "$D/driver" ] || E=$(echo -n "$IF" |
    sudo tee /sys/bus/usb/drivers/obmf/bind 2>&1 >/dev/null)
  L=none
  [ -e "$D/driver" ] && L=$(basename "$(readlink -f "$D/driver")")
  if [ "$L" = obmf ]; then echo "bound to obmf"
  elif [ "$L" != none ]; then echo "STOP: driver '$L', not obmf"
  else echo "STOP: no driver; bind: ${E:-no error}; see the kernel log"
  fi
fi
```

Whatever the bind writes, the block reads the `driver` link again and
goes on only if it points to `obmf`: a bind that fails, with "Device or
resource busy" or any other error, is no proof that the interface is
bound (the driver core can also refuse a bind busy before the driver's
probe runs). If the link points to another driver, or there is still no
link, stop: the link, the bind's error or the kernel log says why. Then
check that a fresh discovery completed:
`/sys/bus/usb/devices/$IF/obmf/state` reads `live` and the function
devices you use are back (their numbers can change; "The bind log").
Only then send requests again.

A function driver alone can be unbound and bound the same way, with
the device and the other channels in use, for example the I2C
adapter while the serial loopback runs:

```sh
echo obmf.i2c.<id> | sudo tee /sys/bus/auxiliary/drivers/i2c_obmf/unbind
echo obmf.i2c.<id> | sudo tee /sys/bus/auxiliary/drivers/i2c_obmf/bind
```

The auxiliary driver names are `i2c_obmf`, `obmf_tty`, `gpio_obmf`,
`spi_obmf` and `obmf_memdev_host`, the module names. On a device that
answers, the unbind takes no longer than its requests, the other
channels' traffic goes on unchanged, and no `no response` line is
logged. If the device has stopped answering, each request of the
driver's teardown fails on its own timeout; the other channels go on. A
device that takes the requests and does not answer gives one
`channel <n>: no response in <ms> ms` line for the first request and the
channel's `timeouts` up by one; the channel is then held, so each later
request waits its own timeout, about 1 s, and fails with `EBUSY`,
nothing sent, counted in `held_refused`, with one
`channel <n>: reply owed, request refused` line. A device that does not
take them (bulk OUT NAKed, see `ASSUMPTIONS.md`) gives no line at the
default level (with dynamic debug, `bulk out timed out after <ms> ms`):
each request fails after its wait, about 1 s, with no hold, and the
channel's `tx_errors` and the interface's `tx_urb_errors` go up by one
each, `timeouts` not at all. An unbind longer than about 1 s per
teardown request, or an error on another channel, is a finding. An
unbind of the whole interface (above) stops instead at its first
timeout, with one `no response during unbind, device stopped`.

Unload in reverse order, after closing every program that uses `$T`,
`/dev/i2c-$N`, `/dev/$C` (`gpioset`, `gpiomon`), a spidev or
`/dev/$M`:

```sh
sudo rmmod obmf_mmio
sudo rmmod spi-obmf
sudo rmmod gpio-obmf
sudo rmmod obmf_tty
sudo rmmod i2c-obmf
sudo rmmod obmf_memdev_host
sudo rmmod obmf
```

If something hangs: close the programs that use `$T`,
`/dev/i2c-$N` and `/dev/$C`, then unbind; if the unbind hangs, unplug the device,
which needs no answer from it. Then record the blocked tasks with
`echo w | sudo tee /proc/sysrq-trigger` and collect the logs.

## Counters

```sh
sudo sh -c "grep . /sys/kernel/debug/usb/obmf/$IF/*"       # interface
sudo sh -c "grep . /sys/kernel/debug/usb/obmf/$IF/ch*/*"   # channels
```

The shell runs as root because debugfs is usually readable by root
only, so a glob of the calling user finds nothing.

The interface's `events` directory has one file per event of this
table. Each counts the lines beside it (most of them are explained in
"The bind log"), also those the rate limit kept out of the log, but
not the ones discovery keeps quiet. After a bind every file should
read 0.

The SPI driver adds no event file; its malformed answers count in
`bad_response`.

| file | line |
|---|---|
| `transport_failed` | `transport failed: <errno>, device stopped` |
| `in_stalled`, `out_stalled` | `bulk in stalled` and `interrupt in stalled`, `bulk out stalled` |
| `in_clear_halt_failed`, `out_clear_halt_failed` | `bulk in clear halt failed: <errno>` and `interrupt in clear halt failed: <errno>`, `bulk out clear halt failed: <errno>` |
| `in_overflow` | `bulk in overflow: more than <n> bytes`, `interrupt in overflow: more than <n> bytes` |
| `no_response` | `channel <n>: no response in <ms> ms` |
| `device_error` | `channel <n>: device error <status>` |
| `bad_response` | `channel <n>: bad response, <len> bytes`, `channel <n>: bad response` |
| `rx_short` | `malformed message: short, ...` |
| `rx_size_over_transfer` | `malformed message: size over the transfer, ...` |
| `rx_trailing_bytes` | `malformed message: trailing bytes, ...` |
| `rx_unknown_channel` | `message for unknown channel <n>` |
| `bad_device_request` | `channel <n>: bad device request, ...` |
| `answer_not_sent` | `channel <n>: answer not sent: <errno>` |
| `channel_health` | `channel <n>: health <h>, error indicator <e>` |
| `device_request_queue_full` | `channel <n>: device request queue full, request refused` or `request dropped` |
| `device_request_too_large` | `channel <n>: device request of <len> bytes, limit <max>` |
| `channel_held` | `channel <n>: reply owed, request refused` |
| `channel_reset` | `channel <n>: reset: <n> device requests discarded` |
| `channel_reset_failed` | `channel <n>: reset failed: <errno>` |
| `mmio_no_head` | `channel <n>: MMIO write response without the 2-byte head of OBMF-ICP 1.0.0 Table 5, accepted`, `channel <n>: MMIO read response of <n> bytes without the 2-byte head of OBMF-ICP 1.0.0 Table 5, accepted as data only` |
| `early_unanswered` | `<n> device requests not answered: reset the device` |
| `int_in_response` | `channel <n>: response on interrupt in, dropped` |
| `int_in_unexpected` | `channel <n>: unexpected request on interrupt in, delivered` |
| `tx_dropped` | `dropped <n> bytes: <errno>` |
| `gpio_set_failed` | `cannot set line <n>: <errno>`, `cannot set lines: <errno>` |
| `gpio_irq_config_failed` | `cannot configure the interrupt of line <n>: <errno>` |
| `gpio_irq_unused` | no line: a GPIO interrupt event for a line with no interrupt set up |
| `memdev_refused` | `request refused: status <status>, address <address>` |
| `memdev_not_ready` | no line: a memory device read before the first image |
| `switch_failed` | `channel <n>: not switched on: <errno>`, `channel <n>: not switched off: <errno>` |
| `memdev_no_image` | `no image committed 300 s after bind` |
| `i2c_scl_held` | `SCL held low, no bus recovery` |
| `i2c_device_recovers` | `SDA held low, the device recovers the bus` |
| `i2c_recovered` | `bus recovered` |
| `i2c_recovery_failed` | `bus recovery failed: <errno>`, `bus recovery failed on the device` |
| `i2c_recovery_no_result` | `bus recovery: no result in <ms> ms` |
| `mmio_disc_not_ready`, `mmio_disc_size_error`, `mmio_partial`, `mmio_device_write`, `mmio_device_refused` | the MMIO window's lines ("MMIO window") |

```sh
sudo sh -c "grep . /sys/kernel/debug/usb/obmf/$IF/events/*"
```

A channel's `dreq_max_depth` is the most device requests it held at
once; 19 is the most it can hold.

Each serial port has its own counters, under its tty's name:
`tx_dropped`, the characters dropped after an error or at close, and
`tx_stalls`, the `transmit stalled` lines:

```sh
sudo sh -c "grep . /sys/kernel/debug/obmf_tty/ttyOBMF*/*"
```

`ARCHITECTURE.md` explains each counter. After a clean run, only the
message, request, response and answer counts are above 0, and
`status_errors` counts the NACKs of a scan.

## What to send with a report

```sh
mkdir obmf-logs
dmesg | sed -n '/obmf-start/,$p' > obmf-logs/dmesg.txt
uname -a > obmf-logs/uname.txt
cat /proc/sys/kernel/tainted > obmf-logs/tainted.txt
modinfo obmf.ko > obmf-logs/modinfo.txt
lsusb -v -d <vid>:<pid> > obmf-logs/lsusb.txt 2>&1
ls -lR /sys/bus/auxiliary/devices/ > obmf-logs/aux.txt
echo $IF > obmf-logs/interface.txt                      # the interface, "The bind log"
cat /sys/bus/usb/devices/$IF/obmf/state > obmf-logs/state.txt
grep -r . /sys/bus/usb/devices/$IF/obmf/ > obmf-logs/obmf-sysfs.txt
sudo grep -r . /sys/kernel/debug/usb/obmf/ > obmf-logs/counters.txt
sudo grep -r . /sys/kernel/debug/obmf_tty/ > obmf-logs/tty-counters.txt
tar czf obmf-logs.tgz obmf-logs
```

Add the `make` line you built with, the kernel version and
architecture, the device's protocol (OBMF-ICP or LSTP) and its
firmware version, the steps that led to the problem, and the issue
number from `KNOWN-ISSUES.md` if one fits. Run the failing step with
the debug messages on if you can.


From a memory device setup, also:

- from the USB device: the kernel log from the `obmf-start` mark,
  `obmf` lines included; the configfs attributes of the function and
  of each channel (`grep . functions/obmf.*/* functions/obmf.*/*/*`
  in the gadget's directory); the counters (`grep -r .
  /sys/kernel/debug/usb/<gadget device>/`);
- which layout each side was built for, and the
  bind lines of both.