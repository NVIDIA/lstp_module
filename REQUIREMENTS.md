# Requirements

What the driver needs from the kernel, from the device, and from the
platform description, and what it offers to user space.

## Kernel versions

The code is written against the current
mainline kernel interfaces. This drop was built against Linux v7.3-rc6
(x86_64), v6.18.34 (x86_64) and the Raspberry Pi 6.12 kernel (arm64);
earlier drops also against Linux 6.12 (v6.12.0) and 6.18 on arm64.
Linux 6.12 is the oldest kernel it was built for. Older kernels are
not supported yet. It builds on 6.18 stable releases whose
`kzalloc_obj()` takes the allocation flags as a required argument
(v6.18.34), as on those where they are optional.

In drop 7's runs (their sources have not changed since), the gadget
function was built against the same kernels as the host modules, its MTD
driver against Linux v7.3-rc6 and the Raspberry Pi 6.12 kernel, and both
ran in KUnit at Linux v7.3-rc6, each time against a kernel source and
build tree: the gadget function includes
`drivers/usb/gadget/configfs.h`, which a kernel header package can lack,
so it may not build against headers alone (there, `make OBMF_GADGET=n
OBMF_GADGET_MTD=n OBMF_MEMDEV_HOST=n` builds the host side). Before
Linux 6.19 a configfs item type takes its item operations as non-const;
the out-of-tree build checks the kernel's `configfs.h` and builds for
either.

`compat/obmf-compat.h` lets the same sources build against kernels
older than v7.3. The out-of-tree `Kbuild` includes it in every file.
It defines the newer helpers the code uses (allocation helpers, the
scoped firmware node walk, the symbol namespace macros of 6.12, the
default workqueue name, a tty driver flag, and for the GPIO driver
the older form of the set callbacks and, below 6.15, the check of the
line mask on request, and the tty port hang-up helper missing from
v6.12) when the kernel lacks them, and is empty on a
kernel that has them all. `Kbuild` checks the kernel headers, or for
the GPIO line mask the kernel version, for four of them. In a kernel tree the
header is not used.

## Kernel configuration

The host's kernel needs `CONFIG_USB`, and the kernel of each side,
the USB device's included, `CONFIG_AUXILIARY_BUS=y`.

Out of tree, the kernel the modules are built for must have
`CONFIG_AUXILIARY_BUS=y` itself: the `select AUXILIARY_BUS` of the
driver's Kconfig entry applies only in a kernel tree. The option has
no prompt, so it is set only when something in the kernel's
configuration selects it. From Linux 7.0 `CONFIG_ACPI` selects it;
before 7.0, and on kernels without ACPI (often the case for arm64
boards and BMCs), it depends on other drivers that select it, and a
kernel may lack it. Without it the modules cannot be built or loaded:
the auxiliary bus functions they call are missing. Check with
`grep AUXILIARY_BUS /boot/config-$(uname -r)` or the build tree's
`.config`; to get it, enable a driver that selects it, or build the
driver in the kernel tree.

Out of tree, `obmf.ko`, `i2c-obmf.ko` and `obmf_tty.ko` are built
whatever the kernel has (`KNOWN-ISSUES.md`): against a kernel
without `CONFIG_USB` build the device side only, `make
OBMF_PROFILE=gadget OBMF_GADGET_MTD=n`; without `CONFIG_I2C` add
`OBMF_I2C=n`, without `CONFIG_TTY` `OBMF_TTY=n`, to a build command
of `README.md` that leaves out the memory device modules.

The I2C driver needs `CONFIG_I2C`, the serial driver the tty layer, and
the GPIO driver `CONFIG_GPIOLIB` with `CONFIG_GPIOLIB_IRQCHIP`; out of
tree, `gpio-obmf.ko` is built only against a kernel that has
`CONFIG_GPIOLIB_IRQCHIP`. The SPI driver needs `CONFIG_SPI_MASTER`;
out of tree, `spi-obmf.ko` is built only against a kernel that has it.
`auto_bind_spidev` needs the spidev driver (`CONFIG_SPI_SPIDEV`). The
memory device host needs `CONFIG_MTD`; out of tree,
`obmf_memdev_host.ko` is built only against a kernel that has it. It
and the gadget's `mtd_obmf.ko` are for a bench BMC only: a plain
`make` builds them where the kernel has MTD, and the build commands of
`README.md` leave them out but for its profile examples marked bench
only ("Memory device channels", below). With
`CONFIG_MTD_BLOCK`, an `mtdblock<n>` appears beside each of its MTD
devices: do not use it. `CONFIG_DEBUG_FS` gives the counters,
`CONFIG_DYNAMIC_DEBUG` the debug messages at run time, and
`CONFIG_FAULT_INJECTION_DEBUG_FS` the transfer fault injection.

On the USB device, the gadget function needs configfs gadgets
(`CONFIG_USB_CONFIGFS`, with `CONFIG_USB_GADGET` and a USB device
controller driver) and the auxiliary bus, which its Kconfig entry
selects; its MTD driver needs `CONFIG_MTD`. Out of tree,
`usb_f_obmf.ko` is built only against a kernel with
`CONFIG_USB_CONFIGFS` and `CONFIG_AUXILIARY_BUS`, and `mtd_obmf.ko`
only against one that also has `CONFIG_MTD`. Neither needs `obmf.ko`
or any option of the host. `CONFIG_DEBUG_FS` gives the function's
counters, and `CONFIG_NVMEM` the MTD core's nvmem view of the memory.
With `CONFIG_MTD_PARTITIONED_MASTER`, an MTD device held open when its
channel goes offline stays listed until it is closed ("Interfaces to
the kernel and user space").

Out of tree, a kernel without `CONFIG_AUXILIARY_BUS` stops the build
before anything is compiled: "the kernel has no CONFIG_AUXILIARY_BUS:
enable a driver that selects it".

In a kernel tree, `drivers/usb/misc/obmf/Kconfig` has:

| option | type | what |
|---|---|---|
| `CONFIG_USB_OBMF` | tristate | `obmf.ko`; depends on `USB`, selects `AUXILIARY_BUS` |
| `CONFIG_USB_OBMF_LAYOUT_1_0_0` | bool, default `y` | the register layout of OBMF-ICP 1.0.0; `n` builds for the layout of OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026) ("The register layout", below); depends on `USB_OBMF` |
| `CONFIG_USB_OBMF_MEMDEV_HOST` | tristate | `obmf_memdev_host.ko`; depends on `USB_OBMF` and `MTD` |
| `CONFIG_USB_OBMF_MMIO` | tristate | `obmf_mmio.ko`, the MMIO window; depends on `USB_OBMF` |
| `CONFIG_OBMF_DIALECTS` | bool | the dialect support |
| `CONFIG_OBMF_LSTP` | bool | LSTP devices; depends on `OBMF_DIALECTS` |
| `CONFIG_OBMF_KUNIT_TEST` | bool | the KUnit suites; depends on `KUNIT`, selects `DTC` |
| `CONFIG_OBMF_LSTP_KUNIT_TEST` | bool | the LSTP suite; depends on `OBMF_LSTP` |
| `CONFIG_I2C_OBMF` | tristate | `i2c-obmf.ko`; depends on `I2C` and `USB_OBMF` |
| `CONFIG_OBMF_TTY` | tristate | `obmf_tty.ko`; depends on `TTY` and `USB_OBMF` |
| `CONFIG_GPIO_OBMF` | tristate | `gpio-obmf.ko`; depends on `GPIOLIB` and `USB_OBMF`, selects `GPIOLIB_IRQCHIP` |
| `CONFIG_SPI_OBMF` | tristate | `spi-obmf.ko`; depends on `SPI_MASTER` and `USB_OBMF` |
| `CONFIG_USB_F_OBMF` | tristate, no prompt | `usb_f_obmf.ko`; selects `AUXILIARY_BUS`; selected by `USB_CONFIGFS_F_OBMF` |
| `CONFIG_USB_CONFIGFS_F_OBMF` | bool | the `obmf` function of configfs gadgets; depends on `USB_CONFIGFS`, selects `USB_F_OBMF` |
| `CONFIG_USB_F_OBMF_LAYOUT_1_0_0` | bool, default `y` | the register layout of OBMF-ICP 1.0.0 on the device side; `n` builds for the layout of its Errata 1 (3 Dec 2026) ("The register layout"); depends on `USB_CONFIGFS_F_OBMF` |
| `CONFIG_USB_F_OBMF_KUNIT_TEST` | tristate | the gadget function's KUnit suite, built into `usb_f_obmf.ko`; depends on `KUNIT` and `USB_F_OBMF` |
| `CONFIG_MTD_OBMF` | tristate | `mtd_obmf.ko`; depends on `AUXILIARY_BUS`, `MTD` and `USB_F_OBMF` |
| `CONFIG_MTD_OBMF_KUNIT_TEST` | tristate | the MTD driver's KUnit suite, built into `mtd_obmf.ko`; depends on `KUNIT` and `MTD_OBMF` |

