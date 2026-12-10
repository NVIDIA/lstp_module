# Known issues

What is wrong or missing in this version of the driver, why, and what
closes each item. The numbers are stable: please quote them in
reports. Gaps in the numbering are items already closed, or items
about code that is not in this drop.

## KI-1: a late response after a timeout can answer the next request

- Effect: after a send that timed out, or a transfer that failed after
  the USB core accepted it (KI-48), the channel is not held. If the
  device took that request after all, its late response can complete the
  next request with the same command: a false ACK, or data read from the
  earlier address. On GPIO, a late Set response can complete the next
  Set and hide its refusal, and a late Get response can give stale
  levels. The path is the same for every channel type: on SPI a late
  response can complete the next transfer with the same command and
  size, and on serial the next write. The MMIO window, new in this drop
  (`/dev/obmf-mmio<id>`, and with LSTP devices the vendor MMIO channel
  through it), is one more user: a read can return the data of the
  earlier request's address, a write can be reported done, and a read in
  several transactions can come back shifted by one transaction, with no
  error whenever the late response has a form and length the waiting
  transaction takes (KI-48 gives both forms). A late response with an
  error status fails whatever request waits on the channel with that
  status.
- Changed in drop 6: after a response timeout no timer ends the hold.
  Nothing else is sent on the channel until the late response comes,
  which then answers only the request that timed out, or until a
  disconnect, an unbind of the interface or a transport failure ends the
  hold; a suspend keeps it. The next request waits up to its own
  timeout, then fails with `EBUSY` with nothing sent. In drops 3 to 5
  the hold ended after one default timeout (1 s), and a later response
  could still answer the next request. An unbind of the interface ends
  the hold on the host only: the device is not told and may still send
  the late response, to the next binding (KI-47).
- Why: OBMF-ICP responses carry no tag, so a late response that passes
  the echo and length checks, or carries an error status (which is taken
  before those checks), looks like the right one.
- Until then: send one request at a time and check its errno; scan
  (`i2cdetect`) or poll only where KI-48 is accepted. When a request
  fails with `ETIMEDOUT`, `EIO` or `EPIPE` and is not shown to be a
  device status or a response timeout, take it as a failed USB transfer:
  stop all traffic to the device, every channel, and reset or reconnect
  it before more requests (KI-48 says how, which failures follow their
  own path, and how to check the interface afterwards). (Corrected in
  drop 8: drops 6 and 7 said to treat the channel's later results as
  suspect once its `tx_errors` was above 0.) If `held_refused` keeps
  rising, or `timeouts` rose and the interface is to be bound again,
  reset the USB device or replug it, then check the interface as KI-47
  says: an unbind and bind of the interface, or a reload of the modules,
  is not seen by the device. Within one binding a response timeout holds
  the channel, so `timeouts` alone no longer marks later results as
  suspect.
- Closes when: a send that timed out, and a transfer that failed after
  the USB core accepted it, hold the channel as a response timeout does
  (planned for a later drop, with KI-48's fix).

## KI-2: an open `/dev/i2c-N` delays an unplug or module unload

- Effect: the unplug or unload waits until the file is closed, then
  completes.
- Why: the I2C core waits for open files when an adapter is removed;
  this holds for every I2C bus driver.
- Closes when: not planned. Close I2C tools first.

## KI-4: a device that omits the zero-length packet can merge messages

- Effect: on OBMF-ICP, a message that fills its last packet, from a
  device that sends no zero-length packet after it, merges with the
  next message; both are dropped and counted in `rx_malformed`.
- Why: each IN buffer is the descriptor's read size plus one header.
  OBMF-ICP over USB 1.0, 3.5 (p7) counts the header in that size, so
  the buffer can be sized exactly; that fix is not built yet. (Drop 5
  said the specification leaves this open.)
- Closes when: the IN buffer is sized to the descriptor's read size,
  with a test.
- See AS-2.

## KI-6: serial line settings cannot be changed

- Effect: after `stty` changes the speed or framing, the port shows
  the device's settings again.
- Why: the serial function only reads the line settings; the host's
  write of a channel's configuration is planned as one shared
  configuration write for every function, not built in this drop.
  OBMF-ICP 1.0.0 leaves open whether a host writes a channel's
  configuration; Errata 1 (3 Dec 2026), Issue 6, defines runtime
  configuration writes for a channel that reads
  RUNTIME_CONFIG_SUPPORTED 1. A device that refuses channel 0 writes
  cannot take the change.
- Closes when: the serial function writes the line settings through
  that shared write, and a change the device refuses leaves the port
  showing the device's settings.

## KI-7: no SMBus Host Notify

- Effect: SMBus devices that signal the host with Host Notify are not
  notified.
- Why: left out of this version until a device can enable it.
- Closes when: such a device is available to test with.

## KI-8: no SMBus block read or block process call

- Effect: client drivers that need block reads cannot use them on
  this adapter; byte, word and plain I2C transfers work.
- Why: the specification is ambiguous on the command for a block read
  and on whether the response starts with the byte count. OBMF-ICP
  1.0.0 Errata 1 (3 Dec 2026), Issue 3, names the command "SMBus
  Block Write Read" in Table 26, as Tables 27 and 28 do; whether the
  response starts with the byte count is still open.
- Closes when: the specification says whether the response starts
  with the byte count; then block read, with tests.

## KI-9: only the I2C, serial, GPIO, SPI, MMIO and consumed memory device function drivers exist

- Effect: IPMI, a memory device the device produces, and the other
  channel types (I2C target, I3C, I/O, TPM, RTC) are discovered and
  logged, but get no device. New in this drop: the MMIO window
  (`/dev/obmf-mmio<id>`) for an MMIO channel the device produces. The
  host side of a memory device the device consumes (the host serves an
  image that the device reads) is new in drop 6.
- Why: I2C, serial, GPIO and SPI came first, then the consumed memory
  device and the MMIO window; the other types follow.
- Closes when: each driver is added.

## KI-11: after a real stall, some devices stay stopped until replugged

- Effect: when an endpoint stalls, the driver clears the halt. A
  device whose firmware stops all OUT transfers after a clear-halt
  then needs a replug.
- Why: the driver follows OBMF-ICP over USB 1.0, 8.2 and leaves port
  and device resets to the USB core.
- Closes when: the device firmware keeps working after a clear-halt.
- Since drop 3 the stall is visible: "bulk in stalled", "bulk out
  stalled", "bulk ... clear halt failed: <errno>", and the `events/`
  counters in debugfs. The behaviour is unchanged.

## KI-14: a channel that answers busy during discovery

- Effect: if the device answers BUSY when a channel's configuration is
  read, discovery on an OBMF-ICP device fails ("discovery failed
  (layout 1.0.0): -EBUSY", "(layout errata1)" in a build for Errata 1
  (3 Dec 2026)) and the driver releases the interface, and an LSTP
  device binds without that channel, which is logged as "channel <n>:
  status 0x3, ignored". A replug or a bind of the interface reads it
  again.
- Why: discovery does not retry a busy channel read on either
  protocol, and each keeps its own rule for a failed read.
- Closes when: a decision on whether discovery retries a busy channel.

## KI-15: on a hub, an interface object can collide with a port object

- Effect: under ACPI, if a USB hub carries OBMF-ICP on an interface
  whose number is also one of the hub's port numbers, the interface
  object and that port object have the same `_ADR`, and the channels
  may not be described. Interface 0 is not affected, since hub ports
  are numbered from 1.
- Why: the USB core gives a USB interface no ACPI object of its own,
  so the interface objects sit beside the hub's port objects
  (`REQUIREMENTS.md`, "ACPI example").
- Closes when: the USB core gives interfaces their own ACPI
  companions, or such a device appears and needs another rule.

## KI-17: a GPIO consumer that asks for open drain or open source cannot set the line high

- Effect: a consumer that asks for a drive mode (a firmware flag such
  as `GPIO_OPEN_DRAIN`, or `gpioset --drive`) cannot set the line high
  (open drain) or low (open source). A request that starts the line at
  that level fails with `EINVAL`. A later Set to that level leaves the
  line as it was and logs "Error in set_value for open drain err -22"
  (or "open source"); a kernel consumer's single-line Set returns the
  `EINVAL` from Linux 6.15, while the GPIO character device
  (`gpioset`) and older kernels report success. Push-pull use, the
  default, works. (Corrected in drop 6: drop 5 said such a consumer
  gets `EINVAL` when it sets the line.)
- Why: the driver has no `set_config`, so the GPIO core emulates the
  mode by switching the line to input, and the driver keeps each line
  in the direction the device's configuration gives it: the host
  writes no channel configuration in this drop (KI-71).
- Closes when: a requested drive mode is written to the line with the
  configuration write of KI-71, or a `set_config` accepts one that
  matches the line's own.

## KI-19: LSTP LED pins are not exposed

- Effect: on an LSTP device, an output with LED support is not a GPIO
  line, and a channel of LED pins only gives no GPIO chip. Earlier
  LSTP drivers expose these pins as LEDs.
- Why: LED support is not built yet; the count of pins left out is a
  debug message only.
- Closes when: LED support is built for LSTP with tests, or the limit
  is accepted.

## KI-20: serial input can be lost with no kernel message

- Effect: input is lost in two ways; only the second is logged, since
  drop 3.
  - When the device reports an overrun, the characters are already
    lost on the device. The driver counts the event in `TIOCGICOUNT`
    and inserts a `TTY_OVERRUN` mark, but a reader in raw mode never
    sees the mark. On one USB hub controller with LSTP management, its
    UART looped back and written at the line rate (115200 baud), about
    0.2 to 0.4% of the data was lost this way; paced writes came back
    whole.
  - On the same controller, device writes that the host refuses are
    not sent again. With the reader stopped, input past the host's
    buffer was lost (seen once, in one session). The refusals count
    only in `buf_overrun`. Since drop 3 a refusal when the channel's
    queue of device requests is full logs "channel <n>: device request
    queue full, request refused", rate limited, and the channel's
    `dreq_max_depth` in debugfs shows the queue's highest depth.
- Why: overruns are counted and marked only, and the driver relies on
  the device to send a refused write again (AS-25, AS-57).
- Closes when: why the device request queue fills at the line rate is
  explained. The overrun itself, and a refused write that is not sent
  again, are the device firmware's to fix.

## KI-21: an I2C `clock-frequency` that differs from the channel's speed fails the probe

- Effect: an I2C channel whose firmware node sets `clock-frequency` to
  a value other than the bus speed the device reports gets no
  adapter; the log shows "clock-frequency <n>, channel runs at <m>".
- Why: the host does not write the bus speed in this drop (KI-71), and
  the driver treats the property as a check.
- Closes when: the host writes the speed the property asks for with
  the configuration write of KI-71, and a speed the device does not
  take is reported instead of failing the probe, with tests.

## KI-23: GPIO interrupts take edge triggers only; a level trigger is refused

- Effect: a GPIO input can be an interrupt with a rising, falling or
  both-edge trigger. A level trigger is refused with `EINVAL`, so a
  client whose firmware node asks for a level-triggered interrupt from
  a GPIO line fails to request it and does not probe. A client
  described with an edge trigger works.
- Why: the specification does not say how a device notifies a level
  that stays asserted after the host handled it.
- Closes when: level triggers are served, with that notification rule
  settled and with tests.
- The interrupts were tested only with emulation, in the unit tests,
  whose fake transport plays the device: no run on hardware set up or
  received a GPIO interrupt (the development board's OBMF-ICP firmware
  has no GPIO interrupt support).

## KI-24: a firmware node whose children match no channel gives no warning

- Effect: an interface node (device tree) or object (ACPI) whose
  children name no channel the device has, for example a board
  description in the layout of the older LSTP driver or with wrong
  channel numbers, gets no warning: the function devices bind without
  the board's settings and without their clients.
- Why: the driver does not yet check that each child of the interface
  node was used.
- Closes when: the warning is added (planned with the matching of
  channel nodes by channel name).

## KI-25: on LSTP, vendor, reserved and OEM channel types are dropped

- Effect: an LSTP device's reserved (0x07-0x7E) or OEM (0x7F-0xFF)
  channel, and its vendor MMIO (0x06) channel where the build does not
  serve it, gets no device, is missing from the bind line, and is logged
  once as `channel <n>: LSTP type <t> not supported, ignored`; the other
  channels bind as usual. New in this drop: the out-of-tree build with
  LSTP support serves the vendor MMIO channel through the MMIO window
  (KI-84) unless built with `OBMF_LSTP_VENDOR_MMIO=n`; a kernel tree
  build does not serve it. On an OBMF-ICP device a channel with no
  driver is listed "(no driver)".
- Why: the LSTP translation keeps only the channel types that have an
  OBMF-ICP type.
- Closes when: LSTP keeps those channels and lists them "(no driver)",
  as for OBMF-ICP devices.

## KI-26: the function devices' sysfs attributes have no ABI documentation

- Effect: `name` and `channel` on each function device of the host
  (`/sys/bus/auxiliary/devices/obmf.*`) work, but no
  `Documentation/ABI/` file states their paths, contents and stability.
  The gadget function's memory devices are documented, in
  `Documentation/ABI/testing/sysfs-bus-auxiliary-devices-usb_f_obmf`.
  New in drop 6: the interface's `obmf/name` and `obmf/state` are
  documented, in `Documentation/ABI/testing/sysfs-bus-usb-devices-obmf`;
  in drop 5 `obmf/name` had no entry either.
- Why: the interface's attributes were documented first (`obmf/state` is
  new in drop 6 and came with its entry); the function devices' entry is
  not written yet.
