# Changelog

One section per evaluation drop, newest first. Each lists what was
added, changed and fixed, which known issues were closed, opened or
changed (numbers from `KNOWN-ISSUES.md`), and what the drop was tested
on. `README.md` has the full description of the latest drop's changes;
`KNOWN-ISSUES.md` lists only the issues still open.

The drops are commits on the `obmf-drops` branch, each the child of
the one before. Issue numbers that no drop lists: KI-10, KI-12 and
KI-13 were closed before drop 1; KI-16 was found after drop 1 and
fixed in drop 2 (drop 2, Fixed); KI-18, the missing GPIO interrupts,
was closed by drop 4, the first drop with the GPIO driver.
From drop 5 on, `README.md` describes only the latest drop's changes;
the earlier ones are here.

| drop | date | commit |
|---|---|---|
| 8 | 2026-12-10 | this commit |
| 7 | 2026-12-09 | `777a310` |
| 6 | 2026-12-08 | `69e5811` |
| 5 | 2026-11-19 | `14f5cfe` |
| 4 | 2026-11-13 | `38b3dca` |
| 3 | 2026-11-12 | `5393048` |
| 2 | 2026-11-12 | `4fd340c` |
| 1 | 2026-11-06 | `7e2fc98` |

## Drop 8 (2026-12-10)

Drop 7 with two additions on the host side, the MMIO window and the
reading of a device's Interrupt IN endpoint (a known issue's fix), and
three more fixes on the host side, two of them with LSTP devices only.
The gadget function and its MTD driver are drop 7's: their sources did
not change (the header they share with the host gained the MMIO
window's definitions). The I2C, GPIO, SPI and memory device host
drivers did not change either, and the serial driver changed in one
comment.

Added:

- The MMIO window, `obmf_mmio.ko` (`drivers/usb/misc/obmf/obmf-mmio.c`):
  for each MMIO channel the device produces (OBMF-ICP 1.0.0, 5.3), a
  character device `/dev/obmf-mmio<id>`, read and written at an offset
  into the channel's window: offset k is the device address
  MMIO_WINDOW_BASE_ADDRESS plus k (Table 75). A read or write that fits
  one transaction and does not cross 4 GiB is one transaction with the
  caller's address and length, a Short Read or Short Write below 4 GiB
  and a Long one from 4 GiB on; a longer one is split into transactions
  that end, but for the call's last, at 8-byte aligned device addresses
  when the direction's transaction limit (for a Long transaction, from 4
  GiB on, its own limit) is 8 bytes or more (below 8 bytes, into pieces
  of the limit from the call's address, or from 4 GiB for the Long ones
  of a call that crosses it, which can split an aligned register: read
  and write such a device's registers one register per call, at its
  address and width), and none crosses 4 GiB. A read at or past the
  window's end returns 0 bytes, a write there fails with `ENOSPC` (after
  the checks for a device that went, an error the file kept and a
  direction without transactions), and a call across the end is cut at
  it. A call that fails after some transactions returns the bytes done,
  and the next read or write of 1 byte or more on the same open file
  that reaches the driver's check, or its close, returns the error (not
  a bad buffer's `EFAULT`, a gone device's `ENODEV` or a stop for a
  signal, which are not kept; after an unbind or an unplug that next
  call gets `ENODEV` and the error is dropped: `TESTING.md`, "MMIO
  window"). The node is root's, mode 0600, without the read or the write
  bit for a direction in which the channel takes no transaction; a call
  in that direction fails with `EPERM`. Its attributes `window_base` and
  `window_size` (`Documentation/ABI/testing/sysfs-class-misc-obmf-mmio`)
  give the window. The host logs a device's write with data on the
  channel and attempts to answer it Success, its data not delivered, and
  attempts to answer any other request of the device there Invalid
  (0x01); either answer carries the 2-byte head only when the channel's
  answer limit holds it. A channel the device consumes or shares gets no
  node. A plain `make` builds the module with the core (`OBMF_MMIO`; in
  a kernel tree `CONFIG_USB_OBMF_MMIO`); the `gadget` and `memdev-host`
  profiles leave it out. `TESTING.md`, "MMIO window", says how to find
  the node, read it, what a write needs, and what each error means.