In a kernel tree, `drivers/usb/gadget/Kconfig.obmf` and
`drivers/mtd/devices/Kconfig.obmf` hold these entries; a tree that
takes them moves `USB_F_OBMF` beside `USB_F_HID` and the other gadget
entries beside `USB_CONFIGFS_F_HID` in `drivers/usb/gadget/Kconfig`,
and the MTD entries beside `MTD_INTEL_DG` in
`drivers/mtd/devices/Kconfig`.

Out of tree, the `make` switches set the same options:
`OBMF_LAYOUT_1_0_0=n` (the Errata 1 layout; unset or `y`, the 1.0.0
layout), `OBMF_DIALECTS=y`, `OBMF_LSTP=y` (which also sets the dialect
support), `OBMF_KUNIT_TEST=y` (which needs a kernel with `CONFIG_KUNIT`
and `CONFIG_DTC`, and with `OBMF_LSTP=y` adds the LSTP suite), and
`OBMF_DEBUG=y`, which builds every file with `DEBUG`. One variable per
module (`OBMF_CORE`, `OBMF_I2C`, `OBMF_TTY`, `OBMF_GPIO`, `OBMF_SPI`,
`OBMF_MEMDEV_HOST`, `OBMF_MMIO`) chooses whether it is built: `y` builds
it and stops the build if the kernel lacks what it needs, `n` leaves it
out, unset builds it when the kernel can take it; for `OBMF_CORE`,
`OBMF_I2C` and `OBMF_TTY`, "what it needs" is only the core, not
`CONFIG_USB`, `CONFIG_I2C` or `CONFIG_TTY` (above). With `OBMF_LSTP=y`,
the MMIO window also serves an LSTP device's vendor MMIO channel unless
`OBMF_LSTP_VENDOR_MMIO=n` is given; a kernel tree has no option for it
and leaves the channel unserved. `OBMF_PROFILE=memdev-host` builds only
`obmf.ko` and `obmf_memdev_host.ko`, for a bench BMC only ("Memory
device channels", below); a variable on the `make` line wins over the
profile. `OBMF_GADGET` (`usb_f_obmf.ko`) and `OBMF_GADGET_MTD`
(`mtd_obmf.ko`) choose the device modules in the same way;
`OBMF_PROFILE=gadget` builds them only; add `OBMF_GADGET_MTD=n` except
on a bench. The out-of-tree build has no switch for the device KUnit
suites: they run in a kernel tree (the drop's `TESTING.md`, "KUnit: the
gadget function and its MTD driver"; a snapshot's `BRINGUP.md` does not
run them). `OBMF_LAYOUT_1_0_0` chooses their layout as it does the
host's.

The KUnit cases of the function drivers and of the memory device host
are built only when the driver is built into the kernel
(`CONFIG_I2C_OBMF=y`, `CONFIG_OBMF_TTY=y`, `CONFIG_GPIO_OBMF=y`,
`CONFIG_SPI_OBMF=y`, `CONFIG_USB_OBMF_MEMDEV_HOST=y`,
`CONFIG_USB_OBMF_MMIO=y`), so an
out-of-tree KUnit build has none of them. `.kunitconfig` enables every
suite, with the dialects and LSTP. The KUnit build is for test kernels
only: do not load it on a system that drives real devices. The serial
cases that check the kernel log read it from the console tracepoint:
they need `CONFIG_PRINTK` and tracepoints (`.kunitconfig` sets
`CONFIG_FTRACE=y`) and are skipped without them.

### The register layout

OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026) changes where the registers sit:
channel 0's from CONFIG_STATUS on, each channel header's from
CHANNEL_STATUS on (CHANNEL_STATUS and CHANNEL_CONTROL become 2 bytes
each), and the 2-byte fields of a GPIO channel's configuration entry
(Table 77). A device reports the same version in either
layout, and the driver reads nothing that tells them apart: the layout
is chosen when the driver is built, and the host and the device must
use the same one.

| the device's firmware | build the host with |
|---|---|
| built before Errata 1 (3 Dec 2026) | `CONFIG_USB_OBMF_LAYOUT_1_0_0=y` (the default of this drop); out of tree, nothing or `OBMF_LAYOUT_1_0_0=y` |
| built to Errata 1 | `CONFIG_USB_OBMF_LAYOUT_1_0_0` not set; out of tree, `OBMF_LAYOUT_1_0_0=n` |

The bind line names the layout the driver was built for, "(layout
1.0.0)" or "(layout errata1)", and so does a failed discovery. A host
of the other layout than the device's either binds with no channel
(warnings "channel <i>: header gives number <j>, ignored" before the
bind line) or fails its discovery ("discovery failed (layout
<layout>): -EIO"); it writes no channel's CHANNEL_CONTROL then. A
device with a vendor configuration region, or one that pads its offset
table, may show other symptoms. With the Errata 1 layout, a channel's
payload limits count the payload only (Errata 1, Table 65); with the
1.0.0 layout the driver keeps its reading that they count the 4-byte
header (`ASSUMPTIONS.md`). LSTP devices have no such registers and are
not affected. The 1.0.0 option is for the transition: a later drop
makes Errata 1 the default, and the option then goes away.

With the Errata 1 layout the host also switches and resets a memory
device channel as Errata 1 says ("Memory device channels", below).