- Closes when: an ABI entry for the function devices' `name` and
  `channel` is written with the documentation.

## KI-27: a discovery running at system suspend can add function devices after their parent is prepared

- Effect: if a system suspend starts while discovery runs (after a
  plug, a module load or a resume, until the channels are read:
  usually seconds, and past 30 s while the device keeps sending device
  requests or changing its header), the kernel can warn
  "parent ... should not be sleeping", and the new function devices
  bind only at resume.
- Why: discovery runs in a work item after probe; the kernel's
  suspend preparation waits for probes, not for that work, which the
  interface's own suspend stops later.
- Closes when: discovery is stopped before the suspend preparation, or
  a suspend during discovery on a device shows no warning. Not seen on
  a device so far.

## KI-28: on LSTP, an I2C bus recovery through the channel interface holds the channel 0 lock for a whole round trip

- Effect: from drop 6 the I2C adapter of an LSTP channel offers the
  channel's bus recovery to the I2C core again, but the driver starts
  none itself on LSTP; only another kernel driver that calls
  `i2c_recover_bus()` on that adapter does. Such a recovery makes every
  other channel's status read or control update on that device wait for
  its reply, up to the default 1 s, longer on a channel held after a
  timeout. In drops 2 to 5 no function driver could start a recovery. In
  drop 1 the same wait, up to 1 s, followed every transfer that failed
  with a timeout or busy status or got no response: its I2C adapter
  offered the recovery on every LSTP channel and the driver started one
  itself.
- Why: the lock covers the channel header's read-modify-write, and on
  LSTP the recovery is the one such update that talks to the device.
- Closes when: the recovery runs outside the lock, with a case that
  shows a second channel does not wait.

## KI-30: a KUnit build of obmf.ko runs its unit tests at each load

- Effect: on a kernel built with the obmf KUnit option, every load of
  `obmf.ko` runs the core's unit tests (the message layer, discovery and
  the USB probe checks, and the LSTP translation when that is built) on
  a fake transport. No real device is touched. The I2C, serial, GPIO,
  SPI and memory device host suites are built only into a kernel that
  has `obmf` and that driver built in, and they run there at boot,
  before user space starts. (Corrected in drop 6: drop 5 said a load
  also ran the I2C, serial, GPIO and SPI suites and showed their fake
  devices to user space.)
- Why: the tests are still inside `obmf.ko`; moving them into their own
  test module is planned.
- Closes when: the tests move to a test module, so loading `obmf.ko`
  runs none.

## KI-33: a bulk OUT stall drops the pending characters of every serial port whose send it catches

- Effect: when the device stalls its bulk OUT endpoint, the message that
  met the stall fails, and so does every message queued on the endpoint
  behind it and every message sent until the halt is cleared, with
  `EPIPE`, although none of those behind it left the host (the message
  that met the stall may have reached the device: KI-48). A serial port
  whose write fails this way drops those characters: "dropped <n> bytes:
  -EPIPE", counted in `events/tx_dropped` and the port's `tx_dropped`.
  With several busy serial ports, one stall drops the pending characters
  of each. Requests on other channels fail too (an I2C or SPI transfer
  with `EIO`); their callers see the error. Before drop 5 only the
  message that met the stall failed, and the others waited behind it.
  Found by reading the code; not seen in a test.
- Why: the driver never sends a message again after a stall, and it
  does not tell the messages that never left the host from the one
  that stalled; whether the host sends a message again after a stall
  is open in the specification.
- Until then: a bulk OUT stall is a finding ("bulk out stalled" in the
  log, `events/out_stalled` above 0); please report it with the
  device's firmware version.
- Closes when: the specification says whether the host resends after
  a stall, and the serial driver sends again the characters that never
  left the host.

## KI-34: on some LSTP firmware the chip select release after a failed SPI transfer is refused

- Effect: after an SPI transfer fails with an error other than `ENODEV`
  or `ESHUTDOWN` (a timeout, an error status, a malformed answer), or
  when a removed client's message finds its chip select still held, the
  driver tries one SPI WRITE with no data and only the de-assert bit to
  release the chip select. The LSTP firmware of the development
  microcontroller board answers it with status 0x01 (invalid), so the
  log has `channel <n>: device error 0x1` and
  `chip select <n> not released: -EIO`, and the channel's
  `status_errors` counts it. The client gets the error of its own
  transfer. Whether the chip select was released is not known; the next
  message asserts it again. Not seen after a successful transfer.
- Why: LSTP 1.0 (4.2.2) gives no minimum size for a WRITE and no other
  request to release a chip select; this firmware does not take a
  WRITE of 0 bytes. See AS-76.
- Until then: the warning after a failed transfer on such firmware is
  expected; a release failure after a successful transfer is a finding.
- Closes when: the specification or the firmware authors say how a
  host releases a chip select, and the firmware takes it.

## KI-35: a serial break on the USB4715 board's LSTP UART succeeds without a break

- Effect: `tcsendbreak()` (TCSBRK) on that serial port returns 0, but
  the device answers the Generate Break with "not supported" (LSTP
  status 0x06) and sends no break. The channel's `status_errors`
  counts one for each break; a debug line gives the status. No data is
  lost.
- Why: LSTP 1.0 (4.5.2) asks a device to ignore an event flag it does
  not support, without an error; this firmware refuses it. The driver
  returns "Operation not supported" for the refusal, which the kernel's
  tty layer turns into success for a port that cannot send a break.
  See AS-73.
- Closes when: the firmware ignores the flag (or sends a break), or
  the tty layer gets a way to report that a port has no break.

## KI-36: GPIO and IPMI responses are matched on bits [3:0] of the command byte only

- Effect (drops up to 5): on a native OBMF-ICP device, a GPIO or IPMI
  response whose command byte differs from the request's only in bits
  [7:4] (a reserved command value) is taken as the answer to that
  request. LSTP devices are not affected; there is no IPMI function
  driver yet.
- Changed in drop 6: the driver compares the whole command byte for GPIO
  and IPMI; such a response fails the request with `EPROTO` and counts
  as a protocol error. A capture on a development board showed its Get
  and Set Values replies echo the whole byte; its Set Interrupt Config
  replies were not captured. With a device that sets any of bits [7:4]
  in that reply, each GPIO interrupt trigger change fails with `EPROTO`:
  a bad response and `cannot configure the interrupt of line <n>:
  -EPROTO` are logged and a protocol error is counted; the line stays
  armed, and its configuration is sent again at the next change.
- Why: OBMF-ICP 1.0.0 Tables 19 and 47 make the whole byte the command.
  Until drop 6 the driver compared bits [3:0], as for SPI (Table 51), so
  as not to break a device that worked before its replies were captured.
- Closes when: a capture of a device's Set Interrupt Config replies
  shows the whole command byte echoed. None exists yet: the
  development board's OBMF-ICP firmware has no GPIO interrupt support,
  so GPIO interrupts were tested only with emulation, in the unit
  tests, whose fake transport plays the device; no run on hardware set
  up or received a GPIO interrupt.

## KI-38: a GPIO trigger change whose bulk OUT fails with a transfer error is taken as refused

- Effect: an in-kernel consumer changes the trigger of its live GPIO
  interrupt (for example rising to falling), and the USB transfer of the
  change fails with a transfer error or a stall after the device took
  it. The driver keeps the old trigger as the device's, so the change
  back is not sent: the consumer gets the other trigger's edges, with
  one logged failure. Rare: it needs a bulk OUT transfer error or stall,
  not a timeout. User space through the GPIO character device is not
  affected: it frees and requests the interrupt again to change an edge.
  Drops 4 and 5 also lost the change back after a timeout or a malformed
  answer; since drop 6 such a change leaves the line's device state
  unknown, so the line's next configuration is always sent.
- Why: a transfer error gives `EIO`, as an error status the device
  answered does, and a stall gives `EPIPE`; on both the driver keeps
  what the device last took, as for an answered refusal.
- Closes when: the transport reports a transfer that may have been
  delivered with its own error, and the GPIO driver sends again after it
  (planned). Accepted for now.
- See AS-62.

## KI-39: the SPI core marks a controller suspended even when its queue did not stop

- Effect: when a system sleep finds an SPI controller whose queue does
  not drain in time, the SPI core aborts the suspend but leaves the
  controller marked suspended, and nothing clears it: synchronous
  transfers then fail until a rebind. It needs an in-kernel client that
  queues messages asynchronously and keeps them queued at suspend, a
  device that stops answering or answers slowly, then a system sleep;
  spidev and SPI flash clients cannot trigger it. Since drop 6 this
  driver clears the mark in its own suspend callback (the fix of KI-32),
  so its SPI controllers are not affected; other SPI controllers with a
  message queue keep the failure when their driver's suspend returns the
  SPI core's error.
- Why: the SPI core marks the controller suspended even when its queue
  stop fails, and the PM core does not resume a device whose suspend
  failed.
- Closes when: the SPI core marks a controller suspended only when its
  queue stopped. A fix of about 5 lines in the SPI core, with patches
  for the controller drivers that ignore the error, is not sent
  upstream: system suspend is outside the platform's scope.

## KI-40: on some LSTP firmware an SPI request gets no answer while serial and I2C are both busy

- Effect: on the LSTP firmware of the development microcontroller (MCU)
  board, with a continuous serial stream and I2C traffic on the same
  device, an SPI transfer times out (`ETIMEDOUT` after about 1 s). The
  chip select release after it finds the channel held for the late
  answer, waits about 1 s more and is refused ("channel <n>: reply owed,
  request refused", then "chip select <n> not released: -EBUSY"; nothing
  is sent). The device answers the SPI request only once the serial
  traffic stops. SPI with only one other busy channel is served. The
  driver drops and counts the late answers; no data is corrupted.
- Why: this firmware serves the serial and I2C requests ahead of a
  pending SPI request: a USB capture showed the request taken and its
  answer 20 s later, right after the serial stream ended.
- Until then: accepted for now. On this firmware an SPI timeout while
  serial and I2C are both busy is expected; SPI is served again once the
  serial traffic pauses.
- Closes when: a firmware that answers each channel while others are
  busy, or a firmware statement on how channels are served.

## KI-42: the MTD core drops the module reference before it calls the driver's `_put_device`

- Effect: at the last close of an MTD device of this driver that was
  already removed while open, the MTD core releases the driver module
  before it calls the driver's release; an unload that completes in that
  window runs the release from freed module text (an oops). It needs
  `/dev/mtdN` held open while its device goes (on the device side the
  gadget function's channel goes offline; on the host the memory device
  host driver is unbound), `rmmod mtd_obmf` (or `obmf_memdev_host`)
  retried, and the last close landing between the two calls. While
  `/dev/mtdN` is open, `rmmod` fails; while the device is still
  registered, the unload waits for a close in progress, so the window
  needs a device already removed. Never seen without a test-only delay
  that widens the window.
- Why: the order of `__put_mtd_device()` in the MTD core since 2023
  (stable 5.15.224 and 6.1.191 on, 6.6 from 6.6.159 at the latest,
  6.8.12; mainline from 6.9 at the latest, to 7.4-rc4), shared by
  every MTD driver with a release.
- Until then: modules built in, or never unloaded, are not affected;
  unload these modules only when no reader runs.
- Closes when: the MTD core calls the release before it drops the module
  reference (a fix of the MTD core has been posted upstream by another
  contributor and tested with this driver).

## KI-45: while the host holds channel 0 for a lost answer to its own request, a memory device cannot be switched on or off