- With LSTP, out of tree: an LSTP device's vendor MMIO channel (LSTP
  1.0, 4.7) is served by the same module, as `/dev/obmf-mmio<id>`: LSTP
  gives the channel no window, so the driver gives it one at base 0 of
  0xffffffff bytes, offsets 0 to 0xfffffffe (KI-84, below), which says
  nothing of the registers the device maps: read only the offsets the
  device's vendor documents. Earlier drops did not serve it. `make
  OBMF_LSTP_VENDOR_MMIO=n` leaves it unserved, as a kernel tree build
  does. The `lstp` driver's node for it, `/dev/lstp_mmio_<n>`, has no
  other counterpart here.
- The Interrupt IN endpoint: for an OBMF-ICP device whose interface has
  an Interrupt IN endpoint and a wMaxRdInterruptSize that is not 0 and
  fits what the endpoint moves in one service interval (OBMF-ICP over
  USB 1.0, 5.2), one transfer of wMaxRdInterruptSize bytes is kept
  queued on it. A GPIO Interrupt Notify or Interrupt Notify Datagram
  that comes there reaches the GPIO driver as one from bulk IN does
  (OBMF-ICP 1.0.0, 5.4.1), by the same dispatch and answer rules: an
  Interrupt Notify's answer is sent on bulk OUT, and can fail as any
  send can (a Datagram needs none). A response that comes there is
  dropped, with the line `channel <n>: response on interrupt in,
  dropped`, and the request it may answer times out unless a valid
  answer comes on bulk IN; a device request there of a channel that is
  neither GPIO nor I3C, or an I3C request other than an event, is logged
  (`channel <n>: unexpected request on interrupt in, delivered`) and
  handled as one from bulk IN; a GPIO request other than those two
  commands is handled as one from bulk IN too, without that line or its
  count (KI-88). An endpoint with a wMaxRdInterruptSize of 0, a size
  that does not fit, or a size with no endpoint draws a warning, and the
  driver leaves the endpoint unread, which does not by itself fail the
  bind. A stall of the endpoint is cleared as one of bulk IN is; ten
  errors of the endpoint, each within 10 s of the one before and with no
  good transfer between, fail the transport. On LSTP devices no
  Interrupt IN endpoint is read.
- New counters in the interface's `events/`: `int_in_response` and
  `int_in_unexpected` for the lines above, and `mmio_disc_not_ready`,
  `mmio_disc_size_error`, `mmio_partial`, `mmio_device_write` and
  `mmio_device_refused` for the MMIO window (`TESTING.md`,
  "Counters").

Fixed:

- KI-57, listed since drop 6 (no earlier drop read the endpoint
  either): a device that implements the optional Interrupt IN endpoint
  and sends its GPIO Interrupt Notify there delivered no GPIO interrupt
  to the host, with no line and no count. The endpoint is now read
  (Added, above).
- KI-82, listed in drop 7, present in every earlier drop: a bulk IN
  error as the host starts reception could fail the OBMF-ICP interface's
  resume (a receive transfer submitted twice, with a kernel warning) or,
  after a stall, that resume or a bind (a submission refused, without a
  warning). The start of reception and the retry now each submit only a
  transfer they have claimed, and a submission refused by the retry's
  clear of a halt while reception runs is left to the retry, so these
  two no longer fail the bind or the OBMF-ICP interface's resume. Any
  other error of a submission as reception starts still fails the bind
  or the resume, as before.
- KI-83, listed in drop 7, present in drop 6 too, with LSTP devices
  only: the late answer to a request that timed out was translated
  back with the lengths of the last request translated on its channel
  instead of its own. The next request on the channel now waits out
  the hold before it is translated.
- KI-85, listed in drop 7, present in drop 6 too, with LSTP devices
  only: the late answer to a configuration read at discovery or an I2C
  bus recovery that timed out was translated as if it answered a
  translated request (one `protocol_errors` on channel 0 next to the
  line "discovery: late response, retrying"). Such a late answer is now
  taken as it is received.

Known issues:

- Closed: KI-57, KI-82, KI-83 and KI-85 (Fixed, above).
- Changed: KI-48, a request whose transfer fails after the USB core
  accepted it leaves its channel unheld (Low): the MMIO window is a new
  user of that path, on OBMF-ICP and LSTP devices. After a failed send
  of a transaction (`ETIMEDOUT` when its transfer did not end within the
  wait, `EIO` or `EPIPE`) nothing is held; if the device took the
  transaction anyway, its late answer can complete the window's next
  transaction: a read can return another address's data, a write can be
  reported done, and a read in several transactions can come back
  shifted by one transaction. The answer does not name the request, so a
  late answer to a read is taken with no error by the next read of the
  same size (with the 2-byte head, on the same side of 4 GiB), at any
  address, and an answer whose whole length is what a waiting read asks
  for is taken as its data, whatever it starts with. With LSTP devices
  only the answer's length is checked: a late answer to a read is also
  taken by a shorter read, and any late answer by the next write. While
  calls follow each other before the device answers (a polling loop), a
  run of transactions can each take the answer of the one before. Not
  seen in any run. On a device where this issue is not accepted, send
  one request at a time, through a call whose errno you see, and check
  its result before the next; scan or poll only where it is accepted: a
  bus scan (`i2cdetect`) shows a failed transfer as `--`, as an address
  that did not answer, and goes on to the next address on the same
  channel, and a polling loop sends its next request before a failure
  can be acted on. Take a request that fails with `ETIMEDOUT`, `EIO` or
  `EPIPE` as a failed USB transfer unless it is shown to be one of the
  cases below; on the window take every call that returns fewer bytes
  than asked as such a failure, unless the bytes returned end exactly at
  the window's end (a call cut there); a short return that came with a
  signal is no exception. Then stop all traffic to the device, on every
  channel, first; keep the result, as possibly wrong; on the window
  close the file and check the error its close returns (a failed
  transaction's error comes at the next nonzero call on that open file
  that reaches the driver's check, or at its close, and some short
  returns keep none), and keep the result as possibly wrong even when
  the close succeeds; reset or reconnect the device and check its
  interface, and send no more requests until a fresh discovery has
  completed. Every result on that channel can belong to an earlier
  request, not only the next one, a check made through the same channel
  can take the same shifted answer, and a request on another channel of
  the device can be affected too. These cases follow their own path,
  each only on evidence that belongs to the failed request itself: a
  device status (`EIO`); a response timeout (`ETIMEDOUT`), which holds
  the channel. The log lines `channel <n>: device error <status>` and
  `channel <n>: no response in <ms> ms` name a channel and a status or a
  wait, not a request: such a line shows the case only when nothing else
  used that channel (no other program, no kernel driver of a device on
  that bus) between the request and the line (`TESTING.md`, "MMIO
  window"). The channel's counters (`tx_errors`, `status_errors`,
  `timeouts`) back a case up only when read before and after the call
  with no other traffic on the device; a counter or a line that is
  missing (no debugfs, a line the rate limit dropped), or other traffic
  that could have moved them, never clears a failure. Reconnect the
  device, or reset it and then check the interface (KI-47): by its
  current path, its `driver` link, a bind only if it has none, then a
  completed discovery. Before discovery the new binding waits until 1 s
  passes with no late answer, no message for an unknown channel and no
  early device request, for at most about 30 s; it drops the late
  answers and keeps an early device request, one per channel, to answer
  later, so the wait does not clear what the device still owes. Check a
  write that may have been carried out by another path than the window
  (the device's own log or console, a vendor tool), above all for a
  register whose effect cannot be undone (one-time-programmable memory).
  Its fix is planned for a later drop.
- Changed: KI-1, a late response after a timeout can answer the next
  request: its entry names the MMIO window as one more user of that path
  (KI-48, above), and says that a late response with an error status
  fails whatever request waits on the channel with that status. Its
  advice is now that path's (KI-48): send one request at a time and
  check its errno; scan (`i2cdetect`) or poll only where that issue
  (KI-48) is accepted; after a request fails with `ETIMEDOUT`, `EIO` or
  `EPIPE` and evidence that belongs to that request does not show a
  device status or a response timeout, stop all traffic to the device,
  every channel, first, reset or reconnect it, check the interface, and
  wait for a fresh discovery before more requests (drop 7 said to treat
  the channel's later results as suspect once its `tx_errors` was above
  0).
- Changed: KI-9, the function drivers that exist: the MMIO window is
  one of them now.
- Changed: KI-25, with LSTP devices only, vendor, reserved and OEM
  channel types are dropped: out of tree, the vendor MMIO channel is
  now served through the MMIO window (Added, above), unless the build
  sets `OBMF_LSTP_VENDOR_MMIO=n`; a kernel tree build, and the reserved
  and OEM channels, are as in drop 7.
- Changed: KI-47, a rebind of the host's USB interface is not seen by
  the device: what to do after a failed bind or an unbind. A reset of
  the USB device alone does not bind an interface the driver released or
  never bound, and the device does not see a bind without the reset:
  reconnect the device, or reset it. After the reset or the reconnect,
  find the device's OBMF-ICP interface by its current path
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
  function devices you use are back (their numbers can change). This
  corrects drop 6's notes on the requests a device sends before
  discovery (below), which said to reset the USB device or replug it
  after a failed bind: a reset alone does not bind the interface again.
- Changed in wording only: KI-45, KI-60 and KI-63, whose advice ends in
  a reset of the USB device, now point to the check of the interface
  after the reset (KI-47): by its current path, its `driver` link, a
  bind only if it has none, then a completed discovery.
- Changed in wording only: the late response entry above (KI-1) also
  says that an unbind of the USB interface, not of one function driver,
  ends the hold, and ends it on the host only; KI-34 says that after an
  SPI transfer fails with an error other than `ENODEV` or `ESHUTDOWN`
  the driver tries the chip select release, which is not always sent.
- Changed in wording only: KI-40 no longer says that the late SPI
  answer is translated back with the chip select release's lengths:
  since the fix above (KI-83) a request is translated only after the
  hold ends, and the refused release is not translated at all.
- Changed in wording only: KI-26, KI-28, KI-36, KI-38 and KI-39 say
  "drop 6" where they said "this drop" of a change that drop 6 made.
- New: KI-84, with LSTP devices only: the byte at offset 0xffffffff of
  an LSTP device's vendor MMIO channel cannot be reached through the
  MMIO window, whose size field has 4 bytes: a read there returns 0
  bytes with nothing sent, a write fails with `ENOSPC`. No register at
  that offset is known. OBMF-ICP devices and builds without LSTP, or
  with `OBMF_LSTP_VENDOR_MMIO=n`, are not affected.
- New: KI-86 (Medium), a failure on the Interrupt IN endpoint stops the
  device's OBMF-ICP interface and all its functions. Which devices: an
  OBMF-ICP device whose interface has an Interrupt IN endpoint with a
  wMaxRdInterruptSize that is not 0 and fits the endpoint, the endpoint
  this drop reads (Added, above); LSTP devices and devices without the
  endpoint are not affected. To see whether your device is affected,
  find its OBMF-ICP interface (class ef, subclass 09, protocol 01) and
  identify the USB device it belongs to by its current bus and device
  number (the `busnum` and `devnum` files of the interface's parent
  directory in sysfs); `lsusb -v -s <busnum>:<devnum>` lists that
  device's descriptors (`lsusb -v -d <vid>:<pid>` lists every unit with
  those IDs). In its output take the interface by its number and the
  alternate setting in use (the interface's `bInterfaceNumber` file, in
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
  itself fail the bind; another step of the bind can still fail it.
  Effect: when the host controller refuses the endpoint's first transfer
  (error -28, for example from an EHCI controller with no periodic
  bandwidth left), the bind fails and no function device appears, or the
  OBMF-ICP interface's resume fails ("transport failed: ..., device
  stopped"); while the device runs, ten counted errors on the endpoint
  (stalls, overflows, transfer errors, failed attempts to clear a halt
  and resubmissions the host controller refuses, each within 10 s of the
  one before and with no good transfer between) end in "transport
  failed: -EIO, device stopped", and every later protocol request of
  every function then fails with the transport's `EIO`, though the bulk
  endpoints work. Found by reading the code: the KUnit cases of the
  Interrupt IN endpoint, which run the USB driver with its USB transfers
  and core calls stubbed, show a refused start or resume failing (with
  an injected `ENOMEM`) and the tenth injected failure stopping the
  device; no host controller has been seen to do it. What to do: if the
  driver reads such an endpoint on your device, tell us. A device
  descriptor without the Interrupt IN endpoint, with its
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
  and the device does not see a bind without the reset (KI-47). Its fix
  is planned for the next drop.
- New: KI-87 (Low), a receive start can meet the clear of a halt: when
  the device stalls a receive endpoint while the host starts reading, at
  the bind or at the OBMF-ICP interface's resume, and the start is held
  250 ms or more, the driver's recovery from the stall can meet the
  start. On the Interrupt IN endpoint, new with this drop on devices
  whose endpoint is read (KI-86), the bind then fails (no function
  device appears) or the OBMF-ICP interface's resume fails (every
  request then fails with `EIO`). On either endpoint, a receive transfer
  can be queued while the halt is being cleared, so one message can be
  lost or repeated; on bulk IN that part is in every earlier drop, and a
  bulk IN start does not fail the bind or the resume. Found by reading
  the code; not seen in a run. After "transport failed" or a failed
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
  and the device does not see a bind without the reset (KI-47). Its fix
  is planned for the next drop.
- New: KI-88 (Low), a GPIO request on the Interrupt IN endpoint other
  than an Interrupt Notify or an Interrupt Notify Datagram (a Get
  Values, for example) is not counted in `int_in_unexpected` and gets no
  "unexpected request on interrupt in" line, as other requests the
  protocol does not send there do. Otherwise it is handled as the same
  request on bulk IN, by the same dispatch and answer rules, and its
  other reports are those of bulk IN; to confirm that the device sent
  such a command, use the device's log or a USB trace. Devices without
  the Interrupt IN endpoint are not affected. Its fix is planned for the
  next drop.
- New: KI-89 (Low), when the device sends a write on an MMIO channel
  whose window is bound, the line
  `device write of <len> bytes at <address> acknowledged` (on a 32-bit
  host, for a Long Write at or above 4 GiB,
  `device write of <len> bytes at 4 GiB or above acknowledged`) and the
  count `mmio_device_write` come before the host tries to send the
  Success answer (with the 2-byte head only when the channel's answer
  limit holds 2 bytes); when that answer fails, the line stays, and a
  second line, `channel <n>: answer not sent: <errno>`, may be logged
  for the same channel: not when the answer failed because the device
  went, and both lines are rate-limited. Read the first line as "the
  host received the device's write and tried to answer it", and "answer
  not sent" as "an answer of the host on that channel failed to go out":
  it can belong to another answer on the same channel, so match it by
  channel and by the transaction in the device's log. The device may or
  may not have received the answer; neither line, nor its absence,
  proves what the device received: a device-side log does, and a USB
  trace shows what went over the bus. Only the log is wrong. LSTP
  devices are not affected: the driver takes no MMIO request from an
  LSTP device. Its fix is planned for the next drop.
- New: KI-90 (Low), an MMIO transaction limit below 8 bytes can split an
  aligned register. The window cuts a call longer than one transaction
  so that each piece but the call's last ends at an 8-byte aligned
  address when the direction's transaction limit (for a Long
  transaction, from 4 GiB on, its own limit) is 8 bytes or more; below 8
  bytes it cuts pieces of the limit from the call's address, so an
  aligned register the limit could carry in one transaction can be split
  across two (a torn read; a register written in two halves): with a
  limit of 3, 5, 6 or 7 bytes whatever the call's start (a limit of 3
  splits the 2-byte register at offset 2 of a 4-byte read from offset
  0), with a limit of 2 or 4 only for a call that does not start on a
  multiple of the limit, never with a limit of 1. A split can return
  Success although the device needed one access of the register's width;
  the host cannot tell. The limit is MAX_MMIO_READ_SIZE or
  MAX_MMIO_WRITE_SIZE, or the channel's payload limits when they are
  that small (a response payload limit below 10 bytes for reads, a
  request payload limit below 14 bytes for writes, or below 18 bytes for
  the Long writes from 4 GiB on). From 4 GiB on the same cases hold for
  the Long limit, from the call's start (for example, with
  MAX_MMIO_WRITE_SIZE of 8 or more, a request payload limit of 14 bytes
  gives Short writes of 8 bytes and Long writes of 4: a 6-byte write at
  device address 4 GiB + 2 splits the 4-byte register at 4 GiB + 4); the
  Long pieces of a call that crosses 4 GiB start at 4 GiB, where a limit
  of 2 or 4 splits nothing. Devices whose MMIO read and write
  transaction limits, the Long ones included, are 8 bytes or more, a
  call of one register at its address and width whose full width fits
  both the rest of the window and the limit at that device address,
  without crossing 4 GiB, and LSTP devices are not affected. The bind's
  debug line `window <base> size <size>, read <r>, write <w> per
  transaction, <lr>, <lw> per Long one` shows the limits (`TESTING.md`,
  "MMIO window"). Found by reading the code; not seen in a run. On such
  a device, read and write its registers one register per call, at the
  register's address and width, and only where its full width fits both
  the rest of the window from that offset and the direction's limit at
  the device address (the window's base plus the offset; the Long limit
  from 4 GiB on), without crossing 4 GiB: such a call is one
  transaction. Do not use the window for an access that must be made at
  a width the limit cannot carry. Its fix is planned for the next drop.
- New: KI-91 (Low), a KUnit case can fail at a timed poll when its QEMU
  guest stalls on a loaded host; present in drops 2 to 7 too. 28 waits
  in the KUnit cases of the host suite (`obmf-test.c`) poll with
  `read_poll_timeout()` for an event that must happen, such as the
  report that a memory device channel switch failed, a switch on, a send
  or a state change, and fail their case when the poll's bound runs out.
  The bound is the guest's time: 5 s for most, 0.5 s to 10 s for the
  others. When QEMU runs the guest without KVM on a loaded host, the
  guest can stall long enough to use up a bound before the event comes,
  and the case fails with no driver defect. Seen once, in
  `obmf_test_md_ch_reset_switching_off`. Only the tests are affected.
  Not affected: the driver; the cases a build skips (six run only with
  the Errata 1 register layout). Scenario: the host suite run with
  `kunit.py` on a busy host where QEMU cannot use KVM (QEMU then prints
  "falling back to tcg"). Signals: `not ok <n> <case>` after "ASSERTION
  FAILED" or "EXPECTATION FAILED" at a line of
  `drivers/usb/misc/obmf/obmf-test.c` whose Expected text is the poll's
  ("({ u64 __timeout_us = ..."), or "Expected ret == 0, but" with "ret
  == -110" where the case keeps the poll's result in `ret`; in
  `obmf_test_unbind_send_timeout` the failure's message is "send: still
  live". Workaround: rerun the suite, or the failing case, on a quiet
  host, or where `kunit.py` can use KVM. A failure with another Expected
  text is not this issue, but the KUnit suites in this release, the
  host's and the gadget function's and MTD driver's, have other checks
  whose result depends on how much guest time passes (for example timed
  waits on completions, wait queues and in sleep loops, checks that a
  step took less than a bound, and checks that a timer has not fired
  yet), and a host stall could also make them fail: they are not listed
  here, and the same rerun on a quiet host or with KVM applies to them.
  Its fix is planned for the next drop.
- Changed, the plan only: the fixes that drop 7's `KNOWN-ISSUES.md`
  planned for the next drop, or after it, but for the four fixed above
  and one more (KI-48's, with which KI-1 also closes; both above), are
  planned for a later drop (KI-56, KI-58 to KI-72, KI-74, KI-75 and
  KI-76).
- The gadget function's known issues (KI-78 to KI-81) apply as drop 7
  says: its sources are drop 7's, so the hang (KI-79: on dwc3, the
  Xilinx controller and PXA25x, a receive transfer given back inside the
  queue call can hang the function) and the drain (KI-81: on Tegra XUDC
  a drain can still requeue without end: do not use the gadget function
  on Tegra XUDC until a later drop) apply, and so do the other two
  (KI-78, KI-80).
- Changed in wording only: KI-78, KI-79 and KI-81 say what the
  validation for aspeed-vhub rests on (a reading of the mainline
  aspeed-vhub driver, KUnit with a stand-in controller and a USB/IP
  software controller) and that confirmation on the target hardware is
  pending; two of them (KI-78, KI-81) also say "drop 7" where they said
  "this drop" of the fix that drop 7 made.
- New in `ASSUMPTIONS.md`: the readings this driver takes for the MMIO
  window (how the device describes its window and answers a transaction,
  the transfer sizes, the access width, a device's own write on the
  channel, how a device's one-time-programmable memory is reached, and,
  with LSTP, the vendor MMIO channel's window) and for a message on the
  Interrupt IN endpoint that fills its last packet and is shorter than
  wMaxRdInterruptSize (a device whose wMaxRdInterruptSize exceeds the
  Interrupt IN endpoint's packet size ends an interrupt IN message that
  fills its last packet and is shorter than wMaxRdInterruptSize with a
  zero-length packet; an MMIO receiver takes the transaction from bits
  [2:0] of the payload's first byte and ignores the reserved bits; an
  MMIO answer with a status other than Success still carries the 2-byte
  head; an LSTP device answers a vendor MMIO offset its firmware does
  not map with an error status; an MMIO transaction's address is the
  window's base plus the offset into it; on an MMIO channel the device
  produces, the device describes its own window; a MAX_MMIO_READ_SIZE or
  MAX_MMIO_WRITE_SIZE of 0 means the channel does not take that
  direction; the two MMIO transfer sizes bound Long transactions as well
  as Short ones; an MMIO device carries out an aligned access of 1, 2, 4
  or 8 bytes as one access of that width; a native MMIO device refuses
  an access it cannot carry out with 0x40, 0x41 or 0x06, not with 0x01
  or 0x04; a write the device sends on an MMIO channel it produces is a
  notification; an MMIO device answers each transaction, a slow memory
  write included, within 1000 ms; the host reads the MMIO transfer sizes
  at discovery and never writes them, and no one changes them while the
  interface is bound; an MMIO read of 0 bytes is not sent; a device's
  OTP access over the MMIO channel is plain window reads and writes; an
  LSTP vendor MMIO channel is a window at base 0 of offsets 0 to
  0xfffffffe, bound only by the bulk packet sizes).
- Changed in `ASSUMPTIONS.md`, in wording only: the assumptions that an
  SPI Write without data releases the chip select and that an SPI unbind
  with a silent device ends inside the SPI core's wait each say that the
  driver tries one chip select release, which is not always sent; these
  two and the assumption that an SPI transfer of at most 400 ms on the
  wire is answered within the default timeout say that once an unbind of
  the USB interface has stopped the device, the release fails at once
  with `ENODEV`, not sent; the assumptions that a device whose firmware
  has stopped NAKs bulk OUT, and that an owed answer comes or a failing
  state edge drops it on both sides, say that an unbind of the USB
  interface, not of one function driver, ends the hold, and the second
  that it ends it on the host only.
- Changed in `ASSUMPTIONS.md`, in wording only: the assumption on
  whether the size limits count the 4-byte header, the assumptions that
  on a serial channel both ends may have a request outstanding, that a
  device sends no device requests until discovery is done, that every
  LSTP I2C channel implements BUS_RECOVERY with no side effect, that an
  OBMF-ICP I2C bus recovery posts its result within 100 ms, that the
  device chooses the length of a Generate Break, that a device answers a
  serial write within the default timeout plus its wire time, that a
  request whose send timed out has no answer worth waiting for, that
  every response on a channel held after a timeout is the late one, that
  a device keeps a line's interrupt configuration until the host changes
  it, that a request the device does not take off the bus within the
  response wait would not have been answered and that a device sends a
  timeout status only after its own timeout ran, and those on the SPI
  Write without data, the SPI transfer of at most 400 ms on the wire,
  the SPI unbind with a silent device and the owed answer, named above,
  say "drop 6" where they said "this drop" of a change that drop 6 made.
- The counts: 70 issues listed in `KNOWN-ISSUES.md`, 110 assumptions in
  `ASSUMPTIONS.md`.

Tested on: our release test of this drop's code, in three runs, none of
them one passing run of the test: with the 1.0.0 layout a first run, in
which one case of the build without LSTP failed at a timed poll (KI-91)
and which was stopped before its lock debugging run, and a rerun of its
KUnit runs alone, in which none failed; with Errata 1 one run, in which
none failed (each without its checks of these documents, which were not
final then). The host suites on x86_64 at Linux v7.3-rc6, single CPU,
the 1.0.0 counts from the rerun and the Errata 1 counts from its run:
460 cases without LSTP, 445 passed and 15 skipped with the 1.0.0 layout,
all passed with Errata 1; 566 with LSTP, 551 passed and 15 skipped, and
all passed; the same with KASAN, UBSAN and debug objects (566), with
lock debugging (460), with `FORTIFY_SOURCE` (566) and with
`CONFIG_MTD_PARTITIONED_MASTER` (460); the SPI case with spidev bound,
passed in each layout; no kernel report in any run. In the first run the
case that failed, `obmf_test_md_ch_reset_switching_off`, left 444 passed
and 15 skipped of 460, and its runs with LSTP and with KASAN had the
rerun's counts. The new cases of this drop, from the same 1.0.0 rerun
and Errata 1 run: 48 with LSTP, 42 without, each passed in both layouts,
none skipped: 23 for the MMIO window (22 in `obmf-mmio`, 1 in
`obmf-ctrl`), 19 for the Interrupt IN endpoint and the bulk IN start of
KI-82 (16 in `obmf-usb`, 2 in `obmf-gpio`, 1 in `obmf-core`), and 6 for
the late answers of KI-83 and KI-85 (in `obmf-lstp`, with LSTP only).
Before this release the suites with these cases also ran against copies
of the driver with one defect planted in each, and in each such run a
case failed: 56 runs for the Interrupt IN endpoint and the bulk IN
start, 10 for the late answers and 28 for the MMIO window. The window's
cases of device requests, a flood and long transfers had 19 further such
runs, and in each a case failed: 14 in a first round of that check and
the other 5, which that round did not finish, in a second round. The 5
cases of the LSTP vendor MMIO channel (4 in `obmf-lstp`, 1 in
`obmf-lstp-fn`), which an in-tree build does not build, ran in a test
build of this drop's code (before three comment changes) that adds the
out-of-tree switch: 571 cases with them, 566 without; with the 1.0.0
layout 556 passed and 15 skipped, with Errata 1 all 571 passed; one run
with a defect planted made one of them fail. The gadget function and its
MTD driver, this drop's, in the same 1.0.0 rerun and Errata 1 run,
single CPU, without KASAN or lockdep (spinlock debugging on), with
`panic_on_warn`: the gadget function's suite alone, 84 cases, 80 passed
and 4 skipped with the 1.0.0 layout, 74 passed and 10 skipped with
Errata 1; the two suites together, 95 cases, 92 passed and 3 skipped
with the 1.0.0 layout, 86 passed and 9 skipped with Errata 1, with
`CONFIG_MTD_PARTITIONED_MASTER` off and on; no kernel report. From the
first 1.0.0 run and the Errata 1 run, the builds with `W=1 C=1`, without
and with LSTP, against Linux v7.3-rc6 (x86_64, with KASAN and with
`FORTIFY_SOURCE`), v6.18.34 (x86_64) and the Raspberry Pi 6.12 kernel
(arm64, two configurations), 10 in each layout, 0 warnings; the install,
and the `memdev-host` and `gadget` profiles built and installed, with
the build stop on a kernel without the auxiliary bus or without MTD, in
each layout; `checkpatch.pl --strict` on every source: 1 error, 1
warning and 9 checks, each on a macro. Not run again on this drop's
code: drop 7's results, the gadget function on usbip-vudc read by the
memory device host over `vhci_hcd`, and the memory device and
two-channel scenarios of the memory device host against the gadget
function in QEMU over `dummy_hcd`; drop 6's results, the layout check
and the channel switch and reset scenarios against the gadget function,
the host against a model of a device, and the hardware runs. The MMIO
window ran in KUnit, on the fake message transport that plays the
device, and the Interrupt IN endpoint in KUnit, in the USB driver with
its USB transfers and core calls stubbed (injected failures included).
No run of either on target hardware is recorded.

## Drop 7 (2026-12-09)

Drop 6 with one fix, in the gadget function (`usb_f_obmf.ko`), and the
known issues around it; `KNOWN-ISSUES.md` also has three issues on
the host side found since drop 6 (KI-82; KI-83 and KI-85, with LSTP
devices only), and `ASSUMPTIONS.md` a changed rule for a
provisioning that writes the MTD device at its `add` event.
Nothing else changed: the host side, the MTD driver and the build are
drop 6's, and the fixes that drop 6's `KNOWN-ISSUES.md` planned for
the next drop follow in a later drop.
Where the documents say "this drop" or "new in this drop" about a
change since drop 5, the change came with drop 6 and is in this drop
too.

The fix addresses the aspeed-vhub pull-down requeue loop behind the
reported hang (KI-77, below). The gadget function is validated for
one USB device controller, the Aspeed vhub device controller
(aspeed-vhub), by these checks only: a reading of the mainline
aspeed-vhub driver, KUnit with a stand-in controller, and a USB/IP
software controller (usbip-vudc) in QEMU, where drop 6 hung in the
drain and this drop did not ("Tested on", below). Confirmation on the
target hardware, with its vendor kernel, is pending: no hardware USB
device controller was tested with this drop. On other controllers
the known issues KI-78 to KI-81 apply (below).

Fixed:

- KI-77, found after drop 6 and present in it (drop 5 has no gadget
  function): unbinding the gadget could hang the USB device for good.
  A USB device controller that empties an endpoint by giving back its
  queued requests one at a time, and still takes new ones meanwhile,
  never finished: the function's receive completion queued its other
  receive request again before it looked at the status, so the two
  requests took turns. Interrupts stay off, the kernel reports an RCU
  stall, and only a hard reset recovers. Reported on aspeed-vhub
  at every unbind of the gadget (`echo > UDC`, or a
  reboot that removes the configfs gadget). By reading: aspeed-vhub
  only at the device's own disconnect; dwc2 only while the link is
  active (L0), at the device's own disconnect, a bus reset of a
  configured device or a system suspend, at vbus off only where a
  transceiver driver reports it, and at a cable pull only if no USB
  suspend came first; usbip-vudc at an unbind and a dropped
  connection. dwc3 and `dummy_hcd` refuse new requests once
  disconnected and are not affected. Now a receive request of the
  current interface setting that the controller gives back cancelled,
  shut down or aborted (`-ECONNRESET`, `-ESHUTDOWN`, `-ECONNABORTED`)
  waits for the host's next selection of the interface, and a
  transmit completion with one of these statuses no longer queues
  again the receive requests the controller refused (only those: it
  still answers held messages, whose receive requests are queued
  again, and sends what waits). A request queued under an earlier
  setting is still queued again once, with the current setting, and a
  held or refused receive request can still be queued by another path,
  a refused one maybe more than once until the controller takes it.
  The bound is per receive request the controller takes, in the same
  drain and under the same interface setting: when it comes back with
  one of these statuses, or after the interface is deselected, its
  completion queues nothing and nothing queues it again in that drain,
  so the drain ends; the mainline aspeed-vhub driver drains with
  `-ESHUTDOWN`. A request that comes back with another error status is
  queued again, as before (KI-81). On a link that stays up this has a
  cost on some controllers (KI-78, below).
  New KUnit cases run a stand-in controller that empties the receive
  endpoint this way, with each of the three statuses, during a
  transmit completion and with a request of an earlier setting, and
  fail if it does not end.

Known issues:

- New and already closed: KI-77 (Fixed, above).
- New: KI-78 (with the fix of KI-77): on a USB device controller that
  ends one receive transfer with a cancel or abort status while the
  link stays up (dwc3 after a bus error, lpc32xx after a DMA error on
  a data endpoint, the Xilinx controller after a DMA error), that
  receive request waits for the host's next selection of the
  interface; once both of the function's receive requests have ended
  so (on lpc32xx one DMA error may be enough: after it, lpc32xx does
  not start the next queued request), host requests to the function
  go unanswered until the host selects the interface again. The
  function has no counter or log line for the waiting requests; the
  lpc32xx and Xilinx controller drivers log the DMA error itself.
  Reconnect or re-enumerate the device so that the host selects the
  interface again (a `SET_CONFIGURATION` or `SET_INTERFACE` that
  succeeds, or an unbind and bind of the gadget); a bus reset alone,
  without that selection, leaves the device unconfigured. aspeed-vhub
  and dwc2 give these statuses only when the device disconnects or
  the endpoint is disabled, and are not affected.
- New: KI-79, present in drop 6 too: on dwc3, the Xilinx controller
  and PXA25x, a receive transfer the controller gives back inside the
  queue call leaves the function waiting for good, interrupts off, on
  a lock it already holds: on dwc3 when its Start Transfer command
  fails with an error other than `-EAGAIN`, on a queue after the
  endpoint needs a new transfer start, with no End Transfer pending;
  on the Xilinx controller and PXA25x when the queue is empty and the
  controller's FIFO is ready with data from the host that lets the
  newly queued request complete at once (a short packet, for
  example). Found by reading, not seen in a run. aspeed-vhub has no
  path that gives a request back inside this queue call and is not
  affected. A hung device needs a reset; avoid the trigger. Where it
  cannot be controlled (on the Xilinx controller and PXA25x ordinary
  host traffic can leave such data waiting), the available preventive
  action is to use aspeed-vhub.
- New: KI-80, present in drop 6 too: on dwc2, a read of the gadget's
  memory device sent while the host has the bus suspended fails with
  `EIO` at once instead of waiting for the resume. Retry the read
  after the bus resumes.
- New: KI-81, present in drop 6 too: on Tegra XUDC, the same kind of
  drain as in the unbind hang fixed above (KI-77), with `-EIO` (after
  babble) or `-ECONNREFUSED`, still makes the function queue the same
  receive request again at each give-back, so the drain need not end.
  Found by reading, not seen in a run. Do not use the gadget function
  on Tegra XUDC until a later drop; a hung device needs a reset.
- New: KI-82, present in every earlier drop, on the host side: a bulk
  IN error as the host starts reception can fail a system resume (a
  receive transfer submitted twice, with a kernel warning) or, after a
  stall, a system resume or a bind (a submission refused, without a
  warning). Found by reading, not seen in a run. Bind the interface
  again through sysfs, or replug the device.
- New: KI-83, present in drop 6 too, on the host side with an LSTP
  device: the late answer to a request that timed out is translated
  back with the lengths of the last request translated on its channel
  instead of its own. No wrong data reaches a caller; on a GPIO
  channel it can count one `protocol_errors`, with no log line. Found
  by reading, not seen in a run. OBMF-ICP devices and builds without
  LSTP are not affected. No workaround is needed for data; read a
  GPIO channel's `protocol_errors` that rose with its `timeouts` as
  this issue (KI-40's entry now points to it for the late SPI answer).
- New: KI-85, present in drop 6 too, on the host side with an LSTP
  device: the late answer to a configuration read at discovery or an
  I2C bus recovery that timed out is translated as if it answered a
  translated request. No wrong data reaches a caller; when a
  configuration read at discovery is answered late, the kernel log
  shows "discovery: late response, retrying", channel 0 counts one
  `protocol_errors` and the adapter binds. Found by reading, not seen
  in a run. OBMF-ICP devices and builds without LSTP are not
  affected. No action is needed; read that count as this issue.
- Changed in `ASSUMPTIONS.md`, the assumption on how readers find this
  driver's MTD devices: a write by hand or on the bench keeps every MTD
  device on that side as it is from the pick to the end of the write; a
  provisioning that starts at each MTD device's `add` event cannot keep
  that rule and relies on one writer at a time instead: run it under a
  lock.
- The counts: 67 issues listed in `KNOWN-ISSUES.md`, 94 assumptions in
  `ASSUMPTIONS.md`.

Tested on: the gadget function's KUnit suite on x86_64 at Linux
v7.3-rc6, on this drop's code (run before a comment-only revision of
the fix), single CPU, without KASAN or lockdep (spinlock debugging
on): 84 cases, with the 1.0.0 layout 80 passed and 4 skipped, with
Errata 1 74 passed and 10 skipped, all nine new cases passing, and the
same counts in a second run with no kernel report; eight of the nine
fail when run against the drop 6 driver (the new tests on the old
code); the gadget function with the MTD driver in the same
configuration, with `CONFIG_MTD_PARTITIONED_MASTER` off and on: 95
cases, with the 1.0.0 layout 92 passed and 3 skipped, with Errata 1 86
passed and 9 skipped, no kernel report; the host suites, 418 cases
and 518 with LSTP, with the 1.0.0 layout all but the 15 cases of the
Errata 1 layout's rules, which that build skips, and with Errata 1 all
passed: without KASAN or lock debugging, with KASAN and debug objects
(518), with lock debugging (418), with `FORTIFY_SOURCE` (518) and with
`CONFIG_MTD_PARTITIONED_MASTER` (418), no kernel report;
the builds of drop 6 again on this tree, W=1, with and without LSTP
on five kernels in each layout (20 builds), 0 warnings. In a QEMU guest
at v7.3-rc6 with KASAN, lockdep and two CPUs, the gadget function on
usbip-vudc, read by the memory device host over `vhci_hcd` under
traffic, in four rows (an unbind, a detach, 40 alternating unbinds and
detaches, and a row with no event): drop 6's gadget function stalled
in the drain in each of the three rows with an event (3 of 3); with
this one those three and the row with no event passed (4 of 4), with
no kernel reports; the USB/IP client retried its reconnect once in the
detach row and nine times in the alternating row, by reading a USB/IP
effect, not the function's. Run again on this drop's code: drop 6's
memory device and two-channel scenarios against the gadget function in
QEMU over `dummy_hcd`, 47 and 9 in each layout, with drop 6's result in
every row (1.0.0: 49 passed, 4 skipped, 3 showed KI-45; Errata 1: 50
passed, 5 skipped, 1 showed KI-45), no kernel report. Not run again,
drop 6's results: the layout check and the channel switch and reset
scenarios against the gadget function, the host against a model of a
device, and the hardware runs (the host side's code is drop 6's, the
gadget function's differs by this fix). Not run on a hardware USB
device controller.
The gadget function's KUnit suite on 4 CPUs with KASAN and lockdep,
on this drop's code: the 1.0.0 layout had one test failure in each
run (2 runs, 79 passed, 4 skipped, 1 failed:
`f_obmf_test_reset_at_udc`, a check in the test itself, its fix
planned for a later drop), with no kernel reports; Errata 1 skips that
test (1 run, 74 passed, 10 skipped).
Two cases of the same suite, `f_obmf_test_in_cancel_refill` (new in
this drop) and `f_obmf_test_out_held`, can fail falsely under a
schedule no run has shown, more likely with preemption or several
CPUs: each clears an injected refusal of a receive request before it
stops the function's retry work, which can queue that request in
between; a failure of the test only, whose fix is planned for a later
drop.

## Drop 6 (2026-12-08)

The host side of this drop. The gadget function, its MTD driver and
the memory device they read from the host are described in the
device-side part of this section.

Added:

- The memory device host driver, `obmf_memdev_host.ko`: for each memory
  device channel the device consumes (DEVICE_ROLE 1, OBMF-ICP 1.0.0,
  5.12, Table 59), a RAM-backed MTD device, `/dev/mtdN`, named after the
  channel, from which the device's Memory Reads are answered. User space
  writes the image to the MTD device; the device is served only whole
  images: the image is committed when a writer closes the MTD device
  after writing every byte of it since the last commit (an erase does
  not count as written), and a partial write, an erase alone or a writer
  that keeps the device open commits nothing. A channel the host
  switches stays off until the first commit, so the device never sees it
  without an image, unless it is still on from before the bind and the
  switch-off at bind is put off or fails (reads answered busy until an
  image is in place). On such a channel a new image switches the
  channel off, answers every read of the old image, puts the new image
  in place and switches the channel on again (on a channel the device
  switches, in the Errata 1 build, the new image is put in place while
  the device may be reading it: KI-53, below); the same bytes again
  change nothing. The image is lost when the driver unbinds. A
  switch-on the device refuses or does not answer is tried 5 times,
  200 ms apart, then logged (`channel <n>: not switched on: <errno>`),
  and the next commit tries again (in the Errata 1 build not always:
  KI-56 and KI-59, below); a
  channel with no image 300 s after its bind is logged (`no image
  committed 300 s after bind`); a channel the host switches that an
  earlier binding left on is switched off at bind (tried once; put off
  or failed, reads are answered busy until an image is in place). The
  kernel needs `CONFIG_MTD`. Built with `OBMF_MEMDEV_HOST` (in a kernel
  tree `CONFIG_USB_OBMF_MEMDEV_HOST`), or with the build profile
  `memdev-host` (below). For a bench BMC only: a plain `make` builds
  it where the kernel has MTD; leave it out with `OBMF_MEMDEV_HOST=n`,
  as the build commands of `README.md` do ("Memory device: bench BMC
  only"; its profile example `make OBMF_PROFILE=memdev-host`, marked
  bench only, builds it).
- The host switches on and off the channels the device consumes and a
  host driver serves (OBMF-ICP 1.0.0, 4.3 step 2a): today only the
  memory device. Discovery keeps such a channel when it finds it off;
  its driver sets CHANNEL_ENABLE when it is ready to serve (the memory
  device host: at the first commit of an image), and the channel is
  switched off when the driver unbinds, each with one channel 0 write
  (in the layout of OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026) an apply, made
  only on a channel whose RUNTIME_CONFIG_SUPPORTED reads 1, and not at
  unbind while another party's change is pending, below). A failed
  switch-off is logged (`channel <n>: not switched off: <errno>`),
  except after the device has gone. Every other channel is left as the
  device has it, as before; on LSTP devices nothing is switched.
- After an answer the host could not send on a memory device channel
  it switches, once the interface is live (not while it binds: KI-60,
  below), the host resets that channel alone with CHANNEL_RESET
  (OBMF-ICP 1.0.0, 5.15, Table 65). In the 1.0.0 layout the reset is
  written with CHANNEL_ENABLE while the host keeps the channel on (on,
  with its image, and no new image waiting to replace it), so such a
  channel stays on; otherwise the reset switches it off. In the Errata
  1 layout it is CHANNEL_RESET alone and the host takes the channel as
  off. The host then switches a channel taken off on again with the
  image last committed (below), except a channel the device switches
  after the reset, and except after a 1.0.0 reset that failed
  or a reset that a suspend, a transport failure or the device's loss
  cut short (after a suspend
  the resume writes the reset again; after a transport failure or the
  device's loss nothing more is written to the channel). It
  drops the device's requests on that channel from the lost answer
  until the reset write is answered (the device sent them before it
  took the reset), waits up to 1 s for CHANNEL_RESET_DONE, reading it
  every 10 to 40 ms, and logs `channel <n>: reset: <m> device
  requests discarded`. A reset that fails is logged (`channel <n>:
  reset failed: <errno>`) and the channel is served as it is. On every
  other channel a lost answer is reported as before and nothing is
  reset. The reset assumes a device that drops the channel's pending
  requests before it answers the reset write; with one that answers
  first, a read can get the data of another after the reset, from the
  reset itself on (KI-58, below), so with firmware whose order is not
  known, or known to answer first, no memory device read the channel
  served from its first lost answer on (`channel <n>: answer not
  sent`, or a rise of the interface's `events/answer_not_sent`,
  `events/channel_reset` or `events/channel_reset_failed`, which count
  for the whole interface: where the log does not name the channel,
  every memory device channel of the interface) is
  trusted, whether the reset then succeeds or fails, until the USB
  device was reset or replugged, the image committed again and the
  bytes checked: neither the reset line nor `obmf/state` reading
  `live` shows them right.
- The out-of-tree build chooses its modules: one `make` variable per
  module (`OBMF_CORE`, `OBMF_I2C`, `OBMF_TTY`, `OBMF_GPIO`, `OBMF_SPI`,
  `OBMF_MEMDEV_HOST`, and the device-side modules), `y` to build it and
  stop if the kernel lacks what it needs, `n` to leave it out, unset to
  build it when the kernel can take it (but for the core, I2C and serial
  modules, KI-61, and the gadget function against a kernel header
  package, KI-62, below); `OBMF_PROFILE=memdev-host` builds only
  `obmf.ko` and `obmf_memdev_host.ko`, for a bench BMC only (above).
  `make modules_install` installs what
  was built, to `<root>/lib/modules/<release>/updates/`; the Makefile
  takes the kernel tree from `KERNEL_SRC` when `KDIR` is not given, so a
  Yocto module recipe needs no install step of its own. A kernel without
  `CONFIG_AUXILIARY_BUS` stops the build before anything is compiled,
  with "the kernel has no CONFIG_AUXILIARY_BUS: enable a driver that
  selects it".
- A read-only attribute `obmf/state` on the USB
  interface: `live`, or `needs_reset` while the device needs a reset of
  the USB device to work again (a transport failure stopped it; a
  channel 0 request got no response and a later one was refused for
  it; or a channel reset after an unsent answer failed, before it was
  sent or before the device confirmed it). Not every such need shows:
  an answer sent after a failed reset can end its cause early (KI-64,
  below), and an answer lost while the host binds sets none (KI-60,
  below). The driver samples the value when its work runs and, only if
  it differs from the last one sent, wakes `poll()` on the file and
  sends a uevent with `ACTION=change` and `OBMF_STATE=<value>` on the
  interface, so a udev rule can act on it, best effort: a state that
  comes and goes before then, or a cause that begins or ends while the
  value stays `needs_reset`, wakes and sends nothing, and a uevent that
  cannot be sent is not sent again; a consumer reads the file when it
  starts, after each wake or uevent, and at intervals if it takes
  uevents only. The kernel log has a line at each event that sets a
  cause (the refused request's and the failed reset's lines rate
  limited), which can come again while the cause holds (a channel
  reset that fails again logs again), but not whether it still holds.
  A device whose configuration cannot be read is given up as before:
  the interface's unbind uevent is that signal, and the file goes with
  it.
- ABI documentation for the interface's `obmf/name`
  and `obmf/state`, in
  `Documentation/ABI/testing/sysfs-bus-usb-devices-obmf`.
- Both register layouts of OBMF-ICP 1.0.0: the layout of 1.0.0 as
  published, and the layout of OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026),
  which moves the channel 0 registers from CONFIG_STATUS on, every
  channel's registers from CHANNEL_STATUS on, and the 2-byte fields of
  a GPIO channel's configuration entry (Table 77). The layout is chosen
  when the driver is built: `CONFIG_USB_OBMF_LAYOUT_1_0_0`, `y` by
  default (the 1.0.0 layout); set it to `n` for a device built to
  Errata 1 (out of tree: `OBMF_LAYOUT_1_0_0=n` on the `make` line;
  `make` prints `obmf: layout 1.0.0` or `obmf: layout errata1`). A
  device reports the
  same version in both layouts, so the driver cannot tell them apart:
  build it for the layout of your device's firmware, and check a built
  module with `modinfo -F layout obmf.ko` (`1.0.0` or `errata1`). The
  bind line names the layout ("OBMF-ICP 1.0 device '<name>' (layout
  1.0.0): ..." or "(layout errata1)"), as does a failed discovery
  ("discovery failed (layout errata1): <errno>"). With Errata 1 a
  channel's payload limits count the payload only; with 1.0.0 the
  driver keeps its reading that they count the 4-byte header. The
  1.0.0 option is for the transition: a later drop makes Errata 1 the
  default, and the option then goes away. LSTP devices are not
  affected.
- In the Errata 1 build, the host follows Errata 1 where it switches and
  resets a memory device channel. A switch is an apply: the host writes
  CHANNEL_ENABLE with APPLY_CONFIGURATION, waits up to 1 s for the apply
  to complete, and takes the switch once CHANNEL_ENABLED reads as
  written, whatever CONFIGURATION_VALID reads (KI-59, below); an apply
  that never completes leaves the switch pending, tried again in the
  background with no line (KI-56, below). While another party's
  configuration change is pending on the device (an apply option, a
  lock selection, an apply, reset or commit in progress) it writes
  nothing: the switch is deferred (`channel <n>:
  switch deferred, other party's change`, then at most once a minute
  `channel <n>: still deferred after <s> s, <c> checks`) and checked
  again 200 ms later, then twice as late each time up to 10 s, and at
  once after a resume. A channel whose RUNTIME_CONFIG_SUPPORTED reads 0
  is switched by the device, not the host (`channel <n>: runtime
  configuration not available`), so a new image is put in place while
  the device may be reading it. A channel reset is CHANNEL_RESET alone;
  after it the host, with an image committed, switches the channel on
  again with that image, unless the device switches it then, or a
  suspend, a transport failure or the device's loss cut the reset short.
  At unbind, another party's change pending leaves the channel on
  (`channel <n>: left on, other party's change pending`). New
  per-channel counters: `switch_deferred`, `device_switched`,
  `own_apply_pending` and `own_reset_pending`.