The gadget function has the same choice,
`CONFIG_USB_F_OBMF_LAYOUT_1_0_0` (out of tree, `OBMF_LAYOUT_1_0_0`),
`y` by default, and must be built for the layout of the host it is
plugged into. It names its layout when it binds ("obmf: OBMF-ICP
register layout 1.0.0" or "... errata1"). A host of the other layout
is expected to bind none of its channels, so its memory device never
comes online.
With the Errata 1 layout a channel's payload limits give the payload,
`max_read_size`, and the functional descriptor's transfer sizes stay
the largest message, header included.

## USB match

`obmf.ko` binds a USB interface with:

- class 0xef, subclass 0x09, protocol 0x01, from any vendor
  (OBMF-ICP over USB 1.0, 5.1);
- with LSTP support: class 0xff, subclass 0x3f, protocol 0x01, on the
  products 0955:cf11, 0424:4940 and 174c:2214, and on any product of
  the vendors 0955, 0424 and 174c. The LSTP support follows LSTP 1.0.

The LSTP 1.0 specification is published with the LSTP module at
https://github.com/NVIDIA/lstp_module.

The match entry chooses the protocol, so an interface cannot be bound
through the `new_id` file; the probe refuses it with `-ENODEV`.

## Device requirements: OBMF-ICP

The interface must have:

- a bulk IN and a bulk OUT endpoint (the first of each is used);
- optionally an Interrupt IN endpoint (the first is used), for the
  notifications only (OBMF-ICP over USB 1.0, 6), such as a GPIO
  Interrupt Notify or Interrupt Notify Datagram (OBMF-ICP 1.0.0, 5.4.1).
  It is read when the functional descriptor's wMaxRdInterruptSize is not
  0 and fits what the endpoint moves in one service interval (OBMF-ICP
  over USB 1.0, 5.2). A device without the endpoint sets
  wMaxRdInterruptSize to 0 and sends its GPIO interrupts on bulk IN; one
  that has it sends no response there (a response there is dropped). A
  device whose wMaxRdInterruptSize exceeds the endpoint's packet size
  ends a message that fills its last packet and is shorter than
  wMaxRdInterruptSize with a zero-length packet (`ASSUMPTIONS.md`; the
  specification does not say);
- the OBMF-ICP functional descriptor (OBMF-ICP over USB 1.0, 5.2) with
  no multimessage support, a version of 1.x, and write and read
  transfer sizes of at least 64 bytes. The host uses at most 4 KiB of
  payload plus the 4-byte header per message (4100 bytes) on every
  channel; a larger declared size is taken, logged once, and the
  host's own messages stay within 4100 bytes.

Messages:

- each bulk transfer carries exactly one message, header included,
  within the transfer sizes of the descriptor;
- a message whose length is a multiple of the endpoint's packet size
  ends with a zero-length packet, in both directions (OBMF-ICP over
  USB 1.0, 6.1). The host sends one;
- every host request gets its response within the caller's timeout, 1000
  ms unless the function driver gives another. The host sends one
  request per channel at a time. After a timeout the device still owes
  the response: the host sends nothing more on that channel until it
  comes, with no time limit, and a request meanwhile fails with `EBUSY`.
  A device that drops a request without answering it holds that channel
  until the USB device is reset or replugged (a new binding of the
  interface ends the hold on the host only: see the item on discovery
  below); on channel 0 no channel can then be switched on, off or reset
  (`KNOWN-ISSUES.md`). The interface's `obmf/state` then reads
  `needs_reset` once a later request is refused;
- every device request the host has read that needs an answer gets
  one, also at the host's unbind, except: a request kept before
  discovery when the bind fails or the interface is unbound before the
  channels are read (below); the requests a channel reset drops, which
  the device drops too; an answer whose send fails, which is logged
  ("answer not sent") and not sent again; and every request once the
  device is stopped or gone. A request that finds no free record is
  owed the default answer, not its function driver's, which the host
  attempts once no request is queued on the channel and the device
  gets only if that send succeeds (a channel reset discards it, as the
  device drops the request with the reset; a disconnect keeps it from
  the device): for a GPIO Interrupt Notify that is
  success though it was dropped, and with more than one
  owed on a channel the answers share one command byte
  (`KNOWN-ISSUES.md`). A device request above its channel's payload
  limit
  is refused with status 0x06 (0x41 on a memory device).
  The limit of a device request is the channel's
  MAX_REQUEST_PAYLOAD_SIZE, and the host's answers stay within its
  MAX_RESPONSE_PAYLOAD_SIZE (Table 65);
- a response may carry more than the fields the host knows: the host
  takes the fields it asked for and drops the rest; a response shorter
  than its fields, or with a payload above the channel's limit, fails
  the request;
- before discovery, the host waits until 1 s passes with no late answer,
  no message for an unknown channel and no early device request, for at
  most about 30 s (an unbind or a suspend ends the wait at once), and
  drops the responses the device still sends for an earlier binding
  meanwhile; the wait does not clear what the device still owes, and a
  retried discovery pass waits the same way. It sends the device no
  `SET_INTERFACE` and no reset, nor does an unbind (which sends only the
  channel switch-offs and default answers), so a device cannot tell a
  new binding from the old one. A device request the device still holds,
  or sends before the host has read the channels, is kept, one per
  channel, and answered after it (a serial device may send it again; a
  GPIO Interrupt Notify Datagram, and on an LSTP device any GPIO
  interrupt, needs no answer and is dropped); if the bind fails, or the
  interface is unbound, before the channels are read, it is not
  answered, and the platform replugs the USB device, or resets it and
  then binds the interface if it has no driver (a reset alone does not
  bind it again) and checks that discovery completed. An answer the
  device sends after the wait can answer a request of the new binding;
  after a request was held or in progress at the unbind or at a
  transport failure, the platform replugs the USB device, or resets it
  and then, if the interface has no driver (no `driver` link under
  `/sys/bus/usb/devices/<interface>/`), binds it, and checks that
  discovery completed, instead of only binding again (a reset alone does
  not bind an unbound, released or never bound interface;
  `KNOWN-ISSUES.md`);
- requests and answers of different channels can follow each other on
  the bulk OUT endpoint without waiting for one another: each is its
  own bulk transfer (OBMF-ICP over USB 1.0, 6). The time a message
  waits on the endpoint behind other channels' messages counts against
  its timeout, so a device that takes messages off the bus slowly
  makes busy channels time out (`ASSUMPTIONS.md`);
- after a bulk OUT stall, the host sends one
  `CLEAR_FEATURE(ENDPOINT_HALT)` for the burst; the messages queued
  behind the stalled one are cancelled before the clear and are not
  sent again (OBMF-ICP over USB 1.0, 8.2; `ASSUMPTIONS.md`);
- a device whose firmware stops taking bulk OUT data may NAK it, stall
  it or keep taking it: each host send is bounded by its own timeout
  whichever it does (`ASSUMPTIONS.md`).

Channel 0 (OBMF-ICP 1.0.0, 5.15):

- answers MMIO Short Reads and Short Writes (5.3) with the 2-byte head
  of Table 5 before the data; a response without the head is taken.
  The first one in a binding is logged and
  counted. The host's reads ask at most
  62 data bytes (64 bytes of payload with the head), anywhere in the
  device header, the channel header offsets, the channel headers and
  their configuration data;
- has a device header with major version 1;
- has, for each channel, a header whose CHANNEL_NUMBER is the
  channel's index, at an offset after the offset table, not
  overlapping another channel, with at most 32 KiB of configuration
  data, and ending within the 32-bit configuration space; all channels
  together within 256 KiB;
- keeps the device header unchanged while the host reads it; a
  device that changes it is read again, at most three times in one run
  of discovery (the run after a late response counts again), and not
  again once a read that failed ends more than 30 seconds after that
  run began;
- comes up with each channel it wants used already enabled and with a
  valid configuration, as set during manufacturing ("pre-configured in
  Manufacturing and always enabled", OBMF-ICP 1.0.0, 4.3 step 3, p22),
  except a channel the host switches: the driver uses only channels
  whose CHANNEL_STATUS has CONFIG_VALID and whose CHANNEL_CONTROL has
  CHANNEL_ENABLE (with the Errata 1 layout, whose CHANNEL_STATUS has
  CHANNEL_ENABLED). The host switches only a channel the device consumes
  (DEVICE_ROLE 1) whose type a function driver of the host serves: today
  a memory device channel (4.3 step 2a, p22). It keeps such a channel
  when it finds it off (with the Errata 1 layout, one whose
  RUNTIME_CONFIG_SUPPORTED reads 1: below), switches it on with
  CHANNEL_ENABLE when its driver is ready to serve and off when the
  driver unbinds or changes what it serves, and may reset it with
  CHANNEL_RESET (below); with the Errata 1 layout each switch is an
  apply ("Memory device channels", below). Every other channel's
  CHANNEL_ENABLE is the device's: a device that waits for the host to
  enable a channel of another type, or one it produces, waits for good,
  and the driver leaves the channel out with "channel <n>: not enabled,
  ignored".
- on a memory device channel the host switches, takes a CHANNEL_RESET
  (5.15, Table 65), drops the request it waited for and any it sent
  before it took the reset, and sends none of them, before it answers
  the CHANNEL_RESET write (`ASSUMPTIONS.md`), and sets
  CHANNEL_RESET_DONE within 1 s. A device that answers the write
  first can get the data of another read after the reset
  (`KNOWN-ISSUES.md`), from the reset itself on: with such firmware,
  or firmware whose order is not known, the platform takes no memory
  device read the channel served from its first lost answer on
  (`channel <n>: answer not sent`, or a rise of the interface's
  `events/answer_not_sent`, `events/channel_reset` or
  `events/channel_reset_failed`, which count every one, also those the
  rate limit keeps out of the log, for the whole interface: where the
  log does not name the channel, every memory device channel of the
  interface) as right, whether the reset then succeeds
  or fails, until the USB device was reset or replugged, the image
  committed again and the bytes the device reads checked. With
  the 1.0.0 layout the reset is written in the same write as
  CHANNEL_ENABLE as the host holds it; with the Errata 1 layout it is
  CHANNEL_RESET alone, and the host switches the channel on again after
  it when it has an image committed and the channel is still the host's
  to switch, except after a reset that a suspend, a transport failure or
  the device's loss cut short. The host sends the reset after an answer
  it could not send on that channel once the interface is live (not one
  lost while it binds: `KNOWN-ISSUES.md`), and drops the device's
  requests from then until the reset write is answered.
- reports a channel it wants used as healthy: a kept channel with
  HEALTH_STATUS 3 (not ready) or 15 (channel error), or with
  CHANNEL_ERROR_INDICATOR set, still binds, with the warning
  "channel <n>: health <h>, error indicator <i>" at each bind.

Per channel:

- payload limits large enough for the type's head: at least 3 bytes
  for serial and for GPIO (one line in a request and in a response),
  4 for I2C;
- I2C controller: the configuration data of Table 79, with the bus
  speed index. When its options offer bus
  recovery (BUS_RECOVERY_SUPPORTED), the channel takes the host's
  CLEAR_STATUS and TRIGGER_BUS_RECOVERY writes to its
  CHANNEL_SPECIFIC_CONTROL (Table 69) and sets BUS_RECOVERY_SUCCESS or
  BUS_RECOVERY_FAILED in I2C_CONTROLLER_STATUS within 100 ms.
  The host starts a recovery only after a
  transfer failed with the I2C timeout (0x40) or Bus Busy (0x42)
  status, and only when I2C_CONTROLLER_STATUS shows SDA_LOW_TIMEOUT
  and AUTO_BUS_RECOVERY_ENABLE is clear; it never writes
  AUTO_BUS_RECOVERY_ENABLE, so a device that recovers its bus itself
  sets it and keeps it. Without the option the host starts no recovery
  and writes no CHANNEL_SPECIFIC_CONTROL. The channel's controller is
  the only I2C controller on its bus (`KNOWN-ISSUES.md`): a
  recovery can cut another controller's transfer, whether the host
  starts it, another kernel caller asks the I2C core for it (on any
  channel that offers it, LSTP channels included, whatever
  AUTO_BUS_RECOVERY_ENABLE says) or the device runs its own. On a bus
  shared with another controller an OBMF-ICP channel's configuration
  does not offer bus recovery, and the device's automatic recovery is
  on only where its firmware's author says it is safe there; an LSTP
  channel, which always offers bus recovery to the I2C core, is on a
  bus with no other controller, unless the platform excludes every
  kernel caller of `i2c_recover_bus()` for its adapter as well as an
  unsafe firmware recovery;
- serial: the configuration data of Table 78 (at least its first 7
  bytes), with a nonzero speed, and a request limit that holds at
  least one character. A speed of 0 gives no tty ("line speed 0").
  Data bits outside 5 to 8, stop bits other than 1 or 2, or a parity
  code above 4 give a tty at 8N1, with the warning "unsupported line
  <data bits><parity><stop bits>, using 8N1"; the device keeps running
  its line as it is;
- GPIO: the configuration data of Tables 76 and 77: GPIO_COUNT of at
  most 4096, and one entry per line with an index (bits [11:0] of
  GPIO_INDEX; the reserved bits [15:12] are not read) listed once; a
  line whose direction, default output, drive or bias is out of range is
  left out. The GPIO driver serves channels whose DEVICE_ROLE is
  producer (the device owns the lines).

### Serial channels

The serial driver expects this of a device:

- Answer each host write at once: accept the characters, or refuse
  some or all of them with status 0x00, the NACK bit and the count
  accepted (5.5.2, Table 23). The host sends the rest again 10 ms
  later, with no limit, until the device takes them or the port is
  flushed, hung up or closed. Answer busy (status 0x03) only when
  none of the request's characters was taken: the host sends them
  all again 10 ms later. Use other error statuses only for real
  failures: they drop the characters at once.
- Answer within the wait: the default response timeout (1000 ms) plus
  twice the characters' time on the wire at ten bits a character, the
  same for every request. Without an answer in time the host does not
  send the characters again: it waits for the late answer, however late,
  and nothing else is sent on the channel meanwhile; that answer's count
  says how many characters the device took. At a close, a hangup, a
  flush or an unbind before the late answer, the host forgets the
  characters. Within the binding the late answer is then dropped; after
  an unbind of the interface it reaches the next binding, which drops it
  during its wait before discovery or while no write is in progress, and
  otherwise can take it for the answer to the write then in progress
  (characters lost or sent twice; `KNOWN-ISSUES.md`). A timeout status
  is an answer in time: the characters are sent again 10 ms later. A
  device that took characters it answers with a timeout status gets them
  twice (`ASSUMPTIONS.md`).
- Apply the channel's configured flow-control mode (UART_FLOW_CONTROL,
  Table 78) on its own line, and with XON/XOFF consume the XON and
  XOFF characters it receives there, never forwarding them to the
  host.
- Generate a complete break for each Generate Break request; there is
  no "break off" request.
- Keep a device write that the host refuses, and send it again later.
  The host refuses a write that carries characters while nobody has
  the port open, and any write while its receive buffer is full; such
  a refusal can last as long as the port stays closed. Resend no
  faster than every few milliseconds, and keep the other channels
  going meanwhile. A write with events only is taken while the port
  is closed.
- Send the events of a refused write again with it: the host acts on
  none of them until the write is taken.
- Set the overrun event only for characters lost on their way to the
  host; Carrier Down hangs the tty up unless `CLOCAL` is set.

### GPIO channels

The GPIO driver expects this of a device:

- Keep each line's direction as its configuration gives it; the host
  never asks to change it, and drives only outputs.
- Answer Get Values (5.4.1, Table 19) with the echo and one entry for
  each line asked, in any order, each with data 0 or 1. The host asks
  only for inputs: an output reads the value last set, from its
  default output on.
- Answer Set Values with the echo when it set every line, and with an
  error status otherwise, having set none of them; the host then keeps
  the values set before, which a device that set some of them no
  longer has (`ASSUMPTIONS.md`). A Set with more lines than one
  message carries is split, and stops at the first message that fails.
- Answer Set Interrupt Config (Table 17) with success only for a line
  whose edges it will report, and with an error status otherwise. The host asks for rising,
  falling or both edges, or disable; it never asks for a level.
- Report the edges with an Interrupt Notify or an Interrupt Notify
  Datagram (Table 18) that lists each line that saw its edge, with
  data 0; send nothing for a line after a disable was answered. The
  host answers a Notify before it runs the handlers, and a handler may
  read lines then, so the device must answer GPIO requests while it
  waits for the next answer. One bad entry makes the host refuse the
  whole request, and a Notify is then answered invalid.
- Send no other GPIO request: the host answers the other commands
  invalid.

GPIO interrupts were tested with unit-test fakes only.

### SPI channels

The SPI driver expects this of a device:

- A configuration (Table 84) with 1 to 4 chip selects, a clock of at
  least 20 Hz, 8 bits per word, and mode bits without no chip select, ready,
  dual, quad, octal or a chip select per word; the request and response
  limits larger than the SPI headers (5 and 3 bytes). Otherwise the
  channel gets no controller. The host never writes the
  configuration.
- Write/Read clocks both ways together, with the same length out and
  in (full duplex), and answers with the bytes read.
- The chip select bits of each request are followed: assert before,
  release after, or neither (the chip select stays as it is until the
  next request). A Write with no data and the release bit releases the
  chip select and nothing else; the host may send one after a failed
  transfer.
- An answer within the default wait of 1 s: a transfer is cut to at
  most 400 ms on the wire at the configured clock.

### MMIO channels

An MMIO channel the device produces (DEVICE_ROLE 0) gets the MMIO
window, `/dev/obmf-mmio<id>`, when `obmf_mmio.ko` is loaded. The
device:

- gives the channel's configuration of OBMF-ICP 1.0.0 Table 75, 12
  bytes, with a MMIO_WINDOW_SIZE that is not 0; a shorter
  configuration or a size of 0 gets no node;
- gives a MAX_MMIO_READ_SIZE and a MAX_MMIO_WRITE_SIZE, and channel
  payload limits, that fit at least one transaction in one direction;
  a size of 0 means the channel takes no transaction that way
  (`ASSUMPTIONS.md`); a window that reaches past 4 GiB needs limits
  that fit a Long transaction in the direction too;
- answers each Short or Long Read and Write (5.3, Tables 5 to 14) with
  the 2-byte head of Table 5 before the data, unless the channel's
  response payload limit is 1 byte, within the host's default wait
  of 1 s, and refuses an access it cannot do with address out of range
  (0x40), access denied for privilege level (0x41) or request size not
  supported (0x06), not with invalid (0x01) or permanent error (0x04)
  (`ASSUMPTIONS.md`);
- carries out an aligned access of 1, 2, 4 or 8 bytes as one access of
  that width (`ASSUMPTIONS.md`); the window splits no such access when
  its limit for that direction (for a Long transaction, from 4 GiB on,
  its own limit) is 8 bytes or more (`TESTING.md`, "MMIO window"; in a
  snapshot, `BRINGUP.md`, "MMIO window"; says how to access a device
  with a smaller limit).

`ASSUMPTIONS.md` lists the readings the window takes where the
specification leaves a point open, and what each needs of a device.

### Memory device channels

The memory device host serves a memory device channel the device
consumes (DEVICE_ROLE 1, OBMF-ICP 1.0.0, 5.12, Table 59). It is for a
bench BMC only: a plain `make` builds `obmf_memdev_host.ko` where the
kernel has MTD, and the build commands of `README.md` leave it out
(`OBMF_MEMDEV_HOST=n`; in a kernel tree `CONFIG_USB_OBMF_MEMDEV_HOST`
unset) but for its profile example `OBMF_PROFILE=memdev-host`, marked
bench only; an upgrade deletes a copy an earlier build installed before
the install and rebuilds any initramfs that held it; and it is built
only for a BMC whose boot command line, module options and aliases,
initramfs, mounts and crash-log or UBI configuration the integrator
controls and has checked. Its MTD device takes the channel's name, or
for a channel with no name, one that is not valid UTF-8 or one holding
a character below U+0020 or U+007F, the parent's,
`obmf.memdev_host.<id>`, and the lowest MTD device number free. On
that BMC no storage consumer selects it, by name, number, block or
character device number or path, an option under a module alias, a
mount or `block2mtd`. The checks in `TESTING.md`, "Memory device
host" (in a snapshot, `BRINGUP.md`, "Memory device"), help there
and clear no board (`ASSUMPTIONS.md`); a
`blacklist` line in a `.conf` file of `/etc/modprobe.d/` is an
optional extra control, not a fallback. The host expects this of a
device:

- the channel's name (CHANNEL_NAME) is one no storage consumer on the
  host selects (above), checked as the device actually sends it, again
  after the device is reconfigured or replaced;
- the channel's configuration data gives its size, erase size and
  largest read; a size the host cannot serve, or a largest read of 0,
  fails the driver's probe with an error line. A channel declared
  writeable is served read only, with one warning;
- the device sends Memory Reads (Table 61), one at a time on the
  channel. Before the first image a channel the host switches is off,
  unless it was on before the bind and the switch-off at bind was put
  off or failed; a read that comes while the host has no image is
  answered busy;
- the device answers the host's channel 0 writes that switch and reset
  the channel, a reset write only once it has dropped the channel's
  pending requests (above). A switch-on it refuses or does not
  answer is tried 5 times, 200 ms apart, then logged;
- with the Errata 1 layout: the channel reports RUNTIME_CONFIG_SUPPORTED
  1 for the host to switch it (with 0 the device switches it, and a new
  image is put in place while the device may read it); a switch is
  CHANNEL_ENABLE written with APPLY_CONFIGURATION, which the device
  completes within 1 s and reports in CHANNEL_ENABLED; while another
  party's configuration change is pending the host writes nothing and
  checks again from 200 ms up to every 10 s; a device that never
  clears APPLY_CONFIGURATION leaves the switch pending
  (`KNOWN-ISSUES.md`).

## Device requirements: LSTP

The interface has no functional descriptor. Each message is one bulk
packet, at most 512 bytes, and each endpoint's packet size is at
least 64 bytes; no zero-length packets are sent. Channel 0 is the
management channel of LSTP version 1, read with READ_CONFIG. A
channel's configuration is read up to offset 0x7fff and cut there
with a warning, and all channels together are read within 256 KiB.
Every response wait is at least 1000 ms. A configuration ends at the
first slice shorter than asked; a GPIO table ends at an empty slice,
so a device answers a read at the end of a table with no data. A
configuration answered with an error status after its first slice
ends there; busy, or an error on the first slice, leaves the channel
out. A channel may end at most 683 slices short, and a discovery pass
at most 5461; past either, the channel is left out with "over
budget".

I2C, UART, GPIO and SPI channels get function devices, and, out of
tree unless the build gives `OBMF_LSTP_VENDOR_MMIO=n`, the vendor MMIO
channel (LSTP 1.0, 4.7) gets the MMIO window: a window at base 0 of
0xffffffff bytes, whose transactions the channel's limits size; the
device answers a read with at least the bytes asked (fewer is a
malformed answer, `EPROTO`), and an offset its firmware does not map
with an error status (`ASSUMPTIONS.md`). No Interrupt IN endpoint is
read on an LSTP device. An I2C write-read is one byte shorter on the
wire than in OBMF-ICP form and a plain write three; the adapter's
write limit is that of a write-read. An I2C configuration needs at
least its first byte, the speed; the fields it lacks read as 0. The
UART configuration starts with the bytes of OBMF-ICP Table 78, needs
at least those 7, and follows the serial rules above: the host sends a
write again that the device answers `LSTP_NACK` (0x04), `LSTP_BUSY`
(0x03) or `LSTP_TIMEOUT` (0x02), and drops one answered with another
error status. The host refuses a device write with `LSTP_NACK`. A GPIO
table (LSTP 1.0, 4.3.1) gives the lines, a line's index its position
across the table's blocks; an output with LED support is left out of
the GPIO chip. GET_VALUE is answered with the states in the order of
the request. SET_IRQ_CONFIG carries one line; an IRQ_EVENT lists lines
whose offsets fit 12 bits, each with a state of 0 or 1, which the host
checks and does not use. An SPI configuration (LSTP 1.0, 4.2.1) needs
at least its first 5 bytes, the device count and the clock; the fields
after them are not used (`ASSUMPTIONS.md`). A shorter one leaves the
channel out, with one warning ("short config"). More than two chip
selects are cut to two, with one warning. SPI requests use the chip
select bits of LSTP 1.0, 4.2.2; no posted write is sent. LSTP SPI is
taken as mode 0 and 8 bits per word (`ASSUMPTIONS.md`).

## Gadget function requirements: the USB device and its host

The gadget function runs on a USB device controller with configfs
gadgets. It needs:

- one bulk IN and one bulk OUT endpoint, with packets of 64 bytes at
  full speed, 512 at high speed and 1024 at SuperSpeed;
- one `obmf` function per gadget. It may be linked into several
  configurations, and keeps one set of channels; a second `obmf`
  function fails to bind.

From the host that reads it (OBMF-ICP 1.0.0 and OBMF-ICP over USB
1.0), it expects:

- channel 0 reads and writes as MMIO Short Reads and Short Writes
  (5.3). A Short Read of up to 64 data bytes is never refused for its
  size; a longer one is answered up to the transfer size less 6 bytes.
  Every answer starts with the 2-byte head of Table 5;
- CHANNEL_ENABLE set on a memory device channel once the host can
  serve its memory (4.3 step 2a), and cleared when it stops: the
  device's MTD device exists only while it is set;
  in the Errata 1 layout, each written with APPLY_CONFIGURATION, as
  the Errata asks, and the MTD device exists only from such an apply
  that enables the channel to one that disables it or a reset;
- an answer to each Memory Read within 1 s: the data, or BUSY with no
  payload while the host has no image (the reader gets `EBUSY`), or
  0x41 for a read too large (the function halves its reads, down to
  64 bytes). Any other status fails the read with `EIO`;
- one request outstanding per channel: an answer after the 1 s is
  still taken as the end of the device's wait, and dropped; a host
  that never answers keeps the channel waiting until it resets the
  channel or the interface, or the link goes;
- for a host that resets a channel (CHANNEL_RESET, Table 65): the
  function drops the read in flight and sends it again, up to 5 times;
  a reset that leaves CHANNEL_ENABLE set keeps the MTD device.
  In the Errata 1 layout a reset leaves the channel
  disabled: the read fails with `ENODEV`, the MTD device goes, and the
  host enables the channel again with an apply to bring a new one,
  unless a suspend, a transport failure or the device's loss cut the
  reset short.

The function refuses a host's run-time configuration change
("Run-time configuration" in `ARCHITECTURE.md`): the configfs
attributes are the configuration. Our memory device host sends no
change; in the Errata 1 layout its switches are
applies of the configuration in force, which the function takes.

## Describing function devices: device tree, ACPI, software nodes

A firmware node is optional. Without one, an I2C channel still gets
its adapter, and clients can be added from user space; a serial
channel still gets its tty, and a GPIO channel its GPIO chip. A node
gives the I2C clients on the channel's bus, a `clock-frequency` to
check, properties a udev rule can read for a serial port, the GPIO
chip's node for consumers of its lines, the SPI clients on the
channel's bus, or a way to leave a channel unused. I2C controller,
serial, GPIO, SPI and memory device channels are looked up.

The node of a channel is a child of the USB interface's node. On
device tree and with software nodes, it is the child named `i2c` for
an I2C channel, `serial` for a serial channel, `gpio` for a GPIO
channel, `spi` for an SPI channel or `memdev` for a memory device
channel the device consumes (the name before any `@`) whose `reg` is
the channel number. A child with that `reg` and
another name is ignored with the warning
"channel <n>: node <name> ignored", where `<name>` is the node's name
with its unit address, for example `spi@1`. On ACPI, it is the child
of the interface object whose `_ADR` is the channel number (see the
ACPI example).

A node that is disabled (`status = "disabled"`), or an ACPI object
whose `_STA` says it is not present, means the channel gets no
function device.

A serial channel's node belongs to its function device,
`obmf.serial.<id>`, whose add uevent carries it. The tty below it has
no node of its own. The port is not registered through serdev, so a
device described below a serial node (a Bluetooth or GNSS chip, for
example) is not bound; user space can still open the tty.

A GPIO channel's node belongs to its function device, `obmf.gpio.<id>`,
which is the GPIO chip's parent, so the chip takes that node as any
GPIO chip takes its own: consumers refer to its lines through it, and
`gpio-line-names` in it replaces the names the device gives. A
consumer that takes a line as an interrupt from device tree needs the
node to be an interrupt controller with two cells (the line and the
edge). Only the match of the node to the function device is tested
(KUnit); consumers through a node are not tested yet.

An SPI channel's node belongs to its function device,
`obmf.spi.<id>`, and the SPI controller takes it. On device tree the
clients are its child nodes, with `reg` the chip select and
`#address-cells = <1>`, `#size-cells = <0>` in the channel's node, as
for any SPI controller; on ACPI they are the devices whose
`SpiSerialBus` resource names the channel's object. A client must ask
for the channel's mode and a clock at or above the channel's, and for
no chip select setup or hold time, or it is refused at setup. SPI
clients through a firmware node are not tested yet.

If an I2C channel's node has `clock-frequency`, it must equal the bus
speed in the channel's configuration; otherwise the I2C probe fails with
"clock-frequency <n>, channel runs at <m>". The driver cannot set the
speed.

The I2C clients are the child nodes of the channel's node, or of its
`i2c-bus` child if it has one, as for any I2C adapter on device tree.
On ACPI they are the devices whose `I2cSerialBus` resource names the
channel's object. The speed given in that resource is not checked.

The examples below are derived from the code. The
same layout, with an I2C and a serial channel, was tested with drop 5
in an arm64 virtual machine (`CHANGELOG.md`, drop 5), not on a board;
it was not run again for this drop. `1234` and `5678`
stand for the device's vendor and product IDs.

### Device tree example

The USB device on port 1 of a hub or root hub, configuration 1,
OBMF-ICP on interface 2; channel 1 is an I2C controller with an
EEPROM at 0x50, channel 2 is a serial channel, and channel 3 is an
I2C controller left unused:

```dts
device@1 {
	compatible = "usb1234,5678";
	reg = <1>;
	#address-cells = <2>;
	#size-cells = <0>;

	interface@2 {
		compatible = "usbif1234,5678.config1.2";
		reg = <2 1>;
		#address-cells = <1>;
		#size-cells = <0>;

		i2c@1 {
			reg = <1>;
			clock-frequency = <100000>;
			#address-cells = <1>;
			#size-cells = <0>;

			eeprom@50 {
				compatible = "atmel,24c02";
				reg = <0x50>;
			};
		};

		serial@2 {
			reg = <2>;
		};

		i2c@3 {
			reg = <3>;
			status = "disabled";
		};
	};
};
```

The interface node follows the kernel's USB device binding
(`Documentation/devicetree/bindings/usb/usb-device.yaml`). For a
device with one configuration and one interface, and a device class
of 0 or 9, the USB core uses the device node for the interface too;
the channel nodes then go directly below `device@1`.

### ACPI example

A USB interface has no ACPI companion of its own: the USB core gives
it the companion of its USB device, which is the object of the port
the device is plugged into. So the driver looks for an interface
object below the port object: the child whose `_ADR` is the
interface's `bInterfaceNumber`. The channel objects are children of
the interface object, with `_ADR` = the channel number. A device with
a single interface still needs the interface object, with `_ADR` 0.
The same device on root hub port 1, with the same three channels:

```asl
Scope (\_SB.PCI0.XHC.RHUB.HS01)
{
  Device (IF02)
  {
    Name (_ADR, 2)

    Device (CH01)
    {
        Name (_ADR, 1)
        Name (_DSD, Package () {
            ToUUID ("daffd814-6eba-4d8c-8a91-bc9bbf4aa301"),
            Package () {
                Package () { "clock-frequency", 100000 },
            }
        })

        Device (EE50)
        {
            Name (_HID, "PRP0001")
            Name (_DSD, Package () {
                ToUUID ("daffd814-6eba-4d8c-8a91-bc9bbf4aa301"),
                Package () {
                    Package () { "compatible", "atmel,24c02" },
                }
            })
            Name (_CRS, ResourceTemplate () {
                I2cSerialBusV2 (0x50, ControllerInitiated, 100000,
                    AddressingMode7Bit, "\\_SB.PCI0.XHC.RHUB.HS01.IF02.CH01",
                    0x00, ResourceConsumer, , Exclusive, )
            })
        }
    }

    Device (CH02)
    {
        Name (_ADR, 2)
    }

    Device (CH03)
    {
        Name (_ADR, 3)
        Method (_STA, 0) { Return (0) }
    }
  }
}
```

The path of the port object depends on the platform's ACPI tables.
Interface and channel objects are matched on `_ADR` alone; their names
are free. On a USB hub that carries OBMF-ICP on one of its own
interfaces, the hub's port objects are also children of the hub's
object, with `_ADR` 1, 2, and so on. An interface object with `_ADR`
0 does not collide with them, but one with the number of a port does
(`KNOWN-ISSUES.md`).

### Software nodes

A platform driver or a board file can attach software nodes to the
interface. The rules are those of device tree: a child named `i2c`,
`serial`, `gpio`, `spi` or `memdev` with a `reg` property equal to the
channel number, and the I2C clients below an `i2c` child.

## Interfaces to the kernel and user space

On the USB interface:

- `obmf/name`, a sysfs attribute group with the device name from the
  device header; empty while discovery runs and for a device that
  gives none;
- `obmf/state`, read only: `live`, or
  `needs_reset` while the device needs a reset of the USB device to
  work again ("Lifetime" in `ARCHITECTURE.md`). A change the driver
  samples, against the last value it notified, sends a uevent with
  `ACTION=change` and `OBMF_STATE=<value>` on the interface and wakes
  `poll()` on the file, best effort: a value that changes and changes
  back before the driver's work runs, or a new cause while it stays
  `needs_reset`, sends nothing, and a uevent that cannot be sent is not
  sent again, its value counting as notified; so a consumer reads the
  file when it starts to watch, after each wake and each uevent, and at
  intervals if it takes uevents only. The kernel log has a line at each
  event that sets a cause, which can come again while it holds, and
  none when it ends. A udev rule can match
  `SUBSYSTEM=="usb", ACTION=="change", ENV{OBMF_STATE}=="needs_reset"`.
  `Documentation/ABI/testing/sysfs-bus-usb-devices-obmf` documents both
  files;
- `usb/obmf/<interface>/` in debugfs, with its `events/` directory
  (`ARCHITECTURE.md`, "Counters"), from the bind on.

On the auxiliary bus, one device per function channel, named
`obmf.i2c.<id>`, `obmf.serial.<id>`, `obmf.gpio.<id>`,
`obmf.spi.<id>`, `obmf.memdev_host.<id>` or `obmf.mmio.<id>` in
`/sys/bus/auxiliary/devices/`, each with:

- `name`: the channel name (CHANNEL_NAME, Table 65);
- `channel`: the channel number.

I2C: an I2C adapter, a child of the auxiliary device, named
`<device name>_<channel name>`. It supports plain I2C transfers and
the SMBus commands emulated on them except Quick (no Host Notify and
no block read yet). Its quirks: no zero-length messages, and read and
write lengths up to the channel's payload limits less four bytes.
Only 7-bit addresses. The adapter's timeout covers its retries.

I2C bus recovery: an adapter whose channel offers
it has the I2C core's bus recovery; on an OBMF-ICP device the driver
starts it itself after a failed transfer on a held bus, on an LSTP
device only a kernel driver that calls `i2c_recover_bus()` does ("I2C"
in `ARCHITECTURE.md`). Its
outcomes are counted in the interface's `events/` (`i2c_recovered`,
`i2c_recovery_failed`, `i2c_recovery_no_result`, `i2c_scl_held`,
`i2c_device_recovers`).