- Effect: the host refuses every later channel 0 request, so switching a
  memory device's channel on or off fails after its retries. The device
  gets no new image, or the host reports "not switched on" while the
  device serves the image. The hold lasts until the late answer comes,
  the host's transport fails, or the interface is unbound or bound
  again. After a lost switch-off, writing again the image served before
  it does not switch the channel back on; writing any other image (the
  one the switch-off was for included) makes the host try the switch
  again, once the late answer has ended the hold; a channel reset may,
  and after a rebind only a whole image written again does. If the late
  answer comes while the switch-off is still being retried, the retries
  go on. Any of these tries can still fail like any switch. If the
  host's transport fails, only binding the USB interface again, and
  then committing an image, helps (binding the memory device driver
  again does not). While the hold lasts, nothing switches the channel
  on.
- Also, in a build for Errata 1 (3 Dec 2026): a switch first reads the
  channel's status and control registers, then applies, then reads until
  the apply completes; the answer lost can be that of any of these. If
  it is the answer to a read before the apply, nothing was written and
  the channel stays as it was. A switch-on lost this way leaves the
  device without the new image, and the host's "not switched on" is
  true; once a late answer has ended the hold, writing the same image
  again makes the host try the switch-on again, which can still fail
  (after a transport failure, only binding the USB interface again and
  then committing the image helps). A
  switch-off lost this way leaves the channel on and the device keeps
  its memory device: during an image change it reads the image served
  before; once the memory device driver has unbound, its reads are
  answered busy (`EBUSY` on the device), and after that driver is bound
  again they stay busy until the hold ends and an image is committed,
  because the new image goes in place only after the channel is switched
  off. If the lost switch-off is the one made as the memory device
  driver binds, on a channel left on before, that binding answers busy
  the same way. If the lost answer is the apply's or a later read's, the
  device may have taken the switch, as above. On a memory device channel
  the host has found reading RUNTIME_CONFIG_SUPPORTED 0, which the
  device switches (KI-53), the host sends no switch, so the hold does
  not stop it: an image committed meanwhile goes in place while the
  device reads, and no switch failure is reported.
- Why: the answer to one of the host's own channel 0 requests is lost
  while the device stays attached: a bulk IN transfer error past the
  host controller's retries, a stall cleared on a device that then drops
  the owed answer, a protocol reset inside the device without a
  disconnect, or a device or host bug. A reboot of the device, a rebind,
  a replug or an unbind does not cause it. The host keeps a channel held
  while an answer to one of its requests is owed, so that a late answer
  cannot answer a later request (see KI-1 and AS-123); only that answer
  or a state edge (a transport failure, the unbind, a disconnect) ends
  that hold. The driver itself does not recover from a lost channel 0
  answer: kept on purpose for now; recovery is the platform's policy.
- Until then: the host logs "channel 0: reply owed, request refused",
  then the memory device's "not switched on" or "not switched off", and
  counts `switch_failed`. From the first refused request until the hold
  ends, the interface's `obmf/state` reads `needs_reset`, with a change
  uevent (`OBMF_STATE=needs_reset`). In a build for Errata 1 (3 Dec
  2026), while a lost switch-off leaves the channel on with the memory
  device driver bound again, or after the switch-off at its bind was
  lost, each busy answer to the device's reads counts
  `memdev_not_ready`, and "no image committed 300 s after bind" follows
  if the hold lasts that long. To recover, unbind and bind the host
  driver, replug, or reset the USB device (after a reset, check the
  interface as KI-47 says: by its current path, its `driver` link, a
  bind only if it has none, then a completed discovery), then commit the
  image; recovery is the platform's policy. The host driver is the one
  of the USB interface: binding the memory device driver alone again
  keeps the hold, in both builds. An unbind and bind ends the hold on
  the host only: an answer the device has not yet sent stays owed; the
  new binding drops it before discovery or, if it comes later, may take
  it as the answer to a channel 0 request of the same form (KI-47); a
  reset of the USB device or a replug ends it on the device too.
- Closes when: the host gets a recovery for a lost channel 0 answer that
  the platform accepts, or the specification defines one. A review of
  the host's resets added none: the driver sends no SET_INTERFACE as a
  reset, and recovery stays the platform's.
- See KI-47.

## KI-47: a rebind of the host's USB interface is not seen by the device, so an answer or a device request owed to the old binding can reach the new one

- Effect: after the host driver is unbound from the USB interface and
  bound again, an answer the device still owed to the old binding can be
  taken by the new one as the answer to a request of the same command
  and size: an I2C or SPI read returns the data of an earlier transfer
  (for I2C possibly of another target), a GPIO read returns old line
  values, a serial write takes an old count so characters are lost or
  sent twice, a memory device switch is reported done before the device
  did it, and each later answer on that channel moves on by one until an
  answer fails its checks. Before discovery the new binding drops the
  answers the device sends until 1 s passes with nothing (so for at
  least 1 s; while answers keep coming, until about 30 s after discovery
  starts, a budget that begins before it reads the channels, the last 1
  s wait ending up to 1 s later). A wrong result needs an answer the
  device sends after that wait has ended, while the new binding has a
  request of the same command and size outstanding on that channel: as
  soon as the channel is used after that wait, seconds after the bind,
  and no later time rules it out. A wrong result was not seen in any
  run.
- Also: since drop 6 the host keeps a device request that arrives before
  it has read the channels (serial input, a memory device read), one per
  channel, and answers it afterwards with the answer of a channel that
  has no driver (for serial input a refusal with nothing taken, so a
  device that keeps the characters may send them again). Serial input
  queued in the device, or arriving in the first seconds after it is
  configured, is no longer lost to a waiting channel; in drop 5 such a
  request was dropped without an answer (counted in `rx_no_channel`),
  and the device channel then waited. If the bind fails, or the host
  driver is unbound, before the channels are read, a kept request stays
  unanswered and its channel waits. The kept request is answered only if
  that answer goes out: on a memory device channel a failed answer at
  bind leaves the channel waiting (KI-60).
- Why: the unbind sends the device no Set-Interface and no reset (the
  interface stays at alternate setting 0); its channel switch-offs and
  default answers end nothing the device owes, so the device keeps what
  it owes. The protocol's answers carry no tag.