- I2C bus recovery: a channel whose configuration
  offers it (Table 79, BUS_RECOVERY_SUPPORTED) gives its adapter the
  I2C core's bus recovery, which clears the sticky status, sets
  TRIGGER_BUS_RECOVERY and reads BUS_RECOVERY_SUCCESS or
  BUS_RECOVERY_FAILED (Table 69) for up to 100 ms.
  The driver runs it itself, once, when a
  transfer fails with the I2C timeout or Bus Busy status and
  I2C_CONTROLLER_STATUS shows SDA held low (SDA_LOW_TIMEOUT) with the
  device's automatic recovery off (AUTO_BUS_RECOVERY_ENABLE clear); the
  transfer still returns its own error. SCL held low alone, and SDA
  held low with the device's automatic recovery on, are only logged.
  The driver never changes AUTO_BUS_RECOVERY_ENABLE. Lines: `bus
  recovered`, `bus recovery failed: <errno>`, `bus recovery failed on
  the device`, `bus recovery: no result in <ms> ms`, `SCL held low, no
  bus recovery`, `SDA held low, the device recovers the bus`, each
  counted in the interface's `events/` (`i2c_recovered`,
  `i2c_recovery_failed`, `i2c_recovery_no_result`, `i2c_scl_held`,
  `i2c_device_recovers`). The SDA-held status the driver reads can
  be stale, and on a bus shared with another I2C controller a
  recovery can cut that controller's transfer (KI-49, below). The
  host starts no
  recovery on LSTP adapters; another kernel caller of
  `i2c_recover_bus()` can, on any channel that offers it (KI-49; on
  LSTP the status reads and control updates of the device's other
  channels wait for it, KI-28, below).