SPI: an SPI controller, a child of the auxiliary device, with a
dynamic bus number (`/sys/class/spi_master/spi<B>`), its clients as
`spi<B>.<cs>`. It takes the SPI core's messages with the limits and
refusals of `ARCHITECTURE.md`. With `auto_bind_spidev=1` (out of tree
only, for development and debugging only) and no firmware clients,
each chip select is `/dev/spidev<B>.<cs>`.

Serial: a tty `/dev/ttyOBMF<n>`, with up to 256 ports in the system,
below its auxiliary device, in
`/sys/bus/auxiliary/devices/obmf.serial.<id>/tty/`. Its line settings
are the device's; the host does not write them in this drop
(`KNOWN-ISSUES.md`); termios reports them, with `CRTSCTS` for RTS/CTS
flow control. `TIOCGICOUNT` reports received and sent characters,
breaks, overruns, Carrier Down events (`dcd`) and device writes refused
for a full buffer (`buf_overrun`). Break is supported; modem control
lines are not. The default termios has `CLOCAL` set, so Carrier Down
hangs the tty up only after `stty -clocal`. After a transport failure
the tty is hung up and an open fails with `EIO` until the interface is
bound again. A break fails with `EBUSY` while the port waits for an
answer the device owes. In debugfs, `obmf_tty/<tty>/tx_dropped` and
`tx_stalls` count the characters the port dropped and its stall lines.