- Until then: accepted for late answers. Reset the USB device or replug
  it instead of rebinding when a request was held or in progress: the
  device sees those (the over-USB specification expects a USB reset to
  bring the interface back to an operational state). A rebind ends the
  host's hold only. The same after a failed bind, or an unbind before
  the channels were read, while the device had a request pending. After
  a failed bind or an unbind a reset alone does not bind the interface
  again: reconnect the device, or reset it. After the reset or the
  reconnect, find the device's OBMF-ICP interface by its current path
  (`/sys/bus/usb/devices/<interface>`; `<interface>` is the name in the
  driver's log lines, such as `1-1:1.0` in "obmf 1-1:1.0: transport
  failed: ..."; after a reconnect, the name the device has now) and read
  its `driver` link. If it points to `obmf`, the interface is bound. If
  there is no link and the interface is there, bind it:
  `echo -n <interface> | sudo tee /sys/bus/usb/drivers/obmf/bind`. After
  a bind that fails, with "Device or resource busy" or any other error,
  read the `driver` link again and go on only if it points to `obmf`: a
  busy bind is no proof that the interface is bound (the driver core can
  also refuse a bind busy before the driver's probe runs). If the link
  points to another driver, or there is still no link, stop: the link,
  the bind's error or the kernel log says why. Then check that a fresh
  discovery completed: the interface's `obmf/state` reads `live` and the
  function devices you use are back (their numbers can change). On the
  channel that took a wrong result, the shift ends with a bad response
  (`protocol_errors`) or a late response (`rx_late`); a dropped device
  request counts `rx_no_channel`. `obmf/state` reads `live`: it does not
  flag a held data channel, and the new binding holds nothing. A device
  request kept before the channels were read counts `rx_early`; a failed
  bind that leaves some unanswered prints `<n> device requests not
  answered: reset the device`. That count is taken when the bind fails:
  it includes a GPIO interrupt datagram (on an LSTP device, any GPIO
  interrupt), which needs no answer, and misses a request that arrives
  after it; a resume that fails prints no count.
- Closes when: the host gives the device an edge at bind, or the
  specification states what a device drops at a USB edge the host can
  send.
- See KI-45.

## KI-48: a request whose transfer fails after the USB core accepted it leaves its channel unheld, so a late answer to it can answer the next request; a serial write after a send timeout can be sent twice

- Effect: when the bulk OUT transfer of a request ends in a transfer
  error, a short transfer or a stall, or does not finish within the
  request's wait, the caller gets `EIO`, `EPIPE` or `ETIMEDOUT` and the
  host does not hold the channel. If the device did take that request
  and answers it after the next request on that channel was sent, the
  answer is taken as the next request's: a wrong result where its
  command and size fit, an error where a check catches it. A serial
  write whose send timed out is sent again at the next try: if the
  device did take the first send, its characters reach the line twice.
  The gadget function ends its hold the same way when an IN transfer
  fails or is cancelled. It needs a device that NAKs the bulk OUT for
  the whole wait (a stopped firmware), or a link error during the
  transfer, while the device still takes and answers the request. The
  MMIO window, new in this drop (`/dev/obmf-mmio<id>`, and with LSTP
  devices the vendor MMIO channel through it), is a new user of this
  path: after a failed send, a late answer can complete the window's
  next transaction, so a read returns the data of another address or a
  write is reported done, and a read in several transactions can come
  back shifted by one transaction. On a native OBMF-ICP device the
  window takes an answer in either of two forms: the 2-byte head, whose
  transaction type (read or write, short below 4 GiB or long from 4 GiB
  on) must be the waiting transaction's, then the data asked for; or
  that data alone. Neither names the request, so a late answer to a read
  is taken with no error by the next read of the same size (with the
  head, on the same side of 4 GiB), at any address: the common case of
  repeated register reads. An answer whose whole length is what a
  waiting read asks for is taken as its data, whatever it starts with:
  an earlier answer with its head (a write's head alone, or a read's
  head and data) becomes the data of a later read that asks for exactly
  its length (a 2-byte read's answer, 4 bytes with the head, as the data
  of a 4-byte read). Any other answer fails with `EPROTO`; with LSTP
  devices only an answer shorter than a waiting read is refused: a
  longer one is cut to the read's length, and a waiting write takes any
  answer. A late answer with an error status fails whatever waits with
  that status. The shift need not end after one result: once a request
  has taken the answer of the one before, its own answer is owed with
  nothing held, so while the caller sends each next request before the
  device answers the last (a polling loop), a run of requests can each
  take the answer of the one before. Not seen in any run.
- Why: the host takes no hold when the send of a request fails, whatever
  the failure, although a transfer the USB core accepted may still have
  reached the device; a transfer that ends in a stall is no exception:
  USB does not show that the device did not take the message.
- Until then: accepted for this drop. `tx_errors` of the channel and
  `tx_urb_errors` of the interface (`stalls` for a stall) count the
  failed transfer; a late answer that arrives with nothing waiting
  counts `rx_late`; a wrong-shaped one counts `protocol_errors`. On a
  device where this issue is not accepted, send one request at a time,
  through a call whose errno you see, and check its result before the
  next; scan or poll only where the issue is accepted: a bus scan
  (`i2cdetect`) shows a failed transfer as `--`, as an address that did
  not answer, and goes on to the next address on the same channel, and a
  polling loop sends its next request before a failure can be acted on.
  Take a request that fails with `ETIMEDOUT`, `EIO` or `EPIPE` as a
  failed USB transfer unless it is shown to be one of the cases below.
  On the MMIO window take every call that returns fewer bytes than asked
  as such a failure, unless the bytes returned end exactly at the
  window's end (a call cut there); a short return that came with a
  signal is no exception. Then stop all traffic to the device, on every
  channel, first; keep the result, as possibly wrong; on the MMIO window
  close the file and check the error the close returns (a failed
  transaction's error comes at the next nonzero read or write on that
  open file that reaches the driver's check, or at its close: a call
  whose buffer the kernel rejects first fails with `EFAULT` and leaves
  the error kept; some short returns keep none), and keep the result as
  possibly wrong even when the close succeeds; reset or reconnect the
  device and check its interface, and send no more requests until a
  fresh discovery has completed. Every result on that channel can belong
  to an earlier request, not only the next one, a check made through the
  same channel can take the same shifted answer, and a request on
  another channel of the device can be affected too. These cases follow
  their own path, each only on evidence that belongs to the failed
  request itself: a device status (`EIO`); a response timeout
  (`ETIMEDOUT`), which holds the channel. The lines `channel <n>: device
  error <status>` and `channel <n>: no response in <ms> ms` name a
  channel and a status or a wait, not a request: such a line shows the
  case only when nothing else used that channel (no other program, no
  kernel driver of a device on that bus) between the request and the
  line (`TESTING.md`, "MMIO window"). The channel's debugfs counters
  (`tx_errors`, `status_errors`, `timeouts`) back a case up only when
  read before and after the request with no other traffic on the device;
  a counter or a line that is missing (no debugfs, a line the rate limit
  dropped), or other traffic that could have moved them, never clears a
  failure. Reconnect the device, or reset it and then check the
  interface as KI-47 says: by its current path, its `driver` link, a
  bind only if it has none, then a completed discovery. Before discovery
  the new binding waits until 1 s passes with no late answer, no message
  for an unknown channel and no early device request, for at most about
  30 s; it drops the late answers and keeps an early device request, one
  per channel, to answer later, so the wait does not clear what the
  device still owes. Check a write that may have been carried out by
  another path than the channel (the device's own log or console, a
  vendor tool), above all a register whose effect cannot be undone
  (one-time-programmable memory). On serial, check for characters sent
  twice after a send timeout, and for characters reported dropped that
  reached the line after a transfer error (a short transfer included) or
  a stall.
- Closes when: the host and the gadget function keep the channel held
  after a transfer that failed once the USB core accepted it (a stall
  included) until its answer or a state edge; planned for a later drop.

## KI-49: the host's I2C bus recovery can start on a stale SDA-held status, and on a bus shared with another I2C controller it can cut that controller's transfer

- Effect: an I2C controller channel that offers bus recovery, with the
  device's automatic recovery off, gets a bus recovery from the host
  after a transfer the device fails with a timeout or bus busy while it
  reports SDA held low. The status bit is sticky: one latched earlier,
  even before the driver bound, can start one recovery that was not
  needed. The transfer keeps its own error. On a bus shared with another
  I2C controller, a recovery can cut that controller's transfer. Three
  kinds of recovery reach the bus: the host's own trigger above
  (OBMF-ICP channels only: the host starts none on an LSTP channel); a
  recovery another kernel caller asks the I2C core for
  (`i2c_recover_bus()`), on any channel that offers bus recovery, LSTP
  channels included (the driver offers it on every LSTP I2C channel),
  whatever the device's automatic recovery setting; and the device's own
  automatic recovery, which its firmware runs when it is on.
- Why: the device's SDA-held status is not tied to a transfer, and the
  host's recovery assumes that the channel's controller is alone on its
  bus (kept on purpose for now).
- Until then: before `i2c-obmf.ko` loads with the device present, or the
  device is plugged in with it loaded, make sure the channel is the only
  I2C controller on its bus: the adapter can reach its bus as it
  registers (clients the firmware describes or the I2C core detects). On
  a bus shared with another controller, an OBMF-ICP channel is evaluated
  only with its bus recovery turned off in its configuration (this takes
  away both the host's trigger and the I2C core's recovery on that
  channel) and with the firmware's author saying its automatic recovery
  is safe there. An LSTP channel always offers bus recovery to the I2C
  core and has no setting that turns it off (there only another kernel
  caller starts one): evaluate it on a bus with no other controller,
  unless every kernel caller of `i2c_recover_bus()` for its adapter is
  excluded and the firmware's own recovery is safe there. On a
  single-controller bus, turning on the device's automatic recovery
  stops the host's own trigger (the host then logs "SDA held low, the
  device recovers the bus"), but leaves the I2C core's recovery to
  another caller.
- Closes when: a rule for a stale status is built and the
  single-controller rule for OBMF-ICP 1.0.0 channels is built out or
  revisited. A planned check of the device's multi-controller field
  (LSTP and Errata 1) closes the shared-bus part on those only; until
  that code ships, the rule above holds.

## KI-50: Errata 1 (3 Dec 2026) build: the host's recovery reset of a memory device channel clears another party's pending apply options and lock selection and replaces a configuration it applied but did not commit

- Effect: in a build for Errata 1 (3 Dec 2026), after a lost answer once
  the interface is live (not while it binds: KI-60) the host resets that
  memory device channel (CHANNEL_RESET): a channel it switches, also
  while disabled, and a channel the device switches, after a lost answer
  on it. By OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026), Issue 7, Table 65, the
  reset clears the channel's pending CHANNEL_ENABLE,
  RUNTIME_CONFIG_DISABLE and MANUF_CONFIG_LOCK_REQUEST and reapplies the
  persistent or default configuration: a configuration a tool applied
  and has not committed is replaced (a runtime configuration disable
  included), and a later global commit saves the reapplied one. On a
  locked channel the reset clears the pending request and the enable and
  reapplies the locked configuration, so a runtime override the device
  permitted is replaced too. When it has an image committed, the host
  switches the channel on again after the reset: that switch-on sets the
  enable again, not the pending request. A channel the device switches
  after the reset (KI-53) the host does not switch; its enable stays as
  the device has it. The host's reads of CHANNEL_STATUS clear a
  CHANNEL_RESET_DONE another party's reset set, and another party's read
  during the host's reset makes the host's reset time out. This matters
  only when a tool's flow runs while the driver is bound: through a
  second management path the host does not own, or when the driver is
  bound again between a tool's sessions (KI-54).
- Also: a device that ignores a reset of a disabled channel makes the
  host report a failed reset ("channel <n>: reset failed: <errno>",
  counted in debugfs `events/channel_reset_failed`) and the interface
  state (sysfs `obmf/state`, uevent `OBMF_STATE=`) read `needs_reset`
  until the channel is enabled again and the device's next request is
  answered; a device that still waits for the lost answer then fails its
  reads until a USB reset or a replug, which is also the workaround for
  that case.
- Why: the host keeps its reset after a lost answer (accepted for now),
  and the Errata 1 text has that reset clear the channel's latches.
- Until then: each reset counts in debugfs `ch<n>/channel_resets`
  (under `/sys/kernel/debug/usb/obmf/<interface>/`) and logs "channel
  <n>: reset: <m> device requests discarded", a line rate-limited for
  all devices, so the counter, not the log, shows every reset. For the
  lock flow, as KI-54.
- Closes when: the specification authors state the reset's effect on the
  latches and on a disabled channel; otherwise kept.

## KI-51: Errata 1 (3 Dec 2026) build: the host's switch of a memory device channel is an apply, which takes configuration data another party buffered, and waits while another party's change is pending

- Effect: in a build for Errata 1 (3 Dec 2026), to switch a memory
  device channel the host applies its configuration (CHANNEL_ENABLE with
  APPLY_CONFIGURATION). It does so only when no apply option, lock
  selection or apply, reset or commit of another party is pending in
  CHANNEL_CONTROL or, on a device that supports configuration locking
  and is not yet locked, in CONFIG_CONTROL; otherwise it waits, checking
  at growing intervals up to 10 s. Configuration data another party
  wrote but has not applied cannot be read back and would be applied by
  the host's apply; a write by another path between the host's check and
  its write is not detected; the host's reads of CHANNEL_STATUS clear a
  CHANNEL_RESET_DONE another party is waiting for. On such a device a
  bind can also fail with "channel 0 changed during discovery" if
  another party applies or commits during the host's discovery. If
  CHANNEL_SPECIFIC_CONTROL is configuration buffered until an apply (the
  specification does not say), an I2C bus recovery the host starts
  during a tool's flow on that channel writes the applied control bits
  over the tool's.
- Why: under Errata 1 a channel is switched on or off only by an apply,
  and an apply takes every buffered configuration write of the channel.
  The host keeps switching through an apply, with a check before it
  (accepted for now).
- Until then: the first switch that finds another party's change pending
  logs "channel <n>: switch deferred, other party's change"; while it
  stays pending, at most once a minute "channel <n>: still deferred
  after <s> s, <c> checks" (seconds since the first, checks so far).
  Each check that finds the change pending counts in debugfs
  `ch<n>/switch_deferred` (under
  `/sys/kernel/debug/usb/obmf/<interface>/`). An image committed
  meanwhile is served once the switch goes through; the deferral is not
  reported as a failed switch. For the lock flow, as KI-54.
- Closes when: the specification authors say whose buffered data an
  apply takes; otherwise kept.

## KI-52: Errata 1 (3 Dec 2026) build: a memory device channel is left on at unbind when another party's configuration change is pending

- Effect: in a build for Errata 1 (3 Dec 2026), if another party's
  configuration change is pending when the driver unbinds (checked at
  the unbind itself), the host does not switch the memory device channel
  off; it logs one line that it left the channel on. The channel stays
  as the device has it; no switch failure is reported. A switch-off that
  finds the host's own channel reset or apply not yet done also leaves
  the channel as it is, with no line, counted in debugfs
  `ch<n>/own_reset_pending` or `ch<n>/own_apply_pending`. A channel
  that reads RUNTIME_CONFIG_SUPPORTED 0 is switched by the device
  (KI-53): at bind and at unbind the host writes no switch to it and
  logs no such line.
- Why: the host does not apply over another party's pending change, also
  at unbind, and the unbind does not wait for that change.
- Until then: "channel <n>: left on, other party's change pending", once
  per unbind; the same line when the memory device driver binds and
  finds the channel left on by an earlier binding. There is no
  workaround in the driver: keep other parties from changing the
  channel's configuration while the driver unbinds.
- Closes when: kept on purpose for now; a design change would bring a
  bounded wait at unbind.

## KI-53: Errata 1 (3 Dec 2026) build: a memory device channel without runtime configuration is switched by the device, so an image swap happens in place and a channel disabled at bind is not served while the driver stays bound

- Effect: in a build for Errata 1 (3 Dec 2026), a memory device channel
  whose runtime configuration is not available (RUNTIME_CONFIG_SUPPORTED
  = 0), at bind or later while the driver is bound, is switched by the
  device, not by the host: an image committed while the device reads
  replaces the old one in place; a channel the device has disabled when
  the driver binds is not served while the driver stays bound. After a
  lost answer on it once the interface is live the host resets such a
  channel (KI-50); if a reset the device confirms makes its runtime
  configuration available again, the host switches it from then on.
- Why: Errata 1 lets a host enable or disable a channel only where
  RUNTIME_CONFIG_SUPPORTED = 1. The driver serves such a channel as one
  the device switches rather than refuse it (accepted for now).
- Until then: "channel <n>: runtime configuration not available", a
  warning given once for the channel while the driver is bound (at bind
  it may repeat once per discovery pass), and a count in debugfs
  `ch<n>/device_switched` (1 after a bind that finds it so). A channel
  the device has off at bind logs "channel <n>: not enabled, ignored"
  and gets no memory device. There is no workaround in the driver; where
  the device's firmware allows it, do not disable runtime configuration
  on a memory device channel, so that the host switches it.
- Closes when: the specification authors say whether a host may switch
  such a channel; otherwise kept.

## KI-54: Errata 1 (3 Dec 2026) build: the host's switch of a memory device channel changes the applied configuration of an unlocked channel on a device not yet locked, so a later global commit locks what the host applied

- Effect: in a build for Errata 1 (3 Dec 2026), on a device that
  supports configuration locking and is not yet locked (CONFIG_STATUS
  MANUF_CONFIG_LOCK_SUPPORTED = 1, MANUF_CONFIG_LOCKED = 0), a channel
  whose configuration is not locked (CHANNEL_STATUS CONFIGURATION_LOCKED
  = 0) can have its applied configuration changed by the host: switching
  the memory device channel on or off is an apply (OBMF-ICP 1.0.0 Errata
  1 (3 Dec 2026), Issue 7, Table 65). This also happens when the driver
  binds again and switches the channel off at publish, for example after
  a tool re-attaches it (USBDEVFS_CONNECT). A global commit after that
  locks the configuration the host applied, not the one the tool
  applied. On a channel that reads RUNTIME_CONFIG_SUPPORTED 0 the
  device switches the channel (KI-53) and the host makes no switch;
  there only the host's reset after a lost answer changes the applied
  configuration (KI-50).
- Why: under Errata 1 an apply changes the channel's applied
  configuration, and the host keeps switching on such devices rather
  than stop (accepted for now).
- Until then: keep the driver unbound and not re-attached through the
  whole manufacturing and lock flow, from the first configuration write
  to the global commit (unbind it, and do not let the tool or udev
  re-attach it until then), and check CHANNEL_STATUS CHANNEL_ENABLED,
  RUNTIME_CONFIG_SUPPORTED and CONFIGURATION_LOCKED after the commit.
- Closes when: kept on purpose for now; the specification authors may
  say whether a host that is not the manufacturing tool should avoid
  applies before the device is locked.

## KI-55: 1.0.0 build: each CHANNEL_CONTROL write of the host carries MANUF_CONFIG_LOCK_REQUEST as 0, which may drop a lock selection a tool made while the driver was bound

- Effect: in a build for the 1.0.0 layout each CHANNEL_CONTROL write of
  the host (the switch of a memory device channel it switches, on and
  off, and that channel's reset after a lost answer) carries
  MANUF_CONFIG_LOCK_REQUEST (bit 3) as 0. If a device takes a 0 there as
  deselecting the channel, a lock selection a manufacturing tool made
  while the driver was bound is dropped before the tool's global commit,
  and the channel stays unlocked.
- Why: the specification does not say what a 0 write of the bit does,
  nor what a read of the bit returns, so the host cannot keep it.
- Until then: run the manufacturing flow, selection through global
  commit, with the driver unbound from the interface, and check
  CHANNEL_STATUS[CONFIGURATION_LOCKED] after the commit.
- Closes when: the specification authors, who have been asked, say what
  a 0 write of the bit does.

## KI-56: Errata 1 (3 Dec 2026) build: a device whose APPLY_CONFIGURATION never clears after the host's apply timed out leaves the memory device switch pending with no report

- Effect: in a build for Errata 1 (3 Dec 2026), when the host switches a
  memory device channel and the device does not clear
  APPLY_CONFIGURATION within the host's wait, the host keeps waiting for
  that apply: later switches of the channel are put off while the bit
  reads 1 and are retried in the background. A device that never clears
  the bit leaves the switch pending for good (an image not served, or
  not swapped) with no log line and no switch-failed report.
- Why: after the wait the apply stays marked as the host's own, and a
  switch put off for it is not counted as a try, so the switch never
  reaches its retry limit and is never reported as failed.
- Until then: the channel's `own_apply_pending` counter in debugfs
  grows.
- Closes when: a rate-limited line while the host's own apply stays
  pending, and a switch-failed report after a bound, are added (planned
  for a later drop).

## KI-58: after a lost answer, a device that answers the channel reset write before it resets can have a read from before the reset answered after it, so each later read of the same size gets the data of the one before

- Effect: after the host fails to send its answer to a memory device
  request once the interface is live (not while it binds: KI-60), it
  resets that channel (CHANNEL_RESET) and treats every request of the
  channel that arrives after the device's answer to that write as new.
  This driver needs a device to drop the channel's pending requests, and
  send none of them, before it answers the CHANNEL_RESET write; the
  specification does not set this order. A device that answers first and
  resets later can have a read it sent in between answered
  after the reset: the device takes that answer for its next read, and
  each later read of the same size then gets the data of the read before
  it, until a size differs or the channel is reset again. Both register
  layouts. The gadget function of this driver resets before it answers.
  It needs a transfer error on an answer the device in fact received
  (seen once in a test run as one stray answer, not as wrong data,
  with the error injected and a device model that answers the write
  first), on a device whose firmware answers the
  CHANNEL_RESET write before it drops the channel's requests. The
  wrong data persists and no counter shows it.
- Why: the specification reports the reset's completion apart from the
  answer to the write (CHANNEL_RESET_DONE), so a device may answer the
  write, send a read, and only then reset; a memory read answer carries
  no address or tag.
- Until then: the line `channel <n>: reset: <m> device requests
  discarded` shows that the reset ran; nothing shows the wrong data.
  With firmware whose order is not known, or known to answer the
  CHANNEL_RESET write first, do not trust a memory device read the
  channel served from its first lost answer on (`channel <n>: answer not
  sent`, the reset's trigger, or a rise of the interface's
  `events/answer_not_sent`, `events/channel_reset` or
  `events/channel_reset_failed`, which count every one, also those the
  rate limit keeps out of the log, but for the whole interface: where
  the log does not name the channel, take every memory device channel of
  the interface as affected): a wrong read can come at the reset itself,
  before the `channel <n>: reset` line, which comes after the host
  serves the channel's requests again. Neither that line, its absence
  nor `obmf/state` reading `live` shows that the bytes are right. Before
  trusting the memory device's reads again, reset or replug the USB
  device, commit the image again, and check the bytes the device reads.
  A failed reset (`channel <n>: reset failed`, `obmf/state` reading
  `needs_reset`) needs the same. Firmware known to answer the write
  first makes this issue High: tell us, and its fix comes first in a
  later drop.
- Closes when: the host holds the requests that arrive between the
  answer to the reset write and the reset's completion, and drops or
  reports them (planned for a later drop).
- See AS-123.

## KI-59: Errata 1 (3 Dec 2026) build: a memory device switch on that the device reports with CHANNEL_ENABLED 1 and CONFIGURATION_VALID 0 is taken as done and not retried

- Effect: in a build for Errata 1 (3 Dec 2026), a switch on of a memory
  device channel that the device reports with CHANNEL_ENABLED 1 and
  CONFIGURATION_VALID 0 is taken as done: the driver logs `channel <n>:
  health <h>, error indicator <i>`, counts `events/channel_health`, and
  does not retry or report a failed switch. A device that does not serve
  a rejected configuration then does not serve the image until the host
  switches the channel on again: at a commit of a different image, at
  the first commit after the driver is bound again, or after a channel
  reset of its own (a commit of the image already served switches
  nothing); a later bind refuses the channel while CONFIGURATION_VALID
  still reads 0. The host's own switch writes no configuration data: a
  device that follows the specification rejects it only when another
  party left configuration data buffered (KI-51), or when a channel
  reset reloads a configuration that is not valid.
- Why: after the apply the host checks only that CHANNEL_ENABLED reads
  as asked, while the specification calls this status a rejected apply;
  discovery refuses a channel with the same status, so the two checks
  disagree.
- Until then: once the configuration is corrected, commit a different
  image, or unbind and bind the host driver and then commit the image;
  run configuration tools with the driver unbound from the interface.
- Closes when: a switch on needs both bits set and otherwise fails and
  is retried like any other failed switch (planned for a later drop).

## KI-60: an answer to a memory device request that fails to go out while the host is still binding schedules no channel reset, so the device's reads on that channel wait until a USB reset or replug

- Effect: if the host's answer to a memory read the device sent while
  the host driver was binding fails to go out (the host logs `channel
  <n>: answer not sent` during the bind or right after it), the host
  does not reset that channel, and the device's reads on it wait until
  the USB device is reset or replugged. `obmf/state` reads `live`. The
  same after a system suspend that ends the bind, when the answer fails
  while suspended; then the host also drops the device's later requests
  on that channel (`reset_dropped`). It needs a USB transfer error on
  the answer, inside a short window at the end of the bind; not seen in
  a test or device run, shown by a probe that forces the order.
- Why: the host resets a memory device channel after an answer it could
  not send only while the interface is live or suspended; an answer that
  fails after the host has read the channels and before the interface is
  live schedules none.
- Until then: `channel <n>: answer not sent` and the channel's
  `tx_errors` at bind, with no `channel <n>: reset` line after it. Reset
  or replug the USB device when that line appears at bind; after a
  reset, check the interface as KI-47 says: by its current path, its
  `driver` link, a bind only if it has none, then a completed discovery.
- Closes when: an answer lost before the interface is live resets the
  channel once it is live (planned for a later drop).

## KI-61: the out-of-tree build selects the core, I2C and serial modules against a kernel without USB, I2C or TTY, so a plain `make` on such a kernel fails

- Effect: the out-of-tree build chooses `obmf.ko` whatever the kernel
  has, and `i2c-obmf.ko` and `obmf_tty.ko` whenever it chooses the
  core. Against a kernel without `CONFIG_USB`, `CONFIG_I2C` or
  `CONFIG_TTY`, a plain `make` queues all three, and `OBMF_I2C=y` or
  `OBMF_TTY=y` is accepted without the subsystem; the build then fails
  (not run: read from the build's module selection). A kernel for a
  USB device only (gadget support without `CONFIG_USB`) is one such
  kernel. Both register layouts.
- Why: the out-of-tree selection does not carry the dependencies of the
  in-tree Kconfig entries (`drivers/usb/misc/obmf/Kconfig`).
- Until then: on a kernel without `CONFIG_USB`, build the device side
  only: `make OBMF_PROFILE=gadget OBMF_GADGET_MTD=n` (or `make
  OBMF_CORE=n OBMF_GADGET_MTD=n`); on a kernel without `CONFIG_I2C`,
  add `OBMF_I2C=n`, and without `CONFIG_TTY` `OBMF_TTY=n`, to a build
  command of `README.md` that leaves out the memory device modules.
- Closes when: the out-of-tree selection carries the dependencies of the
  in-tree Kconfig entries (planned for a later drop).

## KI-62: the out-of-tree build selects the gadget function on any kernel with configfs gadgets, and the function needs the kernel's private `drivers/usb/gadget/configfs.h`, so a plain `make` against kernel headers without it fails

- Effect: the out-of-tree build chooses the gadget function
  (`usb_f_obmf.ko`, and `mtd_obmf.ko` with it on a kernel with
  `CONFIG_MTD`) whenever the kernel has `CONFIG_USB_CONFIGFS` and
  `CONFIG_AUXILIARY_BUS`, and the function includes
  `drivers/usb/gadget/configfs.h`, a header of the kernel's source tree.
  A kernel header package can lack it (the one the kernel's own
  packaging builds carries nothing under `drivers/`), and against such
  headers a plain `make`, and `make OBMF_PROFILE=gadget`, stop in the
  gadget function's compile (not run: read from the build's module
  selection and the include). Both register layouts. It takes a build
  against such headers of a kernel with configfs gadgets.
- Why: the out-of-tree selection checks the kernel options the gadget
  function depends on, not the header its build needs.
- Until then: against a kernel header package build the host side only,
  `make OBMF_GADGET=n OBMF_GADGET_MTD=n OBMF_MEMDEV_HOST=n`; build the
  device side against the configured source and build tree of the
  device's kernel.
- Closes when: the gadget function is chosen only when the header is
  there, or the build stops with a message that says why (planned for a
  later drop).

## KI-63: a bulk IN halt the device signals just before a software unbind is still cleared during the unbind, and a failing clear is reported, counted and retried there

- Effect: when the device stalls its bulk IN endpoint shortly before a
  software unbind of the host driver (the device still attached; the
  host clears a halt 250 ms after the stall), the host can send one more
  clear-halt request for that endpoint after it has stopped reading.
  Nothing is read or lost. If that request fails, the host logs `bulk in
  clear halt failed: <err>`, counts `in_clear_halt_failed` and
  `rx_urb_errors`, and tries again 250 ms later until the unbind stops
  the transport. Ten bulk IN errors in a row before that stop, the stall
  included, log "transport failed: -EIO, device stopped" during the
  unbind, and a memory device channel whose reset was due then drops the
  device requests left on it instead of answering them (not seen in any
  run: read from the code). It takes a bulk IN stall just before an
  unbind through sysfs or `rmmod`, and a device that then fails the
  clear-halt request.
- Why: the recovery work that clears a bulk IN halt does not check that
  reception has stopped, and the unbind disables it only when it stops
  the transport, after it has answered the device requests already read.
- Until then: the signs are "bulk in stalled", then during the unbind
  "bulk in clear halt failed". The lines and counts of such an unbind
  need no action; if "transport failed" appears during an unbind, reset
  or replug the USB device before the driver binds again; after a reset,
  check the interface as KI-47 says: by its current path, its `driver`
  link, a bind only if it has none, then a completed discovery.
- Closes when: the halt is not cleared once reception has stopped
  (planned for a later drop).

## KI-64: an answer begun before a memory device channel reset that fails can, sent after the failure, end the failure's mark, so `obmf/state` reads `live` again

- Effect: after a memory device channel reset fails (`channel <n>: reset
  failed: <err>`), `obmf/state` reads `needs_reset` until an answer on
  that channel is sent or a later reset succeeds. An answer to a device
  read that the host began before the reset and that finishes going out
  only after the reset failed ends it too, so `obmf/state` reads `live`
  again although nothing begun after the reset was answered (not seen in
  any run: read from the code). The log line stays. It takes a failed
  channel reset while the host is answering a read on that channel, the
  answer delayed past the reset's write (and, in the 1.0.0 build, its
  wait for the reset to complete).
- Why: the host ends the failure at the end of an answer's send, not
  only for an answer begun after the reset began.
- Until then: take a failed reset from the `channel <n>: reset failed`
  line or a rise of the interface's `events/channel_reset_failed` (the
  line is rate-limited; the counter is the interface's, not the
  channel's), not from `obmf/state` alone; what KI-58 says for a failed
  reset applies.
- Closes when: only an answer begun after the reset began ends the
  failure (planned for a later drop).

## KI-65: a bulk IN resubmission the USB core refuses while the host controller goes away is counted in `rx_urb_errors` and retried

- Effect: when a USB host controller stops before the USB core
  disconnects the devices under it (the controller's driver unloaded, or
  the controller failed), the host counts each refused resubmission of a
  bulk IN transfer in `rx_urb_errors` and tries again 250 ms later,
  until the USB core marks the device gone, which it does before it
  disconnects the device; a refusal after that is not counted. These
  refusals count with the other bulk IN errors since the last transfer
  received: at ten in a row the host stops the device and logs
  "transport failed: -EIO, device stopped". The window is short, so
  that takes other bulk IN errors just before it or a slow removal
  (each retry can count two refusals, one per bulk IN transfer). The
  send side counts no refusal of a stopped host controller; a refusal
  because an endpoint was disabled while the device is still attached
  is counted on both sides. No data is lost, and the refusals log no
  line of their own (not seen in any run: read from the code). It
  takes a host controller removed, or failing, with the device
  attached.
- Why: the receive path leaves only a killed transfer's refusal and a
  gone device's refusal uncounted; the send path also takes a stopped
  host controller, and a disabled endpoint of a device marked gone, as
  the device's end.
- Until then: do not read `rx_urb_errors` counted while a host
  controller went away, or a "transport failed: -EIO, device stopped"
  line logged then, as the device's errors; the device goes with its
  controller, and nothing else is needed.
- Closes when: the receive path takes those refusals as the device's
  end, as the send path does (planned for a later drop).

## KI-66: before the host has read the channel table, a kept device request whose first byte is 5 is replaced by a later request on its channel whatever the channel's type, as a GPIO Interrupt Notify Datagram would be

- Effect: before the host has read the device's channel table, it keeps
  one device request per channel and answers it once the table is read;
  a second request on the same channel is dropped, unless the kept one
  may need no answer: one with no payload, or one whose first byte is 5,
  the GPIO Interrupt Notify Datagram command. The byte test applies on
  every channel type, so a serial request whose Operation/Event byte is
  5 (Transmit overrun and Generate Break, OBMF-ICP 1.0.0 Table 22) is
  replaced the same way. Either way one of the two requests is answered,
  with the channel type's default answer (on serial a NACK with nothing
  accepted), and the other gets none; the answer differs only when the
  later request has no payload: the device then gets the answer for an
  invalid request instead of the NACK, counted in `rx_malformed`. A
  request on an I/O channel (Sequential Port I/O Write 32-bit, Table 52)
  or on an I3C channel (IBI Notification, Table 35, sent on bulk IN) can
  start with 5 too; this driver serves neither type. On an IPMI, memory
  device, MMIO, I2C or SPI channel 5 is reserved (Tables 46, 61, 5, 26,
  31 and 50), and a device that sends reserved bits and values as 0
  does not start a request with it. OBMF-ICP devices only (not seen in
  any run: read from the code).
  It takes a device that sends a second request on a serial, I/O or I3C
  channel before the host has answered the first (OBMF-ICP 1.0.0 allows
  one outstanding request per channel), while the host is still reading
  the channel table.