- The interface's debugfs directory exists from the bind on, during
  discovery and after a failed one, so its counters show a discovery
  in progress; the transfer fault injection files `fail_bulk_in` and
  `fail_bulk_out` are there from probe (before, they were added only
  when the bind work happened to win a race).
- For function drivers (`include/linux/usb/obmf.h`):
  `obmf_request_owed()` collects the late answer to a request that
  timed out; `obmf_fdev_switch()` and `obmf_fdev_switched_on()` switch
  a channel the host switches; the optional `channel_reset` operation
  of `struct obmf_fdev_ops` lets the driver of such a channel write its
  CHANNEL_RESET itself, with `obmf_fdev_reset()` (the memory device
  host uses it to keep CHANNEL_ENABLE as it holds it); the kernel-doc
  of `obmf_request()` lists every errno it returns. `struct
  obmf_channel_info` gains `max_answer`, the longest answer the host
  sends on the channel. `obmf_request_status()`
  also returns the status byte of the answer.
- Unit tests: the memory device host (commits, new images, switching,
  the channel reset, two memory device channels on one device, the
  image served as committed); the hold after a timeout and its ends;
  discovery's drain, late wait and retry; the unbind's answers to
  queued device requests; the device requests kept before discovery
  and answered after it; the message limits; the serial port's owed
  answers; in the Errata 1 build, the switch as an apply, its deferral
  and the channel reset. The counts are under Tested, below.

Changed:

- After a request gets no response in time, its channel is held until
  the late response comes, with no timer (before: for at most one
  default timeout, 1000 ms, after which a still later response could
  answer the next request). A request whose bulk OUT transfer fails or
  times out after the USB core accepted it sets no hold (KI-48, below).
  OBMF-ICP keeps one outstanding request per channel and gives
  responses no tag (OBMF-ICP 1.0.0, Table 1 #15 and Table 3), so only
  the late response, a transport failure, an unbind or an unplug ends
  the hold; an unbind or a transport failure ends it on the host only,
  and the device may still send the response, to the
  next binding (KI-47 below). A request on a held channel waits up to
  its own timeout for the hold to end, then fails with `EBUSY`, nothing
  sent; the channel's `held_refused` counts it, and one line per held
  period says so (`channel <n>: reply owed, request refused`,
  `events/channel_held`). The late response answers only the request
  that timed out. During a software unbind of the interface, such a
  refusal stops the device, as a timeout already did.
- Serial: after a write gets no answer in time, the driver no longer
  sends the same characters again (a device that took them would get
  them twice; a write whose transfer timed out still is, KI-48 below):
  it waits for the answer the device owes, whose count
  says how many it took. The owed characters count in
  `chars_in_buffer`, so a close's `closing_wait` waits for them; at the
  end of a close, at a hangup, a flush, an unbind, an unplug or a
  transport failure they are forgotten, counted in `tx_dropped` with
  no line. A break is refused with `EBUSY` while an answer is owed. A
  refusal, a busy or a timeout status is still sent again, as before.
- Serial: every request waits the same, the default response timeout
  plus twice the characters' time on the wire. Before, each request
  that got no answer doubled the wait of the next ones, up to 10 s,
  until the port was opened again; the hold above now keeps a late
  answer from meeting a later request, except after a transfer that
  fails or times out once the USB core accepted it (KI-1 and KI-48,
  below).
- Before discovery's first pass the host now reads what the device still
  sends for an earlier binding, until 1 s passes with nothing (while the
  device keeps sending, it stops waiting about 30 s after discovery
  starts, the last 1 s wait ending up to 1 s later), as it already did
  between passes, so each bind takes about 1 s more: responses are
  dropped (counted in `ch0/rx_late`), and a device request is kept, one
  per channel, and answered after discovery (Fixed, below, with its
  exceptions; counted in `rx_early`). An answer the device sends after
  that wait has ended, which can be within seconds of the bind, is not
  drained (KI-47, below). It sends the device nothing to reset it. A
  discovery read that gets no response holds channel 0; the bind waits
  one more response wait (1 s) for the late response and runs discovery
  once more (`discovery: late response, retrying`); with no response by
  then the bind fails with `discovery failed: -ETIMEDOUT` (on an
  OBMF-ICP device the line names the layout, below) and the interface is
  released. A discovery that runs out of its time budget between passes
  fails the bind at once. On OBMF-ICP and LSTP devices alike.
- Every device request the host has read is answered once, except some
  read before the channels are: they are not answered if the bind fails
  or the driver is unbound first, a second one on a channel is dropped
  (Fixed, below: KI-47 in part), and a kept one can give way to a later
  one (KI-66, below); and except those it discards on a memory device
  channel it resets (the channel reset, above), and an answer whose
  send fails (logged, "answer not sent", and not sent again). A request
  that finds the queue full gets the default answer after the requests
  queued before it: for a GPIO Interrupt Notify that is success though
  the Notify is dropped, and with more than one owed on a channel the
  answers share one command byte (KI-76). An unbind now stops
  reading the device first and then answers the requests still queued
  with the default answer, before the transport stops; a request a
  driver kept and then dropped gets the default answer too (before, both
  were left unanswered and the device's channel stayed waiting). A
  request that waits for no answer is still only counted.
- A memory device request is answered invalid, with no payload, on a
  channel the device produces, as the Producer sends no request
  (OBMF-ICP 1.0.0, 5.12, Table 59), and on a channel the device
  consumes when it is shorter than its Command, Address and Data Size
  (Table 61). Before, both got the default answer, busy.
- Each channel's messages are limited to 4 KiB of payload plus the
  header, the largest MAX_READ_SIZE example of OBMF-ICP 1.0.0 Table 87,
  and the host's own transfers to that; a device that declares larger
  transfer sizes gets one notice line (`wr/rd transfer sizes <w>/<r>,
  message limit 4100`). The bulk IN buffer holds the declared read
  size plus one header. A device request above its channel's limit
  is refused, status 0x06 (Table 4) or 0x41 on a memory device
  (Table 60), and logged
  (`channel <n>: device request of <len> bytes, limit <max>`,
  `events/device_request_too_large`).
- A bulk IN transfer longer than the read transfer size the device
  declared is logged at warning level, rate limited (`bulk in
  overflow: more than <n> bytes`), and counted in `events/in_overflow`
  (before: a debug line among the other transfer errors). It still
  counts toward the errors in a row that stop the device.
- A channel's send buffer, response buffer and device request records
  are allocated when its function driver enables it, and freed when the
  driver unbinds (before: at discovery for every channel, up to 80 MiB
  for a device with many large channels). A device request on a
  channel without them gets the default answer; a request on such a
  channel fails with `ENODEV`.
- A response longer than the caller's buffer is cut to it, with a
  rate-limited debug line, instead of failing with `EPROTO`: OBMF-ICP
  gives most responses no total length, and a device may append a
  field within its protocol version. A response shorter than its
  fields, a wrong echo and a payload above the channel's limit are
  still refused; MMIO responses keep their exact lengths. On LSTP the
  same: I2C and SPI read data is cut to the count of the request, the
  data of responses that carry none is dropped, and so are GPIO states
  past the lines asked for; fewer bytes than asked are still refused.
- Reserved fields are no longer checked: the Read Length of a
  write-only I2C response (Table 28), the data of an Interrupt Notify
  entry (Table 18) and bits [15:12] of GPIO_INDEX (Table 77). Before, a
  nonzero value failed the write, dropped the interrupt, or refused the
  whole GPIO channel. A reserved value in a GPIO line's data still
  fails the read (KI-72, below).
- GPIO and IPMI responses are matched to their request on the whole
  command byte (Tables 19 and 47; before: bits [3:0] only, the SPI
  command field); a mismatch fails the request with `EPROTO` and counts
  as a protocol error. I2C keeps bits [6:0], SPI bits [3:0].
- A failed switch-off at a function driver's unbind is no longer
  reported after the device has gone (every replug logged "not
  switched off: -ENODEV" before).
- A GPIO interrupt disable that fails is not sent again: freeing an
  interrupt on a device that does not answer now waits one timeout,
  not two.
- A request in progress when the interface unbinds
  or the device is unplugged now fails with `ESHUTDOWN` (before:
  `ENODEV`); a request made after that still fails with `ENODEV`, as
  does one the USB core refuses before the disconnect runs. I2C users
  still see `ENODEV`; GPIO, SPI and serial callers may now see
  `ESHUTDOWN`. The memory device's MTD reads and writes are unchanged
  (`ENODEV`).
- A send the USB core refuses because the host controller has stopped
  (it is being removed, as when a dock is unplugged, or has died), or
  because the device is already marked gone, now fails with `ENODEV`
  and is not counted as a transfer error (before: `EIO`, counted in
  `tx_urb_errors`).
- Each message is bounded by the limit of its
  kind (OBMF-ICP 1.0.0, 5.15, Table 65): answers to device requests by
  MAX_RESPONSE_PAYLOAD_SIZE, cut to what the host can send, and device
  requests by MAX_REQUEST_PAYLOAD_SIZE (before: both by one limit). The
  memory device host serves reads up to the answer limit. On a channel
  whose two limits are equal nothing changes.
- Channel 0 reads ask at most 62 data
  bytes, and at most the read transfer size less the header and the
  2-byte MMIO head, so the response payload stays within the 64 bytes
  every device must take on channel 0 (OBMF-ICP 1.0.0, 5.15) whichever
  response form it uses (before: 64 data bytes).
- When an unbind stops reading the device,
  no bulk IN transfer is submitted after it, even from the transport's
  retry work: no device request is read after the unbind has answered
  those read before.
- An MMIO response without the 2-byte head of
  OBMF-ICP 1.0.0 Table 5 is still taken, and now logged once per
  binding (`channel <n>: MMIO read response of <len> bytes without the
  2-byte head of OBMF-ICP 1.0.0 Table 5, accepted as data only`, or
  `channel <n>: MMIO write response without the 2-byte head of
  OBMF-ICP 1.0.0 Table 5, accepted`) and counted in
  `events/mmio_no_head`. The head is the specification's form; a
  device without it should add it.

Fixed:

- KI-29: every channel discovery kept had message buffers of the
  device's full transfer sizes, whether a driver bound it or not
  (Changed, the message limits and the buffers).
- KI-32: after a system suspend that failed because the SPI core could
  not stop the controller's queue in time, every later SPI transfer
  failed with `ESHUTDOWN` until a rebind; the driver now clears the
  suspended mark the SPI core left (the SPI core's part is KI-39).
- KI-37, found after drop 5 and present in drops 4 and 5: when the
  answer to a GPIO interrupt trigger change was lost after the device
  took the new trigger, changing the trigger back sent nothing, and the
  device kept reporting the other edges. A trigger with no answer in
  time, or with a malformed answer, now leaves the device's trigger
  unknown, so the next change is sent whatever it is.
- KI-46, found and fixed during this drop's development (no earlier
  drop had the memory device host): an image change whose switch-off
  did not go through at once could serve the device an image nobody
  committed, part of two images or erased blocks. The host now keeps
  the committed image apart until it is in place; this takes one more
  buffer of the image's size per memory device channel.
- The transfer fault injection files could be missing (Added, debugfs).
- KI-47 in part, found after drop 5: a device request that reaches the
  host before it has read the channels (serial input right after the
  device is plugged in, reset or bound again) was dropped without an
  answer, so that device channel waited for good. It is now kept, one
  per channel, and answered once the channels are read, with the answer
  of a channel no driver serves (for serial input the NACK of no
  characters taken, so a device that keeps the characters may send them
  again; a GPIO Interrupt Notify gets success; a GPIO Interrupt Notify
  Datagram, and on an LSTP device any GPIO interrupt, needs no answer
  and is dropped). New interface counter `rx_early`. If the bind fails
  before the channels are read, the kept requests are not answered and
  the host says so in one line
  (`<n> device requests not answered: reset the device`,
  `events/early_unanswered`): reset the USB device or replug it. An
  unbind before the channels are read also leaves them unanswered, with
  no line. A second request on a channel before then is dropped, and a
  kept one can give way to a later one (KI-66, below). A late answer the
  device owes the old binding is still KI-47 (below).

Known issues:

- Closed: KI-29 and KI-32 (Fixed, above).
- New: KI-36 (GPIO and IPMI responses were matched on bits [3:0] of
  the command byte only), found after drop 5 and present in every
  earlier drop. This drop compares the whole byte (Changed, above); the
  item stays open until a device's Set Interrupt Config replies are
  captured with the whole byte echoed.
- New and already fixed (listed for the record, not open): KI-37,
  found after drop 5 and present in drops 4 and 5, and KI-46, found
  and fixed during this drop's development (both under Fixed,
  above); KI-41, KI-43 and KI-44, of the gadget function, found and
  fixed during this drop's development (under Fixed in the device
  side's part, below).
- New: KI-38 (a GPIO trigger change whose bulk OUT transfer fails with
  a transfer error is taken as refused, though the device may have
  taken it), KI-39 (the SPI core marks a controller suspended even when
  its queue did not stop; the driver works around it, KI-32) and KI-40
  (on the LSTP firmware of our development board, an SPI request gets
  no answer while the serial and I2C channels are both busy), found
  after drop 5 (KI-40 is present in drop 5 too).
- New: KI-42 (the MTD core drops the module reference before it calls
  the driver's release, so unloading the memory device host while one
  of its removed MTD devices is still being closed can run freed code;
  a fix of the MTD core has been posted upstream by another
  contributor), which comes with the memory device host.
- New: KI-45 (after one lost answer to the host's own channel 0
  request, the host refuses every later one until that answer comes
  late or the interface is bound again, so a memory device channel
  cannot be switched on or off meanwhile; accepted:
  the driver reports it and `obmf/state` reads
  `needs_reset`), which comes with the hold and the switching.
- New: KI-47 (an unbind and bind of the host driver is not seen by the
  device, so a response it still owed to the old binding can answer a
  request of the new one of the same command and size, a wrong result;
  accepted for late answers: reset the USB device or replug it instead
  of rebinding when a request was held or in progress), found after
  drop 5 and present in every earlier drop. Device requests that come
  before the channels are read are answered since this drop (Fixed,
  above).
- New: KI-48 (a request whose bulk OUT transfer fails after the USB
  core accepted it, with a transfer error or a stall or by not
  finishing within the request's wait, leaves its channel free; if the
  device took the request and answers it after the next request on
  that channel was sent, that answer is taken as the next request's,
  and a serial write whose transfer timed out is sent again, so its
  characters can reach the line twice;
  accepted for this drop, the fix follows it), found after drop 5.
- New: KI-49 (an I2C channel's bus status bit for SDA held low is
  sticky, so one latched earlier can start a bus recovery that was not
  needed, and on a bus shared with another I2C controller a recovery
  can cut that controller's transfer; accepted: the host's recovery
  assumes the channel's controller is alone on its bus, so keep it the
  only controller there from before `i2c-obmf.ko` loads with the device
  present, as the adapter can reach its bus as it registers; a recovery
  that another kernel caller asks the I2C core for, on any channel that
  offers it, LSTP channels included, and the device's own automatic
  recovery reach the bus as well), which comes with the I2C bus
  recovery.
- New, in the Errata 1 build, with the switching as an apply (Added):
  KI-50 (the host's reset of a memory device channel after a lost answer
  clears another party's pending apply options and lock selection, and
  replaces a configuration it applied but did not commit), KI-51 (the
  host's switch applies configuration data another party wrote and has
  not applied, and waits while another party's change is pending), KI-52
  (a memory device channel is left on at unbind while another party's
  change is pending), KI-53 (a memory device channel without runtime
  configuration is switched by the device, so a new image is put in
  place while the device may read it, and a channel the device has off
  at bind is not served while the driver stays bound) and KI-54 (on a
  device that supports configuration locking and is not yet locked, the
  host's switch changes the applied configuration of an unlocked
  channel, so a later global commit locks what the host applied);
  accepted for this drop.
- New: KI-55 (in the 1.0.0 build each CHANNEL_CONTROL write of the host
  carries MANUF_CONFIG_LOCK_REQUEST as 0, which may drop a lock
  selection a manufacturing tool made while the driver was bound; the
  specification does not say what a 0 there does).
- New: KI-56 (in the Errata 1 build, a device that never clears
  APPLY_CONFIGURATION after the host's switch of a memory device
  channel leaves the switch pending without a report, an image not
  served or not swapped; its `own_apply_pending` counter grows; the fix
  follows this drop).
- New: KI-57 (the driver receives on bulk IN and transmits on bulk OUT
  and does not read a device's optional Interrupt IN endpoint: a device
  that implements it and sends its GPIO Interrupt Notify there, as
  OBMF-ICP 1.0.0 section 5.4.1 asks, delivers no GPIO interrupts to the
  host, and the driver logs nothing. Devices without the endpoint,
  which send GPIO interrupts on bulk IN, are not affected. No device
  known to us has the endpoint; reading it is planned for the next
  drop). It was in every earlier drop.
- New: KI-58 (after an answer lost once the interface is live, not
  while it binds (KI-60), the host resets the memory device channel;
  a device that answers the channel reset write before it drops the
  channel's pending requests can have a read from before the
  reset answered after it, and each later read of the same size then
  gets the data of the read before it. A device that resets before it
  answers the write (our gadget function does) is not affected.
  With firmware whose order is not known, or known to answer first, do
  not trust a memory device read served from the channel's first lost
  answer on (`channel <n>: answer not sent`, or a rise of the
  interface's `events/answer_not_sent`, `events/channel_reset` or
  `events/channel_reset_failed`, which count for the whole interface:
  where the log does not name the channel, every memory device channel
  of the interface), whether the reset then succeeds or fails: the
  wrong bytes can come at the reset itself, before its line, and the
  lines are rate-limited; neither a reset line, its absence nor
  `obmf/state` reading `live` shows the bytes right; reset or replug the
  USB device, commit the image again and check the bytes the device
  reads. Firmware known to answer first makes this issue High: tell
  us; the fix follows this drop).
- New: KI-59 (in the Errata 1 build, a memory device switch on that the
  device reports with CHANNEL_ENABLED 1 and CONFIGURATION_VALID 0 is
  taken as done and not retried; once the configuration is corrected,
  commit a different image, or unbind and bind the host driver and then
  commit the image; the fix follows this drop).
- New: KI-60 (if the answer to a memory read the device sent while the
  host was binding fails to go out, `channel <n>: answer not sent` at
  bind, the host does not reset that channel, and the device's reads on
  it wait until the USB device is reset or replugged; reset or replug
  it when that line appears at bind; the fix follows this drop).
- New: KI-61 (the out-of-tree build takes `obmf.ko`, `i2c-obmf.ko` and
  `obmf_tty.ko` against a kernel without `CONFIG_USB`, `CONFIG_I2C` or
  `CONFIG_TTY`, where the build then fails (not run: read from the
  build's module selection), and `OBMF_I2C=y` or `OBMF_TTY=y` does not
  stop without the subsystem; on such a kernel build the device side
  only, `make OBMF_PROFILE=gadget OBMF_GADGET_MTD=n`, or add
  `OBMF_I2C=n` or `OBMF_TTY=n` to a build command of `README.md` that
  leaves out the memory device modules; the fix follows this drop),
  found after the drop's build tests.
- New: KI-62 (the out-of-tree build takes the gadget function on any
  kernel with `CONFIG_USB_CONFIGFS` and `CONFIG_AUXILIARY_BUS`, and the
  function includes `drivers/usb/gadget/configfs.h`, which a kernel
  header package can lack (the one the kernel's own packaging builds
  carries nothing under `drivers/`), so against such headers a plain
  `make` stops in its compile (not run: read from the build's module
  selection); against headers build `make OBMF_GADGET=n
  OBMF_GADGET_MTD=n OBMF_MEMDEV_HOST=n`, and the device side against
  the device kernel's configured source and build tree; the fix follows
  this drop), found after the drop's build tests.
- New: KI-63 (a bulk IN halt the device signals just before a software
  unbind is still cleared during the unbind; a failing clear is logged,
  counted in `rx_urb_errors` and retried until the unbind stops the
  transport, and ten bulk IN errors in a row stop the core during the
  unbind; nothing is read or lost; the fix follows this drop).
- New: KI-64 (an answer begun before a memory device channel reset that
  fails can, sent after the failure, put `obmf/state` back to `live`;
  take a failed reset from the `channel <n>: reset failed` line; the fix
  follows this drop).
- New: KI-65 (a bulk IN resubmission the USB core refuses while the host
  controller goes away is counted in `rx_urb_errors` and retried until
  the USB core marks the device gone, or until ten bulk IN errors in a
  row, these included, stop the device with "transport failed: -EIO,
  device stopped"; the fix follows this drop).
- New: KI-66 (before the channel table is read, a kept device request
  whose first byte is 5 gives way to a later one on its channel whatever
  the channel's type, as a GPIO Interrupt Notify Datagram would; it
  matters only for a device that sends a second request on a serial,
  I/O or I3C channel before the first is answered; the fix follows
  this drop).
- New: KI-67 (in the Errata 1 build the gadget function logs a refused
  Channel 0 apply but counts it nowhere; count the log line; the fix
  follows this drop).
- KI-63 to KI-67 were found in review of this drop's code and are in it.
  KI-61 and KI-65 were in drops 1 to 5 too.
- New: KI-68 (an output line not set since the bind reads back the
  default output its channel configuration gives, not an error, so after
  a rebind or a device reset a read can give a level the pin does not
  have; set a line before relying on a read of it; that such a read
  fails follows this drop). It was in drops 4 and 5 too.
- New: KI-69 (the channel counter `rx_replaced` never counts: it was
  meant for a kind of channel this driver does not have, so nothing goes
  uncounted; the fix follows this drop). It was in the earlier drops
  too.
- New: KI-70 (after a GPIO Set Values message that fails or times out,
  a read of the lines it carried returns the value set before it, not an
  error, though the device may have taken part or all of it; set the
  line again before relying on a read of it; that such a read fails
  follows this drop).
- New: KI-71 (the host writes no channel configuration: an SPI device
  whose mode differs from the channel's, or whose clock is below the
  channel's, is refused, and a GPIO line's direction cannot be changed;
  KI-6, KI-17 and KI-21 are parts of the same gap; give the device the
  channel configuration the board needs; the writes follow this drop;
  drop 5 listed its GPIO part, "No GPIO drive or bias can be set",
  among the known limits without a number).
- New: KI-72 (a GPIO read answer with a reserved data value fails the
  whole read with -EPROTO, where only that line should be left out, with
  a warning, and a channel with a reserved role is left unused with no
  warning; none of our devices sends such values; the fix follows this
  drop).
- New: KI-73 (a channel's firmware node is matched by its number (and,
  outside ACPI, its class name) only; a node that selects its channel by
  a `channel-name` property matches nothing; select channels by number,
  as these documents describe; matching by name is planned).
- New: KI-74 (a serial device write the host refuses logs no line, and
  one refused while the port is closed is not counted; on firmware that
  does not send a refused write again its characters are lost without a
  trace; the report follows this drop).
- New: KI-75 (the gadget function answers a Channel 0 read past its
  registers with status 0x01, not 0x40, when its answer fits one
  message; a longer read gets 0x06 first; the read is refused either
  way; the fix follows this drop).
- New: KI-76 (a GPIO Interrupt Notify that finds its channel's queue of
  device requests full is not delivered and is owed the default answer,
  success, so a device that receives that answer does not send it again,
  and the log says "request refused"; and when more than one request on
  a channel waits for an answer the full queue owes, each such answer
  carries the command byte of the last one owed when it is sent; found
  in review before this drop; the fix follows this drop). The lost
  interrupt was in drops 4 and 5 too, the first with GPIO interrupts; in
  drops 1 to 3 no driver took a Notify, so each was answered success and
  not delivered, and from drop 3 a full queue logged "request refused".
  The shared command byte was in every earlier drop.
- KI-70 to KI-75 were found by checking the decided behaviour against
  this drop's code; KI-73 was in every earlier drop, KI-74 in drops 2
  to 5 (in drop 1 a write refused for a full buffer logged no line
  either), KI-70, KI-72 and the GPIO part of KI-71 in drops 4 and 5,
  and the SPI part of KI-71 in drop 5.
- Changed: KI-1 (a late reply after a timeout can answer the next
  request): the hold with no timer (Changed) leaves it only where a
  send times out or a transfer the USB core accepted fails (KI-48).
- Changed: KI-4 (a device that omits the zero-length packet can merge
  two messages) is no longer blocked on a specification question: the
  transfer-size reading is settled by OBMF-ICP over USB 1.0; the fix,
  an IN buffer of exactly the declared read transfer size, is planned.
- Changed: KI-6 (serial line settings cannot be changed) is no longer
  blocked on a specification question: Errata 1 (3 Dec 2026), Issue 6,
  defines runtime configuration writes; the fix, the serial function
  writing the line settings through one shared configuration write for
  every function (KI-71), is planned.
- Changed: KI-8 (no SMBus block read or block process call):
  OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026), Issue 3, names the command;
  whether the response starts with the byte count is still open.
- Changed: KI-9 now reads "only the I2C, serial, GPIO, SPI and consumed
  memory device function drivers exist".
- Changed: KI-17 (open drain or open source) and KI-21 (an I2C
  `clock-frequency` that differs from the channel's speed): the host
  writes no channel configuration in this drop (KI-71); each closes
  with that write. The first also says which Sets report the error: a
  request that starts the line at the refused level fails; a later
  Set to it logs the error and returns it only to a kernel caller's
  single-line Set, from Linux 6.15.
- Changed: KI-28 (on LSTP, an I2C bus recovery
  through the channel interface holds the channel 0 lock for a whole
  round trip): every LSTP I2C adapter now offers the I2C core's bus
  recovery, but the driver starts none on LSTP; only a kernel driver
  that calls `i2c_recover_bus()` on the adapter does.
- Changed: KI-26 (the function devices' sysfs attributes have no ABI
  documentation): the interface's `obmf/name` and `obmf/state` now have
  theirs; the function devices' `name` and `channel` do not yet.
- Changed: KI-30 (now: a KUnit build of `obmf.ko` runs its unit tests
  at each load), corrected: a load runs the core's suites only. The
  I2C, serial, GPIO, SPI and memory device host suites (the last new
  in this drop) are built only into a kernel with those drivers built
  in, and run at boot, before user space starts.
- Changed: KI-33 (a bulk OUT stall drops the pending characters of
  every serial port whose send it catches): the message that met the
  stall may have reached the device (KI-48); only those behind it never
  left the host.
- The counts: 60 issues listed in `KNOWN-ISSUES.md`, 94 assumptions in
  `ASSUMPTIONS.md`.

Tested on: the KUnit suites on x86_64 at Linux v7.3-rc6 (418 cases, 518
with LSTP; with Errata 1 all passed, with the 1.0.0 layout all but the
15 cases of the Errata 1 layout's rules, which that build skips); builds
against Linux v7.3-rc6, v6.18.34 and the Raspberry Pi 6.12 kernel,
without and with LSTP, and of the `memdev-host` profile;
the memory device host against the gadget function in a QEMU guest at
v7.3-rc6 with KASAN and lockdep, on both register layouts (the
scenarios under the device side, below), and in the same guest the
host against a model of a device: in each layout 13 scenarios (bind,
I2C, serial, unplugs, rebind, unload, channels the device has off,
the layout, and twice the model in the other layout: no channel
bound), all passed; in the Errata 1 layout also 2 on the I2C and
serial channels' enable, passed, and 28 memory device scenarios: 27
passed, and 1 failed by KI-58: its model answers the channel reset
write before it resets, and one read was answered across the reset
(our gadget function resets first). No kernel report in any QEMU run.
Hardware: the 1.0.0 build on Linux 6.12 (arm64, a
Raspberry Pi 5) with a development microcontroller board running LSTP
firmware and then OBMF-ICP firmware: I2C, serial, GPIO reads and
writes with one output looped to one input, unbinds, a USB reset and
three cable pulls on each (idle, during I2C reads, with every function
in use), and on LSTP SPI through spidev; KI-34 and KI-40 showed as
described. No hardware run set up or received a GPIO interrupt: GPIO
interrupts were tested only with emulation, in the KUnit suites, whose
fake transport plays the device (KI-36).
No Errata 1
hardware was available: the Errata 1 build is tested with KUnit,
against our own gadget function and against the model only.

### The device side: the gadget function and its MTD driver

Drop 5 had no device side: the gadget function `usb_f_obmf.ko`, which
runs on the USB device and reads a memory device from the host, and
its MTD driver `mtd_obmf.ko` are new in this drop, so everything below
is new against drop 5. This section describes them as they are in
this drop.

Added:

- The gadget function, `usb_f_obmf.ko`, for a Linux USB device built
  with configfs gadgets: it presents an OBMF-ICP over USB 1.0
  interface, one bulk IN and one bulk OUT endpoint, whose function
  channels are memory devices that the host produces and the device
  consumes (DEVICE_ROLE 1, OBMF-ICP 1.0.0, 5.12, Table 59). Each
  channel is a directory `memdev.<N>` made in the function's configfs
  directory, `<N>` its CHANNEL_NUMBER, 1 to 16. The function answers
  the host's channel 0 reads and writes from a register image built
  when it binds: the device header, one channel header per channel and
  its configuration data (Table 87), CAPABILITIES 0 (neither WRITEABLE
  nor NO_ERASE) and MEM_DEV_STATUS write protected: the memory is the
  host's and the device only reads it. Every channel 0 answer starts
  with the 2-byte MMIO head of OBMF-ICP 1.0.0 Table 5, a Short Write's
  answer and a refusal included. Built with
  `CONFIG_USB_CONFIGFS_F_OBMF` (out of tree `OBMF_GADGET`), or with the
  build profile `gadget` (below).
- Its configfs attributes. On the function: `obmf_device_name`
  (OBMF_DEVICE_NAME, up to 31 bytes), `vendor_id` and `device_id`
  (VENDOR_ID and DEVICE_ID of Table 64, not the USB idVendor and
  idProduct). On each channel: `channel_name` (CHANNEL_NAME, up to 15
  bytes of UTF-8 without control characters; by default the
  directory's name), `device_size` (1024 to 1048576 bytes, a multiple
  of `erase_size`; default 65536), `erase_size` (a power of two, 1024
  to 1048576; default 4096) and `max_read_size` (64 to 4096; default
  512). They are read when the function binds; a write while the
  function is in a configuration fails with `EBUSY`. A gadget takes
  one `obmf` function, which may be linked into several
  configurations. A bind is refused, with the reason in the log,
  without a channel (`obmf: no channel`), with two channels of one
  name (`obmf: channel name '<name>' used twice`), or with a second
  `obmf` function (`obmf: one obmf function per configuration`,
  `obmf: one obmf instance per gadget`).
- While the host has a channel enabled (CHANNEL_ENABLE, Table 65;
  in the Errata 1 layout, from an apply that sets
  CHANNEL_ENABLE to an apply without it or a reset, below), the
  function adds an auxiliary device `usb_f_obmf.memdev.<I>` under the
  gadget's device, with the read-only attributes `name` (the channel's
  `channel_name`) and `channel` (its number), and logs `obmf: channel
  <n> "<name>": memory device online, <size> bytes`; when the host
  disables the channel or the link goes, the device is deleted and
  `obmf: channel <n> "<name>": memory device offline` logged. Each
  enable gets a new device, also when the host disables and enables
  the channel again at once.
- The MTD driver, `mtd_obmf.ko`: it binds `usb_f_obmf.memdev` and
  shows the memory as a read-only MTD device (type `rom`, no erase),
  `/dev/mtd<M>`, under the auxiliary device and named after the
  channel (after the auxiliary device when the channel has no name);
  with `CONFIG_NVMEM` the MTD core also shows it as
  `/sys/bus/nvmem/devices/mtd<M>/nvmem`. A memory declared writeable is
  refused at probe (`writeable memory not supported`, `EOPNOTSUPP`).
  Built with `CONFIG_MTD_OBMF` (out of tree `OBMF_GADGET_MTD`). For a
  bench only: a plain `make` builds it where the kernel has MTD and the
  gadget function builds; leave it out with `OBMF_GADGET_MTD=n`, as the
  build commands of `README.md` do ("Memory device: bench BMC only";
  its profile example `make OBMF_PROFILE=gadget`, marked bench only,
  builds it).
- Reads of the MTD device go to the host as Memory Reads (Table 61)
  of at most `max_read_size`, one at a time on the channel. A read
  fails with `EBUSY` while the host has no image, `ETIMEDOUT` when the
  host does not answer in 1 s, `ENODEV` once the channel has gone
  offline (for good: a read of the device of an earlier enable fails
  so), `EINTR` when the reader is killed, and `EIO` on any other
  answer. A read the host refuses for its size (status 0x41, Table 60)
  is sent again at half the size, down to 64 bytes, until the host
  next enables the channel (`obmf: <n>-byte read refused, reading <m>
  bytes`).
- One request is outstanding per channel (OBMF-ICP 1.0.0, Table 1 #15):
  after a read the host did not answer in time, the channel waits for
  that answer, and a read meanwhile waits up to 1 s, then fails with
  `EBUSY` with nothing sent (`obmf: read at <addr>: held, an answer is
  owed`). The answer, however late, a channel reset, the read's IN
  transfer failing or being cancelled (taken as not having reached the
  host, though it may have: KI-48, below), an interface reset or
  disable, or the link going end the wait; the host disabling the
  channel does not.
- Channel reset (CHANNEL_RESET, Table 65): the function drops the
  channel's request and any answer not taken yet, ends the wait above,
  drops a configuration the host wrote and did not apply, and sets
  CHANNEL_RESET_DONE within the write that asks for the reset. A
  Memory Read the reset dropped is sent again at once, up to 5 times;
  the reader gets the data, and `EIO` (`obmf: read at <addr>: reset,
  failed`) only when every try of one Memory Read was dropped. The
  auxiliary device, and with it the MTD device, stays across a reset
  that leaves CHANNEL_ENABLE set: a reset is not a new image.
  That is the 1.0.0 layout. In the Errata 1 layout the
  gadget function keeps a channel disabled after a channel reset from
  the host: its MTD device goes away, a read whose Memory Read is
  outstanding then, or that sends one after, fails with `ENODEV` (one
  that has taken its last answer still completes), and a new
  `/dev/mtd<M>` appears once the host enables the
  channel again, which the host of this drop does after each reset
  while it serves an image, retried as any switch, except after a
  reset that a suspend, a transport failure or the device's loss cut
  short (after a suspend the resume writes the reset again; after a
  transport failure or the device's loss nothing more is written to
  the channel).
- Runtime configuration (OBMF-ICP 1.0.0, 5.15): a host may write a
  channel's configuration and apply it; the function takes an apply
  that changes nothing and refuses any other. A refused apply keeps
  the gadget's configuration, reports CONFIGURATION_VALID 0,
  HEALTH_STATUS 3 and CHANNEL_ERROR_INDICATOR on that channel, clears
  RUNTIME_CONFIG_APPLIED (Table 64), and logs `obmf: channel <n>:
  configuration change refused`. A request the host sends on a memory
  device channel, which carries only the device's requests, is refused
  (`obmf: channel <n>: host request refused`).
- A receive transfer the USB device controller refuses to queue is
  kept and queued again at the next completion or send, and when
  nothing else comes by a retry from 10 ms, doubling up to once a
  minute; when the controller still refuses after 1 s, one warning per
  binding (`obmf: OUT requests refused by the UDC, retrying`).
- The functional descriptor's two transfer sizes are the largest
  message of any channel, header included, and at least 70 bytes, the
  answer to a 64-byte channel 0 read with its header and head (516 at
  the default `max_read_size`).
- Counters in debugfs, `usb/<gadget device>/` (`rx_malformed`,
  `ch0_requests`, `tx_errors`, `tx_cancels`, `rx_no_channel`,
  `rx_requeue`, `rx_requeue_fail`, `rx_stale`, `set_alt_errors`,
  `rx_parked`) and `ch<N>/` per channel (`tx_requests`, `rx_answers`,
  `timeouts`, `rx_late`, `status_errors`, `size_cuts`, `held_reads`,
  `rx_refused`, `add_errors`, `applies`, `apply_rejected`, `resets`,
  `reset_reads`, `unsent_reads`).
- ABI documentation:
  `Documentation/ABI/testing/configfs-usb-gadget-obmf` (the configfs
  attributes and what a read returns) and
  `Documentation/ABI/testing/sysfs-bus-auxiliary-devices-usb_f_obmf`
  (`name` and `channel`); `Documentation/usb/gadget-testing-obmf.rst`, a
  section for `Documentation/usb/gadget-testing.rst`.
- For the MTD driver, `include/linux/usb/obmf.h` declares the gadget's
  memory device (`struct f_obmf_memdev`) and its read,
  `f_obmf_memdev_read()`, besides the wire structures the host and the
  gadget share.
- Both register layouts of OBMF-ICP 1.0.0 on the
  device side, as on the host: the layout of 1.0.0 as published, and
  the layout of OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026).
  `CONFIG_USB_F_OBMF_LAYOUT_1_0_0`, `y` by default (the 1.0.0 layout);
  `n` for a host built for Errata 1 (out of tree:
  `OBMF_LAYOUT_1_0_0=n`, the same switch as the host's). The function
  names its layout when it binds (`obmf: OBMF-ICP register layout
  1.0.0` or `... errata1`), and `modinfo -F layout usb_f_obmf.ko`
  prints the layout a built module has. With Errata 1 a channel's
  payload limits give the payload only (`max_read_size`), and a
  refused apply leaves RUNTIME_CONFIG_APPLIED as it was. A channel
  reset reloads the configfs values in both layouts. The MTD driver
  reads no register and is the same in both.
  With Errata 1 the memory device channels report
  RUNTIME_CONFIG_SUPPORTED 1, in channel 0's CONFIG_STATUS and in each
  CHANNEL_STATUS, and the refusal above is kept: an apply of the
  configuration in force is taken, and it enables or disables the
  channel as CHANNEL_ENABLE is written with it; CHANNEL_ENABLE written
  alone enables nothing and reads back until the next apply or reset.
  The enable state is reported in CHANNEL_STATUS CHANNEL_ENABLED.
  HEALTH_STATUS stays 1 on a disabled channel whose configuration is
  valid, not 2 "Channel Disabled", and is 3 after a refused apply,
  enabled or not.
- Unit tests: the KUnit suites `usb_f_obmf` (channel 0 registers, the
  options, message handling, memory reads, the hold, the channel
  reset, the receive retry) and `mtd_obmf` (the MTD driver on a fake
  auxiliary device), run without a USB device controller. The counts
  are under Tested, below.
- The build profile `gadget` builds `usb_f_obmf.ko` and `mtd_obmf.ko`
  only, no module of the host; add `OBMF_GADGET_MTD=n` except on a bench
  (above). `OBMF_GADGET` needs a kernel with
  `CONFIG_USB_CONFIGFS` and `CONFIG_AUXILIARY_BUS`, and the kernel's
  `drivers/usb/gadget/configfs.h`, which a header package can lack
  (KI-62, above); `OBMF_GADGET_MTD`
  needs the gadget function and `CONFIG_MTD`. As for the host modules,
  `y` stops the build before compiling when the kernel lacks what the
  module needs (`OBMF_GADGET=y needs a kernel with CONFIG_USB_CONFIGFS
  and CONFIG_AUXILIARY_BUS`, `OBMF_GADGET_MTD=y needs OBMF_GADGET and a
  kernel with CONFIG_MTD`), and `n` leaves it out.

Fixed (found and fixed during this drop's development; no earlier drop
had the gadget function):

- KI-41: when the host reset the channel while a read it had refused
  for its size was being sent again smaller, the function halved the
  size once more instead of ending the read. A reset now drops only
  the try in flight, which is sent again at the same size, up to 5
  times, in the 1.0.0 layout; in the Errata 1 layout a reset ends the
  read with `ENODEV` (Added, the reset).
- KI-43: a read queued just after the USB device controller
  disconnected failed with `EIO` and a warning; it now ends with
  `ENODEV`, as every other read of a device that goes.
- KI-44: each receive transfer the USB device controller refused to
  queue was lost, and two such refusals stopped the function receiving
  until the host set the interface again. They are now queued again
  (Added, the receive retry).

Known issues:

- KI-42 (the MTD core drops the module reference before it calls the
  driver's release) affects `mtd_obmf.ko` as it does the memory device
  host: an unload of `mtd_obmf` retried while one of its removed MTD
  devices is still being closed can run freed code. Built-in modules,
  or modules not unloaded while a reader runs, are not affected.
- KI-45 (after one lost answer to the host's own channel 0 request, a
  memory device channel cannot be switched on or off): on the device,
  the MTD device stays as it was, with the old image, or stays away,
  until the hold on the host ends; a new image does not reach the
  device meanwhile. When the lost request was a
  switch-off the device took, nothing brings the MTD device back while
  the hold lasts. When the late answer ends the hold while the host
  still tries the switch, its tries go on; once the tries have
  stopped, committing again the image served before does not bring
  the MTD device back; committing any other image (the one the
  switch-off was for included) makes the host try the switch again, as
  may a reset of the channel, and after a new binding of the memory
  device host driver a whole image written again does. Any of these
  tries can still fail like any switch. When a transport failure ends
  the hold, only binding the host's USB interface again, with the image
  written again after it, helps.
- KI-48 (the host side's, above) has a device side:
  when the IN transfer of a Memory Read ends in an error or is
  cancelled, the function takes the read as not sent, fails it with
  `EIO` and
  ends the channel's wait for its answer; if the host received it
  after all and answers late, that answer can be taken as the next
  read's. The fix follows this drop, with the host's.
- KI-62 (the build, above), KI-67 and KI-75 (above, under New) are
  the gadget function's; no other known issue is specific to the
  device side.

Tested on: the KUnit suites on x86_64 at Linux v7.3-rc6, with the 1.0.0
layout and with Errata 1: the gadget function 75 cases, 1 of them
skipped without the MTD driver built in, and in each layout the cases of
the other layout's rules skipped (3 in the 1.0.0 build, 9 in the Errata
1 build), and the gadget function with the MTD driver 86 cases, with
spinlock debugging, with `CONFIG_MTD_PARTITIONED_MASTER` off and on, no
kernel report; the gadget function built with `W=1 C=1` against Linux
v7.3-rc6 and v6.18.34 (x86_64) and the Raspberry Pi 6.12 kernel (arm64),
its MTD driver against the Raspberry Pi 6.12 kernel, 0 warnings, and the
`gadget` profile against Linux v7.3-rc6; the gadget
function, its MTD driver and the memory device host in one QEMU guest at
v7.3-rc6 with KASAN and lockdep, over `dummy_hcd`, on both register
layouts, no kernel report: the 47 memory device scenarios, with the
1.0.0 layout 40 passed, 4 skipped (superseded by the host's present
switching) and 3 showed KI-45, with Errata 1 41 passed, the same 4 and
1 more skipped (its premise is not reached in that layout) and 1
showed KI-45; the 9 two-channel scenarios and the layout check passed
in each layout; with Errata 1 also 6 scenarios of the channel switch
and reset, 5 passed and 1 not built (a suspend between the reset and
the switch on). Not run on a hardware USB device controller: the
device side has run only on `dummy_hcd`.

## Drop 5 (2026-11-19)

Added:

- The SPI controller driver, `spi-obmf.ko`, on OBMF-ICP and LSTP
  devices: one SPI controller per SPI channel, with the chip select
  carried in each request, so the device asserts and releases it.
  The mode, bits per word and clock are the channel's configuration,
  read at bind; a client that asks for another mode or a slower clock
  is refused at setup (a faster clock is lowered to the channel's by
  the SPI core). A transfer longer than the channel's limit is split
  with the chip select held. Transfers the protocol cannot carry are
  refused with `EINVAL`, with a debug line only, before anything is
  sent (a message that starts or ends with a transfer without data, a
  transfer without data that has `cs_change`, a delay between words, a
  delay on a transfer that releases the chip select or ends the
  message, a transfer without data with a delay right after one that
  releases the chip select, `cs_off`). After a
  failed transfer the chip select is released with a request that
  carries no data; the failed data is never sent again. At an unbind
  the SPI core removes the clients first; a message a removed client
  left queued fails with `ESHUTDOWN` without being sent (the SPI core
  logs "SPI transfer failed: -108" for it), so the unbind ends within
  the SPI core's wait for its queue whatever the device does, as long
  as the host cancels a timed-out transfer in under about 0.5 s
  (`ASSUMPTIONS.md`). A first
  version: see `README.md` for what it supports and refuses.
- `auto_bind_spidev`, a module parameter for development and
  debugging only, off by default: with it, each chip select of a
  channel that has no firmware description of its clients gets a
  spidev device. A board's firmware description (device tree, ACPI)
  is the supported way to bind SPI clients. Built out of tree only;
  `make OBMF_SPI_SPIDEV=n` leaves it out.
- Kconfig entries for the function drivers (`I2C_OBMF`, `OBMF_TTY`,
  `GPIO_OBMF`, `SPI_OBMF`) and a `.kunitconfig` that builds every
  suite, with the LSTP dialect.
- A debug line with the status an LSTP device sent next to the
  OBMF-ICP status it became, on every response that carries an error
  (dynamic debug), so two LSTP statuses that map to one OBMF-ICP
  status can be told apart.
- Unit tests: unbind and system suspend during discovery; a failed
  discovery and a failed resume; a device request answered while the
  core stops; a dialect result past its buffer; discovery warnings
  of a broken device; every waiting request woken at an unplug; I2C
  transfers refused while suspended and zero-length I2C messages
  refused; a GPIO interrupt armed again after a rebind; the sysfs
  names.
- Unit tests no longer bind real devices: the test drivers match
  only devices the tests create, and the function-driver tests use
  their own fake devices. New cases: an unbind while a request is
  kept, the serial device request length bounds, and suspend and
  resume of a failed or unbinding interface. The SPI driver's cases:
  probe refusals, setup, transfers, chip select handling, refused
  messages, the split at the limit, the errno per status, the release
  after an error, an unbind while the device does not answer, unplug
  and suspend.
- Unit tests of the unbind: a function driver unbound while the
  device does not answer, on the core and I2C, each request ending on
  its own timeout; a reply lost during the unbind, which fails no later
  request; an answer whose send times out, the next one still sent;
  an unbind of the whole interface, which stops at its first timeout.
  Of the SPI unbind: while the device does not answer, while other
  channels' sends take their whole timeout (one of them at the longest
  timeout, as a serial port's after timeouts), with a slow device and
  a long queue on the SPI function and on the whole interface, and a
  removed client's messages failing while another client's go on. Of
  the send bound: a function driver's unbind while other channels'
  sends take their whole timeout; a send that takes its whole wait; a
  serial port's wait while other channels' sends time out. Of the USB
  transport, without a device: the order in which a bulk OUT
  submission is refused (stopped, suspended, stalled), the stall mark,
  the errno of a cancelled transfer, a suspend that waits for the send
  in flight, and the stop.

Changed:

- A function driver's unbind while the device does not answer: each
  request of its teardown still ends on its own timeout (a response
  wait, by default 1 s, after at most the hold an earlier timeout
  leaves), and now whatever the other channels send (below). A
  timeout fails no later request, the device's own requests are still
  answered, and the other channels go on. A request waits only for the
  one in flight on its own channel. An unbind of the whole USB
  interface still stops the device at its first timeout ("no response
  during unbind, device stopped").
- USB transport: each message is sent with its own bulk OUT transfer,
  and no lock is held across a transfer. A send waits for its
  transfer at most its own timeout and then cancels it, whatever the
  other channels send, so a channel's request is bounded by its own
  waits. Before, one transfer was in flight at a time, and on a device
  that took no data every send held the others for its whole timeout:
  a request could wait for several other channels' timeouts before its
  own started. Messages of one channel keep their order; messages of
  different channels may now be queued on the endpoint together, as
  OBMF-ICP over USB 1.0, 6 allows.
- USB transport: a bulk OUT stall is cleared from the transport's
  recovery work, as a bulk IN stall is, instead of inside the send
  that met it; the send that met the stall fails with `EPIPE` at once.
  Before the clear, every message queued on the endpoint is cancelled,
  and until the clear succeeds every send fails with `EPIPE`, sending
  nothing; on I2C and SPI that is `EIO`. A failed clear is tried again every
  250 ms; ten failures in a row stop the device ("transport failed").
  Before, the send cleared the halt itself, which could take up to
  5 s, with every other send waiting.
- USB transport: a request can fail with `ENOMEM`: the transfer of
  each send is allocated for it, and a submission the USB core refuses
  for lack of memory is `ENOMEM` too (other refused submissions stay
  `EIO`). A system suspend waits for every send in flight, each within
  its own timeout.

- Discovery runs after probe, in a work item: a device that does not
  answer no longer holds probe, the module load or the parent's
  device lock. `obmf/name` reads empty until discovery has read the
  device's name. An unbind ends a running discovery at its next
  request or in the wait between passes; a system suspend ends it the
  same way, and resume runs it again.
- A failed discovery releases the interface (the driver unbinds from
  it), so a replug or a manual bind tries again; before, the
  interface stayed bound with no function device. The same happens
  when a resume that has to run discovery again fails. The log line
  "discovery failed: <errno>" is then the only record, since the
  interface's counters go with the binding.
- A timeout status from the device (0x02, or 0x40 on I2C, I3C and
  serial channels) gives function drivers `ETIME`; no answer in time
  stays `ETIMEDOUT`. I2C clients, GPIO users and a serial break see
  `ETIMEDOUT` for both, as before. The serial "transmit stalled" line
  names the reason "timeout status" or "no answer" (before: "timed
  out").
- The configuration warnings of one bind are capped: the first ten
  are logged, then one line "<n> more configuration warnings not
  logged". Before, they shared the rate limit of 10 lines per 5 s per
  place in the code with every other device.
- LSTP: an I2C write-read whose write part is at the adapter's write
  limit now fits in one message; a plain write's limit is 2 bytes
  lower (57 instead of 59 bytes at 64-byte packets).
- LSTP: the status "not supported" is reported as the OBMF-ICP
  status "invalid", and a lost arbitration on a channel other than I2C
  as a permanent error; the errnos do not change (`EOPNOTSUPP`,
  `EIO`).
- LSTP: a channel's configuration is no longer kept as read (up to
  32 KiB per channel) beside its translation.
- A control-register update with an empty mask sends nothing.
- The serial driver's SPDX identifier is `GPL-2.0-only`, as in the
  other files (the same licence, written the same way).

Fixed:

- The core and the serial driver did not build on Linux v6.12.0
  itself (later 6.12 stable releases were not affected).
- The driver did not build on Linux 6.18 stable releases whose
  `kzalloc_obj()` takes the allocation flags as a required argument
  (seen on v6.18.34); drop 4 had the same problem. Every call now
  passes the flags. Kernels whose `kzalloc_obj()` makes the flags
  optional, and kernels without it, were not affected.
- On a device that took no data, a request waited for the sends of
  other channels before its own started (see Changed): a function
  driver's unbind could last several timeouts.
- KI-31, found and fixed during this drop's development (no earlier
  drop had the SPI driver): an SPI unbind (an unbind of `spi_obmf`,
  `rmmod spi_obmf`, or an unbind of the USB interface) while a client
  had messages left queued and the device answered slowly or not at
  all could outlast the SPI core's wait for its queue; the unbind then
  freed the driver's buffers while a message was still running, a use
  after free that can crash the host (seen in a unit test with KASAN).
  Now the messages a removed client left fail at once (Added, the SPI
  driver).
- On LSTP, an SPI write answered with success and data failed with
  `EPROTO`, found in this drop's hardware runs (no earlier drop had
  the SPI driver): LSTP 1.0 (4.2.2) gives the answer to a write as the
  header alone, and LSTP firmware has been seen to add one data byte,
  so every write-only transfer failed on it, a half-duplex message
  (a command written, then a read) among them. Now the status decides:
  such a write succeeds with nothing read, and the data is dropped
  with a rate-limited debug line. The rule for this answer: within
  LSTP 1.0 a longer answer is taken and its extra bytes ignored; an
  error status, a wrong channel or an answer longer than the request's
  buffer still fails.
- A control-register update with an empty mask dereferenced a NULL
  pointer on an LSTP device, and on an OBMF-ICP device wrote the
  register back unchanged, which can trigger a write-1 action bit. No
  function driver in the drops makes such an update.
- An answer to a device request could be started after the core had
  stopped; the USB transport refused it, now the core does.
- The length a dialect returns for an encoded or decoded message is
  checked against the buffer it was given; a wrong one warns once and
  the message fails, instead of being used.
- A failure of the USB probe right after its first allocation freed a
  lock that was not set up yet.
- Unit-test fakes stop on a message too short to decode, before they
  read past it.

Known issues:

- Closed: none.
- New: KI-24 (a firmware node whose children match no channel gives no
  warning), KI-25 (on LSTP, vendor, reserved and OEM channel types are
  dropped, not listed "(no driver)") and KI-26 (the sysfs attributes
  have no ABI documentation), found after drop 4 and present in it
  too; KI-27 (a discovery running at system suspend can add function
  devices after their parent is prepared), which comes with discovery
  after probe.
- New: KI-28 (on LSTP, an I2C bus recovery through the channel
  interface holds the channel 0 lock for a whole round trip; nothing
  calls it yet) and KI-29 (native message buffers follow the device's
  transfer sizes, for every channel), present in drop 4 too; KI-30 (a
  KUnit build runs every suite at each load of `obmf.ko`).
- New: KI-32 (a system suspend while the device does not answer, or
  answers slowly with a long SPI queue, can leave SPI transfers
  failing until a rebind), which comes with the SPI driver. KI-31 was
  found and fixed before this drop (Fixed, above).
- New: KI-33 (a bulk OUT stall drops the pending output of every
  serial port whose send it catches), which comes with the
  per-message bulk OUT transfers.
- New: KI-34 (on some LSTP firmware the chip select release after a
  failed SPI transfer is refused) and KI-35 (a serial break on the
  USB4715 board's LSTP UART succeeds without a break), found in this
  drop's hardware runs: KI-34 comes with the SPI driver; KI-35 holds
  for earlier drops too (no earlier run sent a break on that board).
- Not an issue: the build on 6.18 stable releases with the strict
  `kzalloc_obj()` is fixed in this drop (Fixed, above).
- Changed: KI-9 now reads "only the I2C, serial, GPIO and SPI function
  drivers exist".
- Changed: KI-14 (a channel that answers busy during discovery): on
  OBMF-ICP the failed discovery now releases the interface instead of
  leaving it bound.

Tested on Linux 6.12 (arm64) with a development microcontroller board
running OBMF-ICP firmware and then LSTP firmware (I2C, serial, GPIO
with one output looped to one input and two cable pulls on both, and
on LSTP SPI through spidev), on Linux 6.18 (arm64) with a USB4715-based
LSTP board (I2C, serial and GPIO on the hub's own LSTP interface; SPI
reads of the two SPI NOR flash chips of the board's LSTP
microcontroller), with device tree and ACPI descriptions of an I2C
and a serial channel in an arm64 guest at v7.3-rc6, and with the KUnit
suites on x86_64 at v7.3-rc6 (208 cases, 289 with LSTP) and on x86_64
at Linux 6.12 in QEMU, before the LSTP SPI write fix (Fixed, above;
one more LSTP case) (v6.12.0: 277 passed, 12 skipped for interfaces
6.12 lacks; the Raspberry Pi 6.12.112 source: the same 12 skipped,
275 passed, two GPIO cases fail, see `README.md`). The runs on
OBMF-ICP firmware, on the USB4715-based board and in the guest used
this drop before the LSTP SPI write fix, which none of them reaches;
the LSTP firmware runs used this drop. Built against Linux v6.18.34,
a 6.18 stable release with the strict `kzalloc_obj()`, without and
with LSTP.

## Drop 4 (2026-11-13)

Added:

- The GPIO driver, `gpio-obmf.ko`, on OBMF-ICP and LSTP devices: one
  GPIO chip per GPIO channel whose device owns the lines, numbered by
  GPIO_INDEX (an unlisted index is a hole) and named by GPIO_NAME.
  Each line keeps the direction the device gives it; the other
  direction fails with `EINVAL`, setting an input with `EPERM`.
  Reading an output gives the value last set. Get and Set of several
  lines go in one request. A Set the device refuses keeps the earlier
  values and is reported (`events/gpio_set_failed`).
- GPIO interrupts with edge triggers only (rising, falling, both).
  A configuration the device refuses leaves the interrupt off and is
  reported (`events/gpio_irq_config_failed`); an event for a line
  with no interrupt is counted (`events/gpio_irq_unused`). **Tested
  with unit-test fakes only: no device we have raises GPIO
  interrupts.**
- LSTP: the GPIO table, Get, Set and the interrupt configuration and
  events are translated; outputs with LED support are left out of
  the chip.
- The core: a function driver can take its channel's device requests
  (the optional `device_request` operation), count an event of its
  own (`obmf_fdev_count()`) and report a device request it cannot
  decode (`obmf_fdev_bad_request()`). A GPIO Interrupt Notify on a
  channel without a driver is answered success; GPIO commands a
  device must not send are answered invalid.
- `CHANGELOG.md`, this file (added after the drop, with no change to
  the code).

Changed:

- Serial: the wait for an answer doubles only after a timeout on the
  host. A device answer with a timeout status is an answer in time;
  the characters are sent again and the wait stays.

Known issues:

- Closed: KI-22 (a device timeout status on a serial write also
  lengthened the wait).
- New: KI-17 (a GPIO consumer that asks for open drain or open source
  cannot set the line high), KI-19 (LSTP LED pins are not exposed),
  KI-23 (GPIO interrupts take edge triggers only), and the limit "no
  GPIO drive or bias can be set". They come with the GPIO driver.
- Changed: KI-1 now also covers GPIO requests; KI-9 now reads "only
  the I2C, serial and GPIO function drivers exist".

Tested on Linux 6.12 (arm64) with a development microcontroller board
running OBMF-ICP firmware and then LSTP firmware (I2C, serial, and
GPIO with one output looped to one input; two cable pulls on
OBMF-ICP), on Linux 6.18 (arm64) with a USB4715-based LSTP device (I2C
and GPIO), with device tree and ACPI descriptions of an I2C and
a serial channel in an arm64 guest at v7.3-rc6, and with the KUnit
suites on x86_64 at v7.3-rc6 (147 cases, 218 with LSTP).

## Drop 3 (2026-11-12)

Added:

- Reports: what the device does wrong is counted per event in
  `usb/obmf/<interface>/events/` and logged through one rate-limited
  helper (10 lines per 5 s from each place in the code), with errors
  printed by name. Response timeouts, device errors, bad responses,
  malformed messages, unsent answers, bulk endpoint stalls and failed
  halt clears, unhealthy channels at bind, and full device request
  queues are logged; each channel keeps `dreq_max_depth`.
- After a transport failure the core tells each function driver (the
  optional `failed` operation, `obmf_fdev_errno()`); the serial port
  hangs up and an open fails with `EIO` until the interface is bound
  again.
- Function drivers can report events of their own
  (`obmf_fdev_report()`).
- Serial: dropped characters are an event (`events/tx_dropped`);
  each port has `obmf_tty/<tty>/tx_dropped` and `tx_stalls` in
  debugfs.

Changed:

- After a response timeout, the channel's next request waits for the
  late response, which is dropped, or for one default timeout (1 s).
- Serial: each timeout doubles the wait for the answers after it, up
  to 10 s, until the port is opened again.

Known issues:

- Closed: KI-5 (dropped serial characters were not counted readably).
- New: KI-22 (a device timeout status on a serial write also
  lengthens the wait; closed in drop 4).
- Changed: KI-1 is narrower (a late response answers the next request
  only if it comes more than one default timeout late); KI-20 is
  narrower (a full device request queue is now reported).

Tested on Linux 6.12 (arm64) with a microcontroller device on
OBMF-ICP, on Linux 6.18 (arm64) with a USB hub controller with LSTP
management, with device tree and ACPI descriptions of an I2C and a
serial channel in an arm64 guest at v7.3-rc6, and with the KUnit
suites on x86_64 at v7.3-rc6 (127 cases, 178 with LSTP).

## Drop 2 (2026-11-12)

Added:

- Serial channels take firmware nodes, as I2C channels do: a child
  node named `serial` on device tree, or a channel object on ACPI.
- SMBus clients with PEC enabled work.
- The KUnit suites also run the I2C and serial drivers on the fake
  transport.

Changed:

- Serial: characters the device refuses, answers busy or does not
  answer stay queued and are sent again every 10 ms until the device
  takes them, with one "transmit stalled" line after 5 s; they are
  discarded only on a flush, a hangup, an unbind or a close after
  `closing_wait`. Device writes on a closed port are refused, so the
  device keeps them. Carrier Down hangs the tty up unless `CLOCAL` is
  set. A refused break is sent again up to 20 times. Out-of-range
  line settings give a port at 8N1.
- I2C: no bus recovery is registered; a failed transfer returns its
  error and the client decides.
- The core answers a device request that a driver leaves unanswered
  with the default answer, and one that cannot be decoded with the
  invalid status.
- LSTP: shorter I2C and UART configurations are accepted; a GPIO
  channel's configuration is read to an empty slice.

Fixed:

- Serial characters were dropped after 20 refusals in a row or at the
  first busy answer or timeout (found after drop 1).
- An open that raced an unbind; a "dropped" warning after an unplug;
  the channel list at discovery cut "I2C-target" to "I2C-targe";
  unloading `obmf.ko` did not wait for queued device-link work.

Known issues:

- Closed: KI-3 (an I2C timeout status and no response gave the same
  error and both started a bus recovery: no recovery is started now).
- New: KI-20 (serial input can be lost with no kernel message), KI-21
  (an I2C `clock-frequency` that differs from the channel's speed
  fails the probe).
- Removed limit: the I2C adapter quirks and bus recovery path had no
  unit tests.

Tested on Linux 6.12 (arm64) with a microcontroller device on
OBMF-ICP, on Linux 6.18 (arm64) with a USB hub controller with LSTP
management, with device tree and ACPI descriptions of an I2C and a
serial channel in an arm64 guest at v7.3-rc6, and with the KUnit
suites on x86_64 at v7.3-rc6.

## Drop 1 (2026-11-06)

The first drop: the USB core driver (`obmf`) with channel discovery
and one auxiliary device per I2C or serial channel, the I2C adapter
driver (`i2c-obmf`), the tty driver (`obmf_tty`), and the LSTP dialect
(`OBMF_LSTP=y`). I2C channels can be described in device tree, ACPI
or software nodes. Built against Linux 6.12, 6.18 and v7.3-rc6.

Known issues: KI-1, KI-2, KI-3, KI-4, KI-5, KI-6, KI-7, KI-8, KI-9,
KI-11, KI-14, KI-15, and two limits (no unit tests for the I2C adapter
quirks and bus recovery path; no allocation-failure tests).

Tested on Linux 6.12 (arm64) with a microcontroller device on OBMF-ICP
and on LSTP firmware, on Linux 6.18 (arm64) with a USB hub controller
with LSTP management, with device tree and ACPI descriptions in an
arm64 guest at v7.3-rc6, and with the KUnit suites on x86_64 at
v7.3-rc6.