GPIO: a GPIO chip, a child of the auxiliary device, labelled
`<device name>_<channel name>`, with one line per GPIO_INDEX up to the
highest the configuration lists; the indices it does not list are
holes. Line names are GPIO_NAME. Each line keeps the direction the
device gives; a request for the other one fails with `EINVAL`. Reading
an output gives the value last set. Inputs give edge interrupts
(rising, falling, both); level types fail with `EINVAL`. No drive or
bias can be set (`KNOWN-ISSUES.md`). The interface's `events/` counts
failed Sets (`gpio_set_failed`), refused interrupt configurations
(`gpio_irq_config_failed`) and interrupt events for lines with no
interrupt set up (`gpio_irq_unused`).


MMIO window: one character device, `/dev/obmf-mmio<id>`, below each
`obmf.mmio.<id>`, root's, mode 0600 (0400 or 0200 for a channel that
takes one direction only), read and written at an offset into the
window, with `window_base` and `window_size` in
`/sys/class/misc/obmf-mmio<id>/`
(`Documentation/ABI/testing/sysfs-class-misc-obmf-mmio`). `TESTING.md`,
"MMIO window" (in a snapshot, `BRINGUP.md`, "MMIO window"), gives how a
call becomes transactions and what each error means. The interface's
`events/` counts kept errors (`mmio_partial`), the device's own requests
on the channel (`mmio_device_write`, `mmio_device_refused`) and its
window status at bind (`mmio_disc_not_ready`, `mmio_disc_size_error`).