- Why: the channel's type is not known before the table is read, and the
  rule that lets a GPIO datagram give way reads the first byte alone.
- Until then: none needed with a device that waits for each answer
  before its next request on a channel.
- Closes when: only a request on a GPIO channel gives way on its first
  byte (planned for a later drop).

## KI-67: the gadget logs a refused Channel 0 apply but does not count it

- Effect: in the Errata 1 build the gadget function refuses an apply of
  a Channel 0 configuration other than the one in force
  (CONFIGURATION_VALID 0, the name in force kept) and logs "obmf:
  channel 0: configuration change refused", rate limited, but counts
  nothing for it; a refused apply on another channel is counted in that
  channel's `apply_rejected`. The refusal itself works. The 1.0.0 build
  is not affected. It takes a host that writes OBMF_DEVICE_NAME and
  applies a name other than the one in force.
- Why: the Channel 0 refusal has a log line and no counter.
- Until then: count the log line; refusals past its rate limit leave no
  trace.
- Closes when: a counter is raised with the line (planned for a later
  drop).

## KI-68: an output line not set since the bind reads back its default output instead of failing

- Effect: before an output line is first set after the host driver binds
  the interface, a read of the line returns the default output its
  channel configuration gives (GPIO_DEFAULT_OUTPUT: 1 for High, 0 for
  Low and Hi-Z), not an error. The device may drive another level: one
  an earlier binding set (an unbind and bind of the interface, or a
  reload of the modules, is not seen by the device: KI-47), or one it
  kept across its own reset with GPIO_OUTPUT_PERSIST_STATE 1. The read
  asks the device nothing and drives nothing; once the line is set in
  this binding it reads the value set, as before. Both register layouts.
  It takes a read of an output line after a bind and before the line is
  set.