Memory device: one MTD device, `/dev/mtd<n>`, below each
`obmf.memdev_host.<id>`, in
`/sys/bus/auxiliary/devices/obmf.memdev_host.<id>/mtd/`, named after
the channel (`/proc/mtd`; with no valid name, after its parent), as
it registers: check those names, and the MTD device numbers the kernel
is set to use, before the module is loaded ("Memory device channels",
above; `ASSUMPTIONS.md`). Find it under its parent, not by its
number or name alone: every channel of one name gives an MTD device of
that name, and with `CONFIG_MTD_BLOCK` an `mtdblock<n>` appears beside
it. Pad the image to the MTD device's size and write every byte of
it through a checked open, not by its path again (once an MTD device
goes, one registered after it can take its number): open it for
reading and check that open, then open it again for writing through
the first and check the write open before a byte goes (`TESTING.md`,
"Memory device host"; in a snapshot, `BRINGUP.md`, "Memory device").
Then close it: the close commits it, and a write of fewer bytes
commits nothing (an erase does not count as written);
a write past the end fails with `ENOSPC`; the image is lost when the
driver unbinds. The interface's `events/` counts refused requests
(`memdev_refused`), reads before the first image (`memdev_not_ready`),
a channel with no image 300 s after bind (`memdev_no_image`) and
failed switches (`switch_failed`). With firmware that answers the
CHANNEL_RESET write first, or whose order is not known, take no read
the device makes of the memory device as right from the channel's
first lost answer on, as "Device requirements: OBMF-ICP" says: from a
`channel <n>: answer not sent`, or a rise of the interface's
`events/answer_not_sent`, `events/channel_reset` or
`events/channel_reset_failed` (each counts for the whole interface:
where the log does not name the channel, take every memory device
channel of the interface), until the USB device was reset or
replugged, the image committed again and the bytes the device reads
checked; neither a reset line nor `obmf/state` reading `live` shows
the reads right (`KNOWN-ISSUES.md`, the reset order).

On the USB device:

- the configfs function `obmf`, `functions/obmf.<name>/`, with
  `obmf_device_name`, `vendor_id` and `device_id`, and one directory
  `memdev.<N>` per channel, `<N>` 1 to 16, with `channel_name`,
  `device_size`, `erase_size` and `max_read_size`. A value out of
  range fails its write (`EINVAL`, `ERANGE` for a channel number out
  of range, `EOVERFLOW` for a name too long); a write or a `mkdir`
  while the function is in a configuration fails with `EBUSY`, and an
  `rmdir` then unbinds the gadget.
  `Documentation/ABI/testing/configfs-usb-gadget-obmf` documents them;
- on the auxiliary bus, one device per online channel,
  `usb_f_obmf.memdev.<I>` in `/sys/bus/auxiliary/devices/`, a child of
  the gadget's device, with `name` and `channel`
  (`Documentation/ABI/testing/sysfs-bus-auxiliary-devices-usb_f_obmf`);
  a udev rule finds a channel by `ATTRS{name}`;
- under it, one read-only MTD device, `/dev/mtd<M>` and
  `/dev/mtd<M>ro`, named after the channel as it registers (by its
  `channel_name`, by default `memdev.<N>`; with an empty one, after its
  parent `usb_f_obmf.memdev.<I>`). `mtd_obmf` is for a bench USB device
  only, as the memory device host is for a bench BMC: a plain `make`
  builds it where the kernel has MTD and the gadget function builds,
  and the build commands of `README.md` leave it out
  (`OBMF_GADGET_MTD=n`, in a kernel tree `CONFIG_MTD_OBMF` unset;
  `ASSUMPTIONS.md`) but for any profile example marked bench only.
  Opening it for writing fails with `EACCES`; a read fails with `EBUSY`
  while the host has no image, `ETIMEDOUT` when the host does not answer
  in 1 s, `ENODEV` once the channel has gone offline, `EINTR` when the
  reader is killed, and `EIO` on any other answer, also when a channel
  reset dropped every try of one Memory Read;
- `usb/<gadget device>/` in debugfs, with its `ch<N>/` directories
  (`ARCHITECTURE.md`, "Counters").