- Why: the driver takes each output's value from its default output when
  it binds; that a read fails until the first set is decided but not
  built yet.
- Until then: set an output line before relying on a read of it; after a
  bind, take an output's read as unknown until this binding has set the
  line.
- Closes when: a read of an output line not set since the bind fails
  (planned for a later drop).

## KI-69: the channel counter `rx_replaced` never counts

- Effect: each channel's debugfs directory has a counter `rx_replaced`,
  which always reads 0: no code counts it. It was meant for device
  requests that overwrite an earlier one not yet delivered, on a channel
  whose requests replace each other; the driver has no such channel, so
  no event goes uncounted. Both register layouts. It takes reading the
  channel counters in debugfs.
- Why: the counter was added with the core's counters before the path it
  was meant for, and that path was not built.
- Until then: ignore `rx_replaced`.
- Closes when: the counter counts where a device request is replaced, or
  it is removed (planned for a later drop).

## KI-70: after a failed or timed-out GPIO set, the lines read back their last accepted values instead of failing

- Effect: after a GPIO Set Values that fails or times out, a read of the
  output lines it named returns the value set before it, with no error.
  The device may have taken part of the message (Errata 1 status 0x43)
  or all of it after the host stopped waiting, so the pin can be at
  another level. From Linux 6.17 the failed Set's own error reaches
  its caller; before 6.17 the GPIO core's set callback returns nothing,
  so only the log line "cannot set line" shows the failure. Both
  register layouts.
  It takes a read of an output line after a Set of it failed or timed
  out.
- Why: the driver keeps a line's value only when a Set succeeds; that
  the lines of a failed Set read as unknown is decided but not built
  yet.
- Until then: after a failed Set, set the line again before relying on
  a read of it.
- Closes when: after a failed or timed-out Set, a read of its lines
  fails until a later Set of them succeeds (planned for a later drop).

## KI-71: the host does not write channel configuration: an SPI device needing another mode or a lower clock, and a GPIO direction change, are refused

- Effect: the host uses each channel as the device's configuration
  gives it and writes no setting of its own. An SPI device (or a spidev
  user) whose mode differs from the channel's, or whose maximum clock is
  below the channel's clock, fails setup with -EINVAL; a request to
  change a GPIO line's direction fails with -EINVAL, and a line's drive,
  bias or debounce cannot be set. Devices that match the device's
  configuration are not affected. The serial line settings (KI-6), the
  I2C clock (KI-21) and open drain or open source GPIO requests (KI-17)
  are parts of the same gap. Both register layouts.
  It takes an SPI device or a GPIO consumer that needs a setting the
  device's configuration does not give.
- Why: writing channel configuration through Channel 0 is decided but
  not built yet.
- Until then: provision the device's channel configuration with the
  mode, clock and line settings the board's devices need.
- Closes when: the host writes and applies the configuration a device or
  consumer needs, through one write service on Channel 0 (planned for a
  later drop).

## KI-72: a GPIO read answer with a reserved value fails the whole read instead of leaving that line out with a warning

- Effect: if a device answers a GPIO Get Values with a reserved value in
  a line's data (above 1), the whole read fails with -EPROTO and the
  channel's `protocol_errors` counts it, so the other lines of the same
  message are not returned either. A channel whose DEVICE_ROLE is a
  reserved value is left unused, as it should be, but no warning says
  so. None of our devices sends such values. Both register layouts.
  It takes a device that sets a reserved data value in a Get Values
  answer.
- Why: the driver checks the answer as one message; leaving only that
  line out, with a warning, is decided but not built yet for this
  answer (a reserved value in the channel configuration already leaves
  its line out, with a warning).
- Until then: none needed with a device that answers 0 or 1; GPIO reads
  that fail with -EPROTO while `protocol_errors` rises point to such a
  device.
- Closes when: such an entry leaves only its line unread, with a
  warning, and a reserved role draws a warning (planned for a later
  drop).

## KI-73: channel firmware nodes are matched by channel number and class name only; a node that names its channel is not used

- Effect: a channel's firmware node (a devicetree child node, or an ACPI
  object) is used only when its `reg` (or `_ADR`) is the channel's
  number and, outside ACPI, its node name is the channel's class
  (`gpio`, `i2c`, `serial`, `spi` or `memdev`); a node with the
  channel's number and another name is left out with the warning
  "channel <n>: node <node> ignored". A node that selects its channel
  by name with a `channel-name` property, and no number, matches no
  channel, so the function device gets none of its properties or
  children, and no warning says so (KI-24). Board descriptions that
  select channels by number, the form the documents describe, are not
  affected. Both register layouts.
  It takes a board description that selects a channel by name.
- Why: matching a node by the channel's name is decided but not built
  yet.
- Until then: select each channel by its number.
- Closes when: a node may select its channel by `channel-name` as well
  as by number (planned).

## KI-74: a serial device write the host refuses is not logged, and one refused while the port is closed is not counted

- Effect: the host refuses a device's serial write that has characters
  while the port is closed, and one that does not fit the tty buffer;
  it answers so that a device that keeps the write can send it again. A
  refusal for want of room counts in the port's `buf_overrun`; a
  refusal while the port is closed counts nowhere, and neither logs a
  line. A device that does not send a refused write again loses its
  characters with no trace in the log, and while the port is closed
  with no trace at all. Both register layouts.
  It takes a device that writes serial data while the port is closed, or
  faster than the reader drains it, on firmware that does not send a
  refused write again.
- Why: counting and logging each refusal when it happens is decided but
  not built yet.
- Until then: keep the port open while the device may send, and watch
  `buf_overrun` (TIOCGICOUNT).
- Closes when: each refusal is counted and logged, ratelimited, when it
  happens (planned for a later drop).

## KI-75: the gadget answers a Channel 0 read past its registers with status 0x01 instead of 0x40

- Effect: the gadget function answers a Channel 0 Short Read whose
  address or end lies past its register space with status 0x01
  (invalid command or parameter), where the specification's Channel 0
  codes give 0x40 (address out of range). This holds for a read whose
  answer fits one message: a longer read is answered 0x06 (request
  size not supported) first, wherever it points, and keeps that
  answer. The read is refused either way; nothing is read or changed.
  Both register layouts.
  It takes a host or a test tool that reads Channel 0 past the gadget's
  registers.
- Why: the gadget's Channel 0 handler answers every malformed read with
  one status; the out-of-range status is not built yet.
- Until then: none needed; take 0x01 on such a read as out of range.
- Closes when: such a read is answered 0x40 (planned for a later drop).

## KI-76: a GPIO Interrupt Notify that meets a full device-request queue is answered success and dropped, and the log says "request refused"

- Effect: a GPIO channel in use holds at most 19 device requests the
  host has not taken yet, fewer when the host cannot allocate a record
  at that moment. When a GPIO Interrupt Notify finds no record, the host
  does not deliver it, so no handler runs for its edges, but it owes the
  Notify the default answer, success: a device that receives it takes
  the interrupt as delivered and does not send it again. The request
  work tries that answer once no request is queued on the channel, so
  after those queued before it and any that arrive before it is tried; a
  channel reset can discard it, and a disconnect or a failed send keeps
  it from the device. The host logs
  `channel <n>: device request queue full, request refused`, rate
  limited, though nothing was refused (`TESTING.md`, where it explains
  the line, and `ARCHITECTURE.md`, where it describes owed answers,
  point here). The lost Notify counts in the channel's debugfs
  `rx_dropped`, and in `default_answers` once its answer is tried (sent
  or not); `dreq_max_depth` reads 19 when the queue was full, not when
  an allocation failed first; and the interface's
  `events/device_request_queue_full` counts the event. A Notify
  Datagram, and an LSTP device's GPIO interrupt, is dropped the same
  way, with "request dropped" and no answer (AS-66). Both register
  layouts. It takes a device that sends more GPIO Interrupt Notify
  requests or Notify Datagrams on one channel than the host holds before
  the host takes them, as while a handler reads lines over USB:
  Datagrams can fill the records while a single Notify waits for its
  answer. A device that waits for each Notify's answer before it sends
  the next, and sends no Notify Datagrams on that channel, does not.
- Effect, more than one answer owed: when several requests on one
  channel find no record and wait for an answer, each of those answers
  carries the command byte of the last request owed when that answer
  is sent, so the device gets answers that do not echo its requests.
  On a GPIO channel the
  status follows that byte: a Notify owed beside a request with another
  command (a reserved one, for example) gets that command's byte and
  its error status, or that request gets success with the Notify's
  command. On a memory device channel whose device is the consumer, an
  owed read and an owed write are both answered busy with one of the
  two commands. It takes a device that sends a request that waits for
  an answer before its earlier one on the channel is answered, which
  OBMF-ICP 1.0.0 does not allow (Table 1, item 15: one outstanding
  request per channel), while the queue is full. This part was in
  every earlier drop too.
- Why: a request that waits for an answer and finds no record gets the
  channel's default answer, and for a Notify that is success; the line
  has one word for every request that waits for an answer. The channel
  keeps a count of the answers it owes and one command byte for all of
  them.
- Until then: have the device wait for each Notify's answer before it
  sends the next, and send no Notify Datagrams on that channel. The
  counters are clues, not proof: `events/device_request_queue_full`
  counts every channel of the interface, and the channel's `rx_dropped`
  also counts a Datagram no driver took. The line
  `channel <n>: device request queue full, request refused` names the
  channel; on a GPIO channel it means a request that waits for an
  answer, a Notify unless the device sent a command it may not send, was
  dropped and owed the default answer, not that the answer reached the
  device or that the device sent too fast (an allocation failure gives
  it too). It is rate limited, so a count of these lines is a lower
  bound.
- Closes when: the line says an acknowledged Notify was dropped; a full
  queue answers a Notify busy, or the success answer is kept by a
  recorded decision; and each owed answer carries its own request's
  command (planned for a later drop).

## KI-78: on some USB device controllers, a receive transfer cancelled on a link that stays up waits for the host to select the interface again

- Effect: the gadget function has two receive (OUT) requests. One of the
  current interface setting that the USB device controller gives back
  cancelled, shut down or aborted (`-ECONNRESET`, `-ESHUTDOWN`,
  `-ECONNABORTED`) while the interface stays selected is not queued
  again until the host next selects the interface. Once both have ended
  so (on lpc32xx one DMA error may be enough: after it, lpc32xx does not
  start the next queued request), the function receives nothing: the
  host's requests to it go unanswered, so its reads of the memory device
  time out, until the host selects the interface again (a
  `SET_CONFIGURATION` or `SET_INTERFACE` that succeeds, as at a
  re-enumeration), or the gadget is unbound and bound again; a bus reset
  alone, without that selection, leaves the device unconfigured. The
  function has no counter or log line for the waiting requests; the
  lpc32xx and Xilinx controller drivers log the DMA error itself. Both
  register layouts. It takes a controller that ends one transfer with
  such a status on a link that stays up: by reading, dwc3 after a bus
  error on the transfer (`-ECONNRESET`), lpc32xx after a DMA error on a
  data endpoint (`-ECONNABORTED`) and the Xilinx controller after a DMA
  error on a bulk OUT endpoint (`-ECONNRESET`). The gadget function is
  validated for aspeed-vhub only, by these checks only: a reading of the
  mainline aspeed-vhub driver, KUnit with a stand-in controller and a
  USB/IP software controller (`CHANGELOG.md`, drop 7); confirmation on
  the target hardware is pending. aspeed-vhub and dwc2 give these
  statuses only when the device disconnects or stops, when the endpoint
  is disabled, or for a dequeue, which the function does not issue: a
  selection follows, or the function is gone. Not seen in a run.
- Why: this is the rule that fixed KI-77 in drop 7: a request given back
  so is not queued from its completion, so the drain of a controller
  that empties the endpoint with these statuses ends. Nothing yet queues
  it again from outside the completion while the interface stays
  selected.
- Until then: on such a controller, when reads of the gadget's memory
  device time out while the link is up, reconnect or re-enumerate the
  device so that the host selects the interface again (a
  `SET_CONFIGURATION` or `SET_INTERFACE` that succeeds, or an unbind
  and bind of the gadget); a bus reset alone, without that selection,
  leaves the device unconfigured.
- Closes when: such a request is queued again from process context
  while the interface stays selected, and counted (planned for a later
  drop).

## KI-79: on dwc3, the Xilinx controller and PXA25x, a receive transfer given back inside the queue call can hang the gadget function on its own lock

- Effect: the function queues its receive (OUT) requests while it holds
  its own lock, with interrupts off. Some controllers can give a request
  back inside that queue call, from the same thread, which the gadget
  interface does not allow: dwc3 when its Start Transfer command fails
  with an error other than `-EAGAIN`, on a queue after the endpoint
  needs a new transfer start, with no End Transfer pending (it ends the
  request with `-ECONNRESET` before the call returns); the Xilinx
  controller and PXA25x when the queue is empty and the controller's
  FIFO is ready with data from the host that lets the newly queued
  request complete at once (a short packet, for example). The function's
  completion then waits for good for the lock its own thread holds: that
  CPU hangs. Both register layouts. It takes one of these controllers
  and such a give-back; by reading, not seen in a run. The gadget
  function is validated for aspeed-vhub only, by these checks only: a
  reading of the mainline aspeed-vhub driver, KUnit with a stand-in
  controller and a USB/IP software controller (`CHANGELOG.md`, drop 7);
  confirmation on the target hardware is pending. aspeed-vhub has no
  path that gives a request back inside this queue call, so it is not
  affected; dwc2 is not either, by reading.
- Why: the transmit side already queues outside that lock; the
  receive side does not yet. Present in drop 6 too.
- Until then: a hung device needs a reset; avoid the trigger. Where
  it cannot be controlled (on the Xilinx controller and PXA25x
  ordinary host traffic can leave such data waiting), the available
  preventive action is to use aspeed-vhub.
- Closes when: the receive requests are queued outside the lock, with
  a test whose stand-in controller gives a request back inside the
  queue call (planned for a later drop).

## KI-80: on dwc2, a read of the gadget's memory device sent while the host has the bus suspended fails at once

- Effect: while the host keeps the USB bus suspended, dwc2 refuses to
  queue new transfers. A read of the gadget's memory device sent then
  fails with `EIO` at once, counted in the function's `tx_errors`,
  instead of waiting for the resume; a read after the host resumes
  the bus is sent as usual. A receive request the controller refuses
  then is retried, with no loss. Both register layouts.
  It takes dwc2 and a read of the MTD device while the host has the
  bus suspended, as during a system suspend of the host (this driver's
  host side does not autosuspend the device). By reading, not seen in
  a run.
- Why: the function fails a read the controller refuses to queue; it
  does not tell a suspended bus from other refusals. Present in drop 6
  too.
- Until then: retry the read after the bus resumes, or do not suspend
  the host while the gadget's memory device is read.
- Closes when: a read refused for a suspended bus waits for the
  resume (planned for a later drop).

## KI-81: on Tegra XUDC, an endpoint drain after a babble or a stopped transfer can still requeue the same receive request without end

- Effect: the same kind of hang as the one drop 7 fixed (unbind with a
  never-ending drain, `CHANGELOG.md`, drop 7, KI-77), with other
  statuses: when Tegra XUDC empties an enabled bulk OUT endpoint with
  `-EIO` (after a babble) or `-ECONNREFUSED` (a stopped transfer),
  giving back one request at a time while it still takes new ones, the
  function queues the same receive request again at each give-back, so
  the drain need not end. Both register layouts. It takes Tegra XUDC; by
  reading, not seen in a run. The gadget function is validated for
  aspeed-vhub only, by these checks only: a reading of the mainline
  aspeed-vhub driver, KUnit with a stand-in controller and a USB/IP
  software controller (`CHANGELOG.md`, drop 7); confirmation on the
  target hardware is pending; the mainline aspeed-vhub driver drains the
  function's endpoints with the shutdown status only, which the function
  handles since drop 7; a request it gives back with another error
  outside a drain (an overflow, for example) is queued again, as before.
- Why: since drop 7 the function stops the requeue for the cancel,
  shutdown and abort statuses only, per receive request the controller
  takes, in the same drain and under the same interface setting; any
  other error still queues the request again at once.
- Until then: do not use the gadget function on Tegra XUDC until a
  later drop; a hung device needs a reset.
- Closes when: a receive request given back with any error is queued
  again only after a bound, outside the completion (planned for a
  later drop).

## KI-84: on LSTP, the vendor MMIO channel's byte at offset 0xffffffff cannot be reached through the MMIO window

- Effect: from this drop the out-of-tree build with LSTP support serves
  an LSTP device's vendor MMIO channel through the MMIO window node
  `/dev/obmf-mmio<id>` (KI-25). The window's size comes from a 4-byte
  field, so a window at base 0 reaches offsets 0 to 0xfffffffe. A read
  at offset 0xffffffff returns 0 bytes with nothing sent, a write there
  fails with `ENOSPC`, and a read or write across it is cut short at it.
  OBMF-ICP devices are not affected, nor is any build without LSTP
  support or with the vendor MMIO channel left off
  (`OBMF_LSTP_VENDOR_MMIO=n`). No earlier drop served the vendor MMIO
  channel. Found by reading the code; not seen in a run.
- Why: the window's size field has 4 bytes, so a window holds at most
  0xffffffff bytes, one byte short of the 32-bit range of the vendor
  MMIO channel.
- Until then: none; no register at that offset is known.
- Closes when: a device on LSTP firmware is shown to need that offset
  (the vendor's documentation or a user's report); then serving it apart
  from the window is a design question. Until then a known limit.

## KI-86: a failure on the Interrupt IN endpoint stops the device's OBMF-ICP interface and all its functions: a refused first transfer fails the bind or the resume, and ten interrupt errors in a row fail every function

- Effect: from this drop the driver reads the Interrupt IN endpoint of
  an OBMF-ICP device: the first endpoint with an interrupt transfer type
  and an IN address in the alternate setting in use of the device's
  OBMF-ICP interface, when the interface's OBMF-ICP functional
  descriptor gives a wMaxRdInterruptSize that is not 0 and fits what the
  endpoint moves in one service interval. On such a device a failure on
  that endpoint stops the OBMF-ICP interface and all its functions,
  although the bulk endpoints work; other interfaces of the USB device
  are not affected. When the host controller refuses the endpoint's
  first transfer (error -28, for example from an EHCI controller with no
  periodic bandwidth left), the bind fails ("probe with driver obmf
  failed with error -28") and no function device appears, or the
  OBMF-ICP interface's resume fails ("transport failed: ..., device
  stopped"). While the device runs, ten counted errors in a row on the
  endpoint (stalls, overflows, transfer errors, failed attempts to clear
  a halt and resubmissions the host controller refuses, each within 10 s
  of the one before and with no good transfer between) end in "transport
  failed: -EIO, device stopped", and every later protocol request of
  every function then fails with the transport's `EIO`. LSTP devices and
  devices without the endpoint are not affected. Found by reading the
  code: the KUnit cases of the Interrupt IN endpoint, which run the USB
  driver with its USB transfers and core calls stubbed, show a refused
  start failing (with an injected `ENOMEM`) and the tenth injected stall
  stopping the device; no host controller has been seen to do it.
- Why: the endpoint is optional and carries only notifications, but the
  driver takes its failures as failures of the whole transport, with the
  error bound of the bulk endpoints.
- Until then: to see whether your device is affected, find its OBMF-ICP
  interface (class ef, subclass 09, protocol 01) and identify the USB
  device it belongs to by its current bus and device number (the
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
  A bind line "interrupt in endpoint with wMaxRdInterruptSize 0, not
  read" or `wMaxRdInterruptSize <n> over the interrupt in endpoint's <m>
  bytes, not read` shows that it is not read (`TESTING.md`, "The bind
  log"); absence of those lines proves nothing (a bind that fails before
  that check prints neither). Leaving the endpoint unread does not by
  itself fail the bind; another step of the bind can still fail it. If
  the driver reads such an endpoint on your device, tell us. A device
  descriptor without the Interrupt IN endpoint, and with its
  wMaxRdInterruptSize 0 as OBMF-ICP over USB 1.0, 5.2 asks, avoids the
  issue: the driver then reads no interrupt endpoint; whether the device
  then sends its GPIO Interrupt Notify on the bulk endpoints depends on
  its firmware, so check that path. Where the host controller refuses
  the endpoint (a failed bind with error -28), connecting the device to
  another host controller, or disconnecting other interrupt or
  isochronous devices from the same controller, may let it bind. After
  "transport failed" or a failed bind, reconnect the device, or reset
  it. After the reset or the reconnect, find the device's OBMF-ICP
  interface by its current path (`/sys/bus/usb/devices/<interface>`;
  `<interface>` is the name in the driver's log lines, such as `1-1:1.0`
  in "obmf 1-1:1.0: transport failed: ..."; after a reconnect, the name
  the device has now) and read its `driver` link. If it points to
  `obmf`, the interface is bound. If there is no link and the interface
  is there, bind it:
  `echo -n <interface> | sudo tee /sys/bus/usb/drivers/obmf/bind`. After
  a bind that fails, with "Device or resource busy" or any other error,
  read the `driver` link again and go on only if it points to `obmf`: a
  busy bind is no proof that the interface is bound (the driver core can
  also refuse a bind busy before the driver's probe runs). If the link
  points to another driver, or there is still no link, stop: the link,
  the bind's error or the kernel log says why. Then check that a fresh
  discovery completed: the interface's `obmf/state` reads `live` and the
  function devices you use are back (their numbers can change). A reset
  alone does not bind an interface the driver released or never bound,
  and the device does not see a bind without the reset (KI-47).
- Closes when: a failure on the Interrupt IN endpoint stops that
  endpoint only, with a report, and the bulk endpoints keep serving
  (planned for the next drop).

## KI-87: a receive start can meet the clear of a halt: an interrupt IN start held 250 ms while the device stalls the endpoint can fail the bind or the resume; a receive start can queue a transfer across the clear

- Effect: when the device stalls a receive endpoint while the host
  starts reading, at the bind or at the OBMF-ICP interface's resume, and
  the start is held 250 ms or more, the driver's recovery from the stall
  can meet the start. On the Interrupt IN endpoint, which the driver
  reads from this drop where KI-86 says, the bind then fails (no
  function device appears) or the OBMF-ICP interface's resume fails
  (every request then fails with `EIO`). On either endpoint, a receive
  transfer can be queued between the recovery's cancel and its clear of
  the halt, so one message can be lost or repeated; on bulk IN that part
  is in every earlier drop, and a bulk IN start that meets the cancel
  does not fail the bind or the resume. Devices that do not declare the
  Interrupt IN endpoint are not affected by the interrupt IN part
  (KI-86). Found by reading the code; not seen in a run.
- Why: the recovery from a stall cancels the endpoint's transfer, then
  clears the halt, and a start at the bind or the resume is not kept out
  of that window: its interrupt IN submission can meet the cancel and
  fail, and a submission after the cancel and before the clear is queued
  across the clear, which the USB core asks drivers not to do.
- Until then: a failed probe, or "transport failed: -EPERM, device
  stopped" after a stall line ("bulk in stalled", "interrupt in
  stalled"), can be this issue. After "transport failed" or a failed
  bind, reconnect the device, or reset it. After the reset or the
  reconnect, find the device's OBMF-ICP interface by its current path
  (`/sys/bus/usb/devices/<interface>`; `<interface>` is the name in the
  driver's log lines, such as `1-1:1.0` in "obmf 1-1:1.0: transport
  failed: ..."; after a reconnect, the name the device has now) and read
  its `driver` link. If it points to `obmf`, the interface is bound. If
  there is no link and the interface is there, bind it:
  `echo -n <interface> | sudo tee /sys/bus/usb/drivers/obmf/bind`. After
  a bind that fails, with "Device or resource busy" or any other error,
  read the `driver` link again and go on only if it points to `obmf`: a
  busy bind is no proof that the interface is bound (the driver core can
  also refuse a bind busy before the driver's probe runs). If the link
  points to another driver, or there is still no link, stop: the link,
  the bind's error or the kernel log says why. Then check that a fresh
  discovery completed: the interface's `obmf/state` reads `live` and the
  function devices you use are back (their numbers can change). A reset
  alone does not bind an interface the driver released or never bound,
  and the device does not see a bind without the reset (KI-47).
- Closes when: no start submits a receive transfer while its halt is
  being cleared (planned for the next drop).

## KI-88: `int_in_unexpected` does not count a GPIO request on the Interrupt IN endpoint whose command is neither an Interrupt Notify nor an Interrupt Notify Datagram

- Effect: a device request that comes on the Interrupt IN endpoint from
  a channel or with a command the protocol does not send there is
  counted in `int_in_unexpected` and logged (`channel <n>: unexpected
  request on interrupt in, delivered`). For GPIO the driver checks the
  channel only, so a GPIO request other than an Interrupt Notify or an
  Interrupt Notify Datagram there (a Get Values, for example) is not
  counted in `int_in_unexpected` and gets no "unexpected request on
  interrupt in" line. Otherwise it is handled as the same request on
  bulk IN, by the same dispatch and answer rules, and its other reports
  are those of bulk IN. Devices without the Interrupt IN endpoint are
  not affected, nor are the I3C events, whose commands are checked.
- Why: the driver checks each request on the Interrupt IN endpoint
  against the channels and commands the protocol sends there; for I3C it
  checks the command, for GPIO the channel only.
- Until then: none needed for the request, which is handled as on bulk
  IN; to confirm that the device sent such a command, use the device's
  log or a USB trace.
- Closes when: such a request is counted and logged (planned for the
  next drop).

## KI-89: the line of a device MMIO write says "acknowledged" before the answer is sent, and stays when the answer fails

- Effect: when the device sends a write on an MMIO channel whose window
  is bound, the host logs
  `device write of <len> bytes at <address> acknowledged` (on a 32-bit
  host, for a Long Write at or above 4 GiB,
  `device write of <len> bytes at 4 GiB or above acknowledged`) and
  counts `mmio_device_write` before it tries to send the Success answer
  (with the 2-byte head only when the channel's answer limit holds 2
  bytes). When that answer then fails (a halted bulk OUT endpoint, a
  send error), the line still says acknowledged, and a second line,
  `channel <n>: answer not sent: <errno>`, may be logged for the same
  channel: not when the answer failed because the device went (`ENODEV`,
  `ESHUTDOWN`), and both lines are rate-limited. Only the log is wrong;
  the data path is not affected. LSTP devices are not affected: the
  driver takes no MMIO request from an LSTP device.
- Why: the line and the count come before the answer is sent, and the
  answer's result is not read; a failed answer is reported apart.
- Until then: read the acknowledged line as "the host received the
  device's write and tried to answer it", and an "answer not sent" line
  as "an answer of the host on that channel failed to go out": it can
  belong to another answer on the same channel, so match it by channel
  and by the transaction in the device's log. The device may or may not
  have received the answer. Neither line, nor its absence, proves what
  the device received: a device-side log does, and a USB trace shows
  what went over the bus.
- Closes when: the line no longer claims an answer that failed (planned
  for the next drop).

## KI-90: an MMIO transaction limit below 8 bytes can split an aligned register: the window cuts a longer call into pieces of the limit from the call's address, or from 4 GiB for a call that crosses it

- Effect: the MMIO window cuts a call longer than one transaction so
  that each piece but the call's last ends at an 8-byte aligned address,
  which keeps whole every aligned register of up to 8 bytes that the
  call covers, when the direction's transaction limit is 8 bytes or
  more. Below 8 bytes it cuts pieces of the limit from the call's
  address, so an aligned register the limit could carry in one
  transaction can be split across two (a torn read; a register written
  in two halves): with a limit of 3, 5, 6 or 7 bytes whatever the call's
  start (a limit of 3 splits the 2-byte register at offset 2 of a 4-byte
  read from offset 0), with a limit of 2 or 4 only for a call that does
  not start on a multiple of the limit, never with a limit of 1. A split
  can return Success although the device needed one access of the
  register's width; the host cannot tell. The limit is
  MAX_MMIO_READ_SIZE or MAX_MMIO_WRITE_SIZE, or the channel's payload
  limits when they are that small (a response payload limit below 10
  bytes for reads, a request payload limit below 14 bytes for writes, or
  below 18 bytes for the Long writes from 4 GiB on). From 4 GiB on the
  same cases hold for the Long transaction's own limit, from the call's
  start (for example, with MAX_MMIO_WRITE_SIZE of 8 or more, a request
  payload limit of 14 bytes gives Short writes of 8 bytes and Long
  writes of 4: a 6-byte write at device address 4 GiB + 2 splits the
  4-byte register at 4 GiB + 4); the Long pieces of a call that crosses
  4 GiB start at 4 GiB, where a limit of 2 or 4 splits nothing. Devices
  whose MMIO read and write transaction limits, the Long ones included,
  are 8 bytes or more, a call of one register at its address and width
  whose full width fits both the rest of the window and the limit at
  that device address, without crossing 4 GiB, and LSTP devices are not
  affected. The bind's debug line `window <base> size <size>, read <r>,
  write <w> per transaction, <lr>, <lw> per Long one` shows the limits
  (`TESTING.md`, "MMIO window"). Found by reading the code; not seen in
  a run.
- Why: the window aligns its pieces to 8 bytes only when the limit is 8
  bytes or more; below that it cuts pieces of the limit from the start
  of the call, or of its Long part.
- Until then: on such a device, read and write its registers one
  register per call, at the register's address and width, and only where
  its full width fits both the rest of the window from that offset and
  the direction's limit at the device address (the window's base plus
  the offset; the Long limit from 4 GiB on), without crossing 4 GiB:
  such a call is one transaction. Do not use the window for an access
  that must be made at a width the limit cannot carry.
- Closes when: a limit below 8 bytes ends each piece on the register
  alignment it allows (planned for the next drop).

## KI-91: a KUnit case can fail at a timed poll when its QEMU guest stalls on a loaded host

- Effect: 28 waits in the KUnit cases of the host suite (`obmf-test.c`)
  poll with `read_poll_timeout()` for an event that must happen, such as
  the report that a memory device channel switch failed, a switch on, a
  send or a state change, and fail their case when the poll's bound runs
  out. The bound is the guest's time: 5 s for most, 0.5 s to 10 s for
  the others. When QEMU runs the guest without KVM on a loaded host, the
  guest can stall long enough to use up a bound before the event comes,
  and the case fails with no driver defect. Seen once, in
  `obmf_test_md_ch_reset_switching_off`. Only the tests are affected:
  not the driver, and not the cases a build skips (six run only with the
  Errata 1 register layout). Present in drops 2 to 7 too.
- Why: the waits are bounded by the guest's time, not by the driver's
  progress.
- Until then: the host suite run with `kunit.py` on a busy host where
  QEMU cannot use KVM (QEMU then prints "falling back to tcg") can show
  it: `not ok <n> <case>` after "ASSERTION FAILED" or "EXPECTATION
  FAILED" at a line of `drivers/usb/misc/obmf/obmf-test.c` whose
  Expected text is the poll's ("({ u64 __timeout_us = ..."), or
  "Expected ret == 0, but" with "ret == -110" where the case keeps the
  poll's result in `ret`; in `obmf_test_unbind_send_timeout` the
  failure's message is "send: still live". Rerun the suite, or the
  failing case, on a quiet host, or where `kunit.py` can use KVM. A
  failure with another Expected text is not this issue, but the KUnit
  suites in this drop, the host's and the gadget function's and MTD
  driver's, have other checks whose result depends on how much guest
  time passes (for example timed waits on completions, wait queues and
  in sleep loops, checks that a step took less than a bound, and checks
  that a timer has not fired yet), and a host stall could also make them
  fail: they are not listed here, and the same rerun on a quiet host or
  with KVM applies to them.
- Closes when: these waits end on the driver's progress, or are bounded
  for host stalls (planned for the next drop).

## Known limits without a number yet

- Allocation failures are tested on two paths only: a channel's
  message buffers when a function driver binds it, and the gadget
  function's USB requests at its bind. The other allocations have no
  failure test.
- The USB transport's bulk OUT path (one transfer per message, its
  cancel at a timeout, the halt clear) has no test that runs it on a
  device that takes no data or stalls. Unit tests without a device
  check the order in which a send is refused, the stall mark, the
  errno of a cancelled transfer, the suspend wait and the stop; they
  do not run the transfers themselves, and a real stall and its clear
  are not tested.
