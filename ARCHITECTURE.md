# Architecture

The driver has four layers. Each OBMF-ICP USB interface gets one
instance of the lower three; the function drivers bind the devices the
instance creates. The MMIO window (`obmf_mmio.ko`) is a function
driver too, left out of the drawing: it binds `obmf.mmio.<id>` and
gives user space `/dev/obmf-mmio<id>` ("MMIO window", below).

```text
  user space   /dev/i2c-N   /dev/ttyOBMFn   /dev/gpiochipN  SPI clients  /dev/mtdN
                   |             |               |              |           |
  function     i2c-obmf.ko  obmf_tty.ko     gpio-obmf.ko   spi-obmf.ko  obmf_memdev_host.ko
  drivers          |             |               |              |           |
              obmf.i2c.<id> obmf.serial.<id> obmf.gpio.<id> obmf.spi.<id> obmf.memdev_host.<id>
                   +-------+-----+---------------+--------------+-----------+
                           |  (auxiliary bus)
  obmf.ko                  |  include/linux/usb/obmf.h
                 function device registry (obmf-bus.c)
                 channel 0 and discovery  (obmf-ctrl.c)
                 message layer            (obmf-core.c)
                 [dialect, optional]      (obmf-dialect.c, obmf-lstp.c)
                 USB transport            (obmf-usb.c)
                           |
  USB              bulk IN, bulk OUT, interrupt IN (optional)
```

The tree also has the other end of a memory device channel: a USB
gadget function for a USB device that runs Linux, and an MTD driver
that shows what the function reads from the host. They use no part of
`obmf.ko`: they share with it only the wire structures and constants
of `include/linux/usb/obmf.h`.

```text
  user space   /dev/mtdM (read only)       configfs: functions/obmf.<name>/memdev.<N>
                   |                                  |
  mtd_obmf.ko  one MTD device per channel             |
                   |                                  |
               usb_f_obmf.memdev.<I>  (auxiliary bus, while the host enables the channel)
                   |                                  |
  usb_f_obmf.ko    +--- channel 0 register image, memory reads, the channel's state
                   |
  USB device       bulk IN, bulk OUT (one interface of a configfs gadget)
```

## The USB transport

`obmf-usb.c` binds the USB interface. Each entry of its match table
points to a protocol: a USB profile and, with the dialect support
built, a dialect (described below). The OBMF-ICP entry matches the
interface class triple of OBMF-ICP over USB 1.0, 5.1, on any vendor.

The profile says how the protocol uses the interface:

- whether the OBMF-ICP functional descriptor gives the transfer
  limits (OBMF-ICP over USB 1.0, 5.2), or whether each message is one
  packet with the limits taken from the bulk endpoints;
- whether a zero-length packet ends an OUT message that fills its
  last packet (OBMF-ICP over USB 1.0, 6.1);
- the largest packet, when there is no functional descriptor;
- a lower bound for every response wait.

For OBMF-ICP the descriptor is required. The probe refuses an
interface without it, with multimessage support set, with a major
version other than 1, or with transfer sizes below 64 bytes. Each
transfer carries one whole message, header included. The host limits
each channel's messages to 4 KiB of payload plus the 4-byte header,
the largest MAX_READ_SIZE example of OBMF-ICP 1.0.0 Table 87: the send
limit is the descriptor's write size or that, whichever is smaller,
and a device that declares a larger transfer size gets one notice
line, "wr/rd transfer sizes <w>/<r>, message limit 4100". Each bulk IN
buffer holds the declared read size plus one header: the device cannot
be told a smaller one. A bulk IN transfer longer than that is a device
sending more than it declared: it is logged ("bulk in overflow: more
than <n> bytes", rate limited), counted in `events/in_overflow`, and
counts toward the errors in a row below.

Two bulk IN transfers are kept queued. Each send has its own bulk OUT
transfer, allocated for it, and several can be in flight at once
(each channel still has at most one request in flight, see "Requests
from the host"): the channels are independent (OBMF-ICP over USB 1.0, 6), and the
endpoint's queue keeps each channel's messages in order. No lock is
held across a transfer. A send submits its transfer, waits for it at
most its own timeout and then cancels it, whatever the other sends
do, so the time a request spends in the transport is bounded by its
own timeout. A short spinlock covers only a send's check of the
transport's state (stopped, quiesced, bulk OUT halted), its count of
sends in flight and its submission; the submission therefore does
not sleep. The stop cancels every bulk OUT transfer and refuses new
ones (`-ENODEV`), the quiesce of a system suspend refuses new ones
(`-EAGAIN`) and waits until none is in flight. A send can fail with
`-ENOMEM` when its transfer cannot be allocated or the USB core
refuses its submission for lack of memory; a refusal because the
host controller stopped or the device is gone is `-ENODEV`; any other
refused submission is `-EIO`. Time a transfer
spends queued on the endpoint behind other channels' transfers counts
against its own timeout. A message is never sent twice: a failed or
timed-out send is an error for the caller.

When a device takes no data, every send ends at its own timeout; none
waits for another send to end before its own timeout starts. (Before
drop 5 one bulk OUT transfer was in flight at a time, under a lock,
and a send waited for the others first.)

On a stalled bulk IN endpoint the transport logs "bulk in stalled",
clears the halt and queues the transfers again (OBMF-ICP over USB 1.0,
8.2); a halt clear that fails logs "bulk in clear halt failed: <errno>".
Other bulk IN errors are retried after 250 ms, with a debug message. Ten
bulk IN errors or stalls in a row stop the device: the core logs
"transport failed: <errno>, device stopped", tells the function drivers
(see "Lifetime"), and every later request fails with `-EIO` until the
interface is bound again. On a stalled bulk OUT endpoint the send that
met the stall fails with `-EPIPE` at once, and the transport logs "bulk
out stalled" and marks the endpoint halted. The recovery work, which
also clears bulk IN halts, then cancels every bulk OUT transfer still
queued (each fails with `-EPIPE`), clears the halt, and lets sends
through again. While the endpoint is marked, every send fails with
`-EPIPE` and sends nothing, so the endpoint is idle during the clear
(OBMF-ICP over USB 1.0, 8.2). A failed clear logs "bulk out clear halt
failed: <errno>", counts as a failed bulk OUT transfer and is tried
again after 250 ms, on its own count: ten failures in a row stop the
device as above. A resume queues the recovery work again while the
endpoint is marked. None of these lines is logged while the device goes
away (`-ENODEV`). The driver resets neither the port nor the USB device,
and sends no `SET_INTERFACE`. A reset of the USB device is the
platform's to make; the interface's `obmf/state` says when one is needed
("Lifetime").

An OBMF-ICP device may also have an Interrupt IN endpoint (OBMF-ICP over
USB 1.0, 5.2 and 6), which carries notifications only: OBMF-ICP 1.0.0,
5.4.1, sends every GPIO Interrupt Notify of such a device there. At
probe the transport takes the interface's first Interrupt IN endpoint
and reads it when the functional descriptor's wMaxRdInterruptSize is not
0 and fits what the endpoint moves in one service interval
(`usb_endpoint_max_periodic_payload()`, so a high-bandwidth or
SuperSpeed endpoint is measured per interval). An endpoint with a size
of 0, a size that does not fit, or a size with no endpoint is a warning,
the endpoint stays unread, and the probe goes on: the bulk pair carries
everything else. A protocol without the functional descriptor, LSTP,
reads no Interrupt IN endpoint. One transfer of wMaxRdInterruptSize
bytes is kept queued on the endpoint beside the two bulk IN ones and
lives with them: submitted at start and resume, submitted again from its
completion, killed at the quiesce and poisoned at the stop. A good
transfer goes to the message layer's notification entry ("Requests from
the device"); a device request that came there follows the same dispatch
and answer rules as on bulk IN, its answer, if one is sent, on bulk OUT.
A stall is logged ("interrupt in stalled"), counted in
`events/in_stalled`, and the recovery work clears the halt as for bulk
IN; other errors are retried after 250 ms. A good transfer ends a run of
errors, and so does a quiet time of more than 10 s, as the endpoint may
have nothing to send for hours. Its errors count on their own, apart
from bulk IN's, and ten in a run, each within 10 s of the one before and
with no good transfer between, stop the device as above. The transfer is
owned as the bulk IN ones are: it is marked idle when it is allocated
and whenever it is not queued, and only the path that clears that mark
(the start, the recovery work, or its own completion, which holds it)
submits it, so no two paths submit it at once. The bulk IN transfers
follow the same rule since drop 8: before, the start submitted each
without looking at its mark, and a bulk IN error right after a resume
could have the recovery work submit one twice, or fail the start with
the halt clear's refusal (a known issue listed in drop 7, present in
every earlier drop). Any other error of a bulk IN submission at the
start still fails it.

When an unbind stops reading the device, the transport kills its bulk
IN transfers, and its interrupt IN transfer, and keeps them from being
submitted again.
The transfers are poisoned, so the
transport's retry work cannot submit one after the stop either: no
device request is read after the unbind has answered those read
before.

## The message layer

`obmf-core.c` holds one record per discovered channel, channel 0
included.

### Requests from the host

A channel has one request in flight at a time. A second caller on the
same channel waits until the first one is done; requests on different
channels run in parallel. The core builds the header (OBMF-ICP 1.0.0,
5.1), sends the message and waits for the response with the same
channel number. Nothing else matches a response to its request,
because the protocol carries no tag (see `KNOWN-ISSUES.md`, "a late
response after a timeout can answer the next request").

The response is checked before the caller sees it:

- a nonzero status becomes an errno, from the generic table of
  OBMF-ICP 1.0.0, 5.2 and the table of the channel type;
- the first payload byte must echo the request's command: the whole
  byte on GPIO and IPMI channels (Tables 19 and 47), bits [6:0] on I2C
  (Table 28), bits [3:0] on SPI (Table 51);
- on channel 0 and memory-mapped channels, a response may start with
  the two-byte transaction head of Table 5 or carry the data alone;
  both are taken, and the length must be the one asked for.
  The head is the specification's form: the
  first response without it in a binding is logged ("channel <n>: MMIO
  read response of <len> bytes without the 2-byte head of OBMF-ICP
  1.0.0 Table 5, accepted as data only", or the same for a write
  response, "... accepted") and counted in `events/mmio_no_head`;
- a response longer than the caller's buffer is cut to it, with a
  rate-limited debug line: OBMF-ICP gives most responses no total
  length, and a device may append fields within its protocol version.
  A response shorter than its fields and a payload above the channel's
  limit are refused (`-EPROTO`). Reserved fields are not read: the Read
  Length of a write-only I2C response (Table 28), the data of an
  Interrupt Notify entry (Table 18), bits [15:12] of GPIO_INDEX
  (Table 77).

A timeout status from the device (0x02, or the channel type's timeout
0x40 on I2C, I3C and serial channels) is `-ETIME`, so a function
driver can tell it from no response in time (`-ETIMEDOUT`). The I2C
and GPIO drivers give their users `-ETIMEDOUT` for both, as does a
serial break. `obmf_request_status()` also
gives the caller the status byte of the response, which the I2C driver
reads to decide on a bus recovery.

The wait is the caller's timeout, or 1000 ms by default, at most
10000 ms, and at least the profile's floor. A request that gets no
response in time fails with `-ETIMEDOUT` and logs `channel <n>: no
response in <ms> ms`. The device still owes that response, and the
protocol gives responses no tag (OBMF-ICP 1.0.0, Table 1 #15 and Table
3), so the channel is held: nothing else is sent on it until the late
response comes, or a transport failure, a stop of the device, an unbind
of the interface or an unplug ends the hold. An unbind of the interface,
a stop of the device or a transport failure ends it on the host only:
the device is not told and may still send the response, to the next
binding ("Channel 0 and discovery"). No timer ends it. A request on a
held channel waits up to its own timeout for the hold to end, then fails
with `-EBUSY`, nothing sent; the channel's `held_refused` counts it, and
the first refusal of each held period logs `channel <n>: reply owed,
request refused` (`events/channel_held`). The late response is counted
in `rx_late` and answers only the request that timed out: a function
driver collects it with `obmf_request_owed()` (the serial driver does,
below), and otherwise it is dropped. A suspend keeps the hold; a request
that meets a suspend while it waits fails with the suspend's errno,
nothing sent. A send that times out sets no hold.

During a software unbind of the interface, the first timeout, of a send
or of a response, or the first refusal on a held channel, stops the
device ("no response during unbind, device stopped"). From then on
requests fail at once and no answer is sent, so that the removal of the
function drivers does not wait a timeout for every request. A request
waiting for an answer when the unbind or the unplug stops the device
fails with `-ESHUTDOWN`; a request made after that fails with `-ENODEV`,
as does one the USB core refuses before the disconnect runs.

That rule is for the whole interface only. While one function
driver is unbound, the device and the other channels stay in use and
the core keeps no state for that unbind: each request of the
driver's teardown goes to the live transport under the rules above,
the channel's hold included. A teardown request that times out holds
the channel, and the teardown's later requests on it wait their own
timeout and fail with `-EBUSY`, nothing sent, until the late response
comes; the device is not stopped for it. Answers to the device's
requests still go out, and the other channels are not affected.

With one transfer per send (above), a request ends within its slot
(the channel's earlier request), its wait for a held channel, its own
wait and the cancel of its transfer, whatever the other channels do.

### Events

What the device does wrong is reported through one helper: it counts the
event in the interface's `events/` directory in debugfs, then logs one
line, at most 10 lines per 5 s from each place in the code, for all
devices together (the kernel's default rate limit). The events are the
transport failure, a stall or a failed halt clear on any endpoint, an
IN transfer longer than declared, a response or an unexpected request
on the Interrupt IN endpoint, a response timeout, a refusal on
a held channel, a failure status, a response that does not fit its
request, an MMIO response without its head, a message the core cannot
take (too short, larger than its transfer, trailing bytes, for an
unknown channel), a device request that cannot be decoded or is above
its channel's limit, an answer that cannot be sent, a channel reset and
a failed one, an unhealthy channel at bind, a full device request queue,
a failed switch of a channel on or off, and device requests kept before
the channel table that a failed bind leaves unanswered. The statuses a
function driver acts on (busy, timeout, I2C NACK) are not logged, nor is
a timeout during unbind, where the core stops and says so. During
discovery, timeouts, bad responses and messages for unknown channels are
taken as leftovers of an earlier binding and stay quiet. Errors are
printed by name (`-EPROTO`), or as numbers on a kernel without
`CONFIG_SYMBOLIC_ERRNAME`.

Function drivers report their own events through the same helper, on
their function device: the serial driver's dropped characters
(`tx_dropped`), the GPIO driver's failed Sets (`gpio_set_failed`) and
the interrupt configurations the device refused
(`gpio_irq_config_failed`), the memory device host's refused requests
(`memdev_refused`) and a channel with no image 300 s after its bind
(`memdev_no_image`), the I2C driver's bus
recovery outcomes (`i2c_recovered`, `i2c_recovery_failed`,
`i2c_recovery_no_result`, `i2c_scl_held`, `i2c_device_recovers`), and
the MMIO window's status at bind and the device's own requests on the
channel (`mmio_disc_not_ready`, `mmio_disc_size_error`,
`mmio_device_write`, `mmio_device_refused`). A kept error of the MMIO
window is counted with no line (`mmio_partial`). An
event can also be counted with no line: a GPIO interrupt event for a
line with no interrupt set up (`gpio_irq_unused`), a memory device
read before the first image (`memdev_not_ready`). A malformed
response a function driver finds is reported as the core's bad
response, and a device request it cannot take as the core's bad device
request.

### Requests from the device

A message without the request/response bit is a device request. It comes
on bulk IN, or, on a device whose Interrupt IN endpoint the transport
reads, on that endpoint (OBMF-ICP over USB 1.0, 6: the interrupt
endpoints "are designated only to pass OBMF-ICP Messages as a
notification"). There a response is dropped, logged (`channel <n>:
response on interrupt in, dropped`) and counted in
`events/int_in_response`: delivered, it could complete a request waiting
on its channel from a pipe that is not ordered against the bulk pair, so
the request it may answer times out instead, unless a valid answer comes
on bulk IN. A device request on that endpoint of a channel that is
neither GPIO nor I3C, or an I3C request other than an event (Table 35,
commands 5 to 7), is logged (`channel <n>: unexpected request on
interrupt in, delivered`) and counted in `events/int_in_unexpected`,
then taken as from bulk IN, by the same dispatch and answer rules (an
answer can still be refused or fail to go out, as on bulk IN). Every
other message there is taken as from bulk IN too; for a GPIO request
other than an Interrupt Notify or an Interrupt Notify Datagram that
means no such line and no count (`KNOWN-ISSUES.md`). The core queues a
device request on its channel and delivers it in process context, on an
unbound workqueue of the instance, one at a time per channel. A
channel's records for device requests (three in reserve for requests
that wait for an answer, at most 16 more) and its message buffers are
allocated when its function driver enables it and freed when the driver
unbinds; channel 0 keeps its own for the life of the instance. A request
on a channel without them keeps only its command byte and gets the
default answer. A device request above its channel's payload limit is
refused, status 0x06 (Request size not supported, Table 4) or 0x41 on a
memory device (Table 60), and reported (`channel <n>: device request of
<len> bytes, limit <max>`, `events/device_request_too_large`). Device
requests are bounded by the channel's MAX_REQUEST_PAYLOAD_SIZE, and the
answers the host sends by its MAX_RESPONSE_PAYLOAD_SIZE, cut to what the
host can send and given to the driver as `max_answer` (Table 65). A
request that waits for an answer and finds no record is dropped, not
delivered, but the core owes it an answer and attempts the default
answer once no request is queued on the channel (after those queued
before it and any that arrive before it is tried); the device gets that
default answer only if the send succeeds. A failed send, or a
disconnect, keeps it from the device; a channel reset discards it, and
the device, which drops its own requests with the reset, waits for it no
longer. When several answers are owed on one channel they share one
command byte. For a GPIO Interrupt Notify the default answer is success,
so a device that receives it takes the interrupt as delivered while the
host dropped it (see `KNOWN-ISSUES.md`, "a GPIO Interrupt Notify that
meets a full device-request queue is answered success and dropped").
Each request that finds no record is reported, `channel <n>: device
request queue full, request refused`, or "... request dropped" for one
that waits for no answer, and the channel's `dreq_max_depth` keeps the
most records it had in use at once.

A function driver takes device requests by passing its operations to
`devm_obmf_publish()`. Its `device_request()` returns 0 when it has
answered (or no answer is due), `-EINPROGRESS` to keep the request
and answer it later with `obmf_respond()` or end it with
`obmf_dreq_drop()`, or an error to have the core send the default
answer. A return of 0 that left a due answer unsent also gets the
default answer, with the one-time warning "channel <n>: request not
answered", and so does a kept request the driver drops: the host sends
one answer for every request it has read that waits for one, as the
device, which keeps one outstanding request per channel, waits for
that answer before it sends the next (OBMF-ICP 1.0.0, Table 1 #15 and
Table 3); the exceptions (a request kept before discovery when the
bind fails or the interface is unbound first, a channel reset, a
failed send, the device stopped or gone) are in `REQUIREMENTS.md`. A
request that
waits for no answer is only counted.

The default answer is the one the core sends when no driver answers:

- serial: a NACK with no characters accepted (OBMF-ICP 1.0.0, 5.5.2,
  Table 23);
- GPIO Interrupt Notify: success (5.4.1, Table 18); an Interrupt
  Notify Datagram waits for no answer;
- a GPIO command the device may not send: invalid (a reserved command,
  6 to 0xff, Table 18; on a channel where the device is the GPIO
  Producer, any command but the two interrupt notifications, Table 16);
- a memory device request on a channel the device produces: invalid,
  with no payload (the Producer answers requests and sends none, 5.12,
  Table 59); a memory device request shorter than its Command, Address
  and Data Size (Table 61): invalid, with no payload;
- every other request, a memory device read on a channel the device
  consumes among them: BUSY.

A device request that cannot be decoded reaches no driver: a serial
write whose Character Count runs past its data (5.5.1, Table 22), or
an empty IPMI request. The core answers it with the invalid status
(5.2, Table 4) and no body past the IPMI echo, so that the device does
not send it again as it would after a NACK, and counts it in
`rx_malformed`. On a channel, the queued requests go first, then the
default answers owed for want of a record, then the invalid answers.

When a driver unbinds, the core first lets the channel's delivery
work finish, which answers the requests still queued by default, and
then gives each request the driver kept the default answer, with
the one-time warning "channel <n>: device request kept at unbind".
When the whole interface unbinds, the core removes the function
devices, stops reading the device, and then lets every channel's
delivery work run to its end while answers still go out, so every
request read so far gets its answer before the transport stops. A
device that does not take the answers stops the core at the first send
timeout, so the unbind stays bounded.

After an answer the core could not send, the device waits for it for
good. On a memory device channel the host switches ("Channel 0 and
discovery"), the core resets that channel alone once the interface
is live (below); on every
other channel the lost answer is reported ("channel <n>: answer not
sent: <errno>", `events/answer_not_sent`) and nothing else is done:
the device may wait until it is reset or replugged.

## Channel 0 and discovery

`obmf-ctrl.c` reads channel 0 with MMIO short reads (OBMF-ICP 1.0.0,
5.3). Each read asks at most 62 data bytes, and at most the read
transfer size less the header and the 2-byte head, so the response
payload stays within the 64 bytes every device must take on channel 0
(5.15) whether or not it sends the head. Where the registers sit depends
on the layout the driver was built for (`REQUIREMENTS.md`, "The register
layout"): the 1.0.0 layout, or that of OBMF-ICP 1.0.0 Errata 1 (3 Dec
2026), which moves channel 0's registers from CONFIG_STATUS on, each
channel header's from CHANNEL_STATUS on, and the 2-byte fields of a GPIO
channel's configuration entry. Nothing on the wire tells the two apart.
One discovery pass reads:

1. the device header (5.15, Table 64): the major version must be 1;
2. the table of channel header offsets, one per channel;
3. each channel header (Table 65) and its configuration data;
4. the device header again, which must be unchanged.

A channel is left out, with a warning naming it, when its header gives
another channel number, overlaps the device header or another channel,
runs past the 32-bit configuration space, has a configuration above
32 KiB or beyond the 256 KiB budget of the pass, or has payload limits
too small for its type. The other channels
still bind. Each channel's payload limits are cut to what the
transport can carry.

Before the first pass, the core waits until one response timeout passes
with no late answer, no message for an unknown channel and no early
device request, for at most the run's 30 seconds (an unbind or a suspend
ends the wait at once); it drops the late answers meanwhile and keeps
the early device requests (below). The wait does not clear what the
device still owes, and the core sends the device nothing to reset it. A
response the device sends later than that is not drained: it can answer
a request of the new binding of the same command and size
(`KNOWN-ISSUES.md`); a reset of the USB device or a replug, which the
device sees, avoids it. A device request that comes before the channel
table is published, in the wait or later in discovery, is kept, one per
channel (a second one on the channel is dropped, unless, on an OBMF-ICP
device, the kept one may need no answer), counted in `rx_early`, and
answered once the table is published, through its channel's work, with
the answer of a channel no driver serves: for serial input the NACK of
no characters taken, which a device that keeps the characters may send
again, and for a GPIO Interrupt Notify success; a GPIO Interrupt Notify
Datagram kept this way, and on an LSTP device any GPIO request (kept in
the dialect's form, so its type alone decides; LSTP 1.0, 4.3.2 gives
IRQ_EVENT no response, and the driver takes it as the device's only GPIO
request), needs no answer and is dropped (`rx_dropped`). A bind that
fails answers none of them, as the channels' types are not known, and
says so once (`<n> device requests not answered: reset the device`,
`events/early_unanswered`); an unbind during discovery says nothing. A
pass that gets a malformed response or sees the device header change is
discarded and run again after the same bounded wait as before the first
pass, which can end without a quiet response timeout (at the run's 30
seconds, or at once on an unbind or a suspend). A pass whose read gets
no response ends at once: channel 0 is then held for the late response
(see "Requests from the host"), and the bind waits one more response
timeout for it. If it comes, discovery runs once more ("discovery: late
response, retrying"); if not, the bind fails with "discovery failed:
-ETIMEDOUT". One run of discovery has at most three passes. A pass that
fails is run again only if it ended within 30 seconds of the start of
that run; one that fails after that budget ends the run. The wait before
the next pass can end up to one response timeout after the budget, so,
under normal scheduling, the last pass starts at most about 31 seconds
after the run began, and a pass under way is not cut short. The run once
more after a late response starts its own three passes and 30 seconds,
so a bind can take longer. Any other error ends discovery at once, with
`discovery failed: <errno>`, or "channel 0 changed during discovery"
when the header kept changing; the interface is then released (see
"Lifetime"). The failure line names the layout: `discovery failed
(layout <layout>): <errno>`, and so does the bind line of a successful
bind, `OBMF-ICP 1.0 device '<name>' (layout <layout>): ...`. A device of
the other layout than the build's binds no channel or fails its
discovery (`REQUIREMENTS.md`).

Discovery does not run in probe: probe starts the transfers and
queues discovery in a work item, so a device that gives no answer
holds neither probe nor the parent device's lock. `obmf/name` reads
empty until discovery has read the device's name. Each discovery logs
at most ten configuration warnings (a wrong channel number, a bad
layout, small limits, a channel left out, a cut configuration, a node
that does not fit, a function device not added); the rest are counted
and summed up in one line, "<n> more configuration warnings not
logged".

### Enabled channels, and the channels the host switches

Discovery keeps a channel only if its CHANNEL_STATUS has CONFIG_VALID
and its CHANNEL_CONTROL has CHANNEL_ENABLE (Table 65; with the Errata 1
layout, its CHANNEL_STATUS has CHANNEL_ENABLED), with one exception: a
channel the host switches is kept when it is found off (with the
Errata 1 layout, only while its RUNTIME_CONFIG_SUPPORTED reads 1).
Any other channel is left out with a warning and gets no function
device. HEALTH_STATUS and CHANNEL_ERROR_INDICATOR do not decide: a
kept channel whose HEALTH_STATUS is 3 (not ready) or 15 (channel
error), or that sets CHANNEL_ERROR_INDICATOR, binds with one warning
per bind, "channel <n>: health <h>, error indicator <i>", after the
discovery pass that is kept (see `ASSUMPTIONS.md`).

The host switches only a channel the device consumes (DEVICE_ROLE 1)
whose type a function driver of the host serves, on a device whose
channel headers are in channel 0 (OBMF-ICP 1.0.0, 4.3 step 2a: "the
OBMF-ICP Host enables the necessary OBMF-ICP Device channels discovered
with the Consumer role"). Today that is the memory device channel. Its
driver switches it on, with one channel 0 write of CHANNEL_ENABLE, when
it is ready to serve (the memory device host: at its first committed
image), and off around a new image; the core switches it off when the
driver unbinds. A failed switch is logged ("channel <n>: not switched
on: <errno>" or "... off: <errno>", `events/switch_failed`), except a
switch-off after the device has gone. Every other channel is on or off
as the device has it: the core never writes its CHANNEL_ENABLE.

With the Errata 1 layout a switch is an apply (Errata 1, Issue 7): the
host reads the channel's CHANNEL_STATUS and CHANNEL_CONTROL and, on a
device that supports configuration locking and is not yet locked,
CONFIG_CONTROL; it writes CHANNEL_ENABLE with APPLY_CONFIGURATION, waits
up to 1 s for the apply to complete, and takes the switch once
CHANNEL_ENABLED reads as written; a switch on that reads
CONFIGURATION_VALID 0 is taken too, with the line "channel <n>: health
<h>, error indicator <i>" (`KNOWN-ISSUES.md`). While another party's
configuration change is pending (an apply option, a lock selection, an
apply, reset or commit in progress) it writes nothing: the switch is
deferred, logged once ("channel <n>: switch deferred, other party's
change") and then at most once a minute ("... still deferred after <s>
s, <c> checks"), and checked again 200 ms later, then twice as late each
time up to 10 s, and at once after a resume (`switch_deferred`). While
the host's own earlier apply or unconfirmed reset is still pending, its
switches are put off the same way with no line (`own_apply_pending`,
`own_reset_pending`). A channel whose RUNTIME_CONFIG_SUPPORTED reads 0,
at bind, at a switch or after a channel reset, is switched by the device
("channel <n>: runtime configuration not available", `device_switched`):
the host writes no switch to it, so a new image is put in place while
the device may be reading it, until a channel reset the device confirms
shows the runtime configuration available again. At unbind, another
party's change pending leaves the channel on ("channel <n>: left on,
other party's change pending"). `KNOWN-ISSUES.md` lists what this means
for a device that another party configures too. Device requests that
arrive before a driver publishes its operations get the default answer.
LSTP channels have no such bits, count as enabled and valid, and are
never switched.

### Channel reset

On a channel the host switches, an answer the host could not send once
the interface is live is followed by a reset of that channel alone with
CHANNEL_RESET (OBMF-ICP 1.0.0, 5.15, Table 65), which drops the request
the device waits for and leaves the other channels running. The
channel's request work stops; the requests read on it and not answered
are dropped, as the device must drop them before it answers the reset
write (below); the reset is written through channel 0, by the channel's
driver when it provides the `channel_reset` operation (the memory device
host does, so that with the 1.0.0 layout the write carries
CHANNEL_ENABLE as the driver holds it and a channel that is on stays
on), else by the core with CHANNEL_ENABLE clear; with the Errata 1
layout the write is CHANNEL_RESET alone, the reset leaves the channel as
the device's own configuration has it, and the driver switches the
channel on again after it with the image it has (not a channel the
device switches), retried as any switch, except after a reset that a
suspend, a transport failure or the device's loss cut short (after a
suspend the resume writes the reset again; after a transport failure or
the device's loss nothing more is written to the channel).
CHANNEL_RESET_DONE is then read every 10 to 40 ms for up to 1 s. Device
requests on the channel from the lost answer until the reset write is
answered are dropped and counted (`reset_dropped`, `reset_discarded`):
the device sent them before it took the reset. This rests on the device
dropping the channel's pending requests, and sending none of them,
before it answers the reset write (`ASSUMPTIONS.md`); the specification
reports the reset's completion apart from that answer. A device that
answers first can have a read it sends in between answered after the
reset, and each later read of the same size then gets the data of the
read before it (`KNOWN-ISSUES.md`). The reset logs "channel <n>: reset:
<m> device requests discarded" (`channel_resets`,
`events/channel_reset`); a reset that fails logs "channel <n>: reset
failed: <errno>" (`events/channel_reset_failed`); both lines are
rate-limited, the counters count every reset, and the channel is
served as it is. The success line comes after the channel's request work
runs again, and neither it nor `obmf/state` reading `live` shows that
the reads are right: with firmware whose order is not known, or known to
answer the reset write first, the memory device's reads from the
channel's lost answer on (the reset's trigger, before either line),
failed reset or not, are trusted again only after the USB device was
reset or replugged, the image committed again and the bytes the device
reads checked. Once the interface is live, or suspended, each lost
answer on the channel makes a reset of it due, however many came
before, one at a time: an answer lost while one is due is covered by
that one, and none runs once the device is stopped or gone; one lost
while the host binds is followed by none (`KNOWN-ISSUES.md`). A reset
due at a suspend runs after the resume; a suspend during a reset ends
it at its next channel 0 request, and the resume runs it again; an
unbind waits for it. A failed reset sets `obmf/state` to `needs_reset`
until the channel's reset succeeds or an answer is sent on it
("Lifetime").

## The OBMF bus: one auxiliary device per channel

`obmf-bus.c` turns channels into devices on the kernel's auxiliary
bus. A channel gets a device when its type and role have a function
driver:

| CHANNEL_TYPE | DEVICE_ROLE | device name |
|---|---|---|
| GPIO (0x02) | producer | `obmf.gpio.<id>` |
| I2C controller (0x04) | producer | `obmf.i2c.<id>` |
| serial (0x03) | producer or symmetric | `obmf.serial.<id>` |
| SPI (0x08) | producer | `obmf.spi.<id>` |
| memory device | consumer (the device reads, the host serves) | `obmf.memdev_host.<id>` |
| MMIO (0x01) | producer | `obmf.mmio.<id>` |

Each kind looks for a firmware node: GPIO channels a node named
`gpio`, I2C channels one named `i2c`, serial channels one named
`serial`, SPI channels one named `spi`, memory device channels one
named `memdev`, MMIO channels one named `mmio`. A memory device
channel the device produces or shares gets no device, nor does an MMIO
channel the device consumes or shares. Every other channel is
discovered and logged at debug level, but gets no device yet. `<id>`
is unique across all OBMF-ICP interfaces in the system; it is not the
channel number.

The steps after a successful discovery:

1. For each channel that will get a device, the core looks for its
   firmware node below the USB interface's node (`REQUIREMENTS.md`
   gives the rules and examples). A node that is disabled, or an ACPI
   object that is not present, means the channel gets no device.
2. The channel table goes live: from here on, received messages reach
   the channels.
3. The core creates the auxiliary devices, children of the USB
   interface, each with its firmware node, if any, and the attributes
   `name` (CHANNEL_NAME) and `channel` (the channel number).
4. The auxiliary bus matches each device to its driver by name. With
   the modules installed, the `auxiliary:` modalias loads the driver.

A function driver gets a `struct obmf_fdev` with the channel's
information (number, type, role, name, payload limits, configuration
data and per-channel quirks) and calls the functions of
`include/linux/usb/obmf.h`, exported in the `OBMF` symbol namespace:

- `devm_obmf_enable()`, first in probe, which allocates the channel's
  message buffers and device request records (they are freed when the
  driver unbinds), and `devm_obmf_publish()`, last in probe, which
  also hands over the device request operations; its undo is the first
  step of the driver's unbind, after which device requests get the
  default answer; teardown requests after it go out over the live
  transport, each ending on its own timeout;
- `obmf_request()`, one request and its response; its kernel-doc lists
  every errno it returns, so that a driver can judge whether the device
  may have taken a request; `obmf_request_owed()`, which collects the
  late response to the request that timed out on a held channel;
  `obmf_request_status()`, `obmf_request()` that
  also returns the status byte of the response;
- `obmf_fdev_switch()`, `obmf_fdev_switched_on()` and
  `obmf_fdev_reset()`, for the driver of a channel the host switches
  ("Channel 0 and discovery");
- `obmf_respond()` and `obmf_dreq_drop()`, for device requests;
- `obmf_fdev_label()`, a name of the form `<device name>_<channel
  name>` for what the driver registers;
- `obmf_fdev_protocol_error()`, to count a malformed response the
  driver found;
- `obmf_fdev_report()`, to count and log one of the function
  driver's own events, rate limited per place in the code, and
  `obmf_fdev_count()`, to count one with no line, from any context;
- `obmf_fdev_bad_request()`, to count and log a device request the
  driver found malformed, with the same counter and line as one the
  core cannot decode;
- `obmf_fdev_errno()`, the errno a request would fail with now (0
  while the device works, `-EAGAIN` while it is suspended, `-EIO`
  after a transport failure, `-ENODEV` once it is gone or stopped).

The operations a driver publishes may include `failed`: the core
calls it once, in process context, after a transport failure stopped
the device. It runs under the lock that delivers device requests, so
it must not unbind its device, publish, or wait for one of its own
device requests. A driver that publishes after the failure is
refused. The driver of a channel the host switches may also publish
`channel_reset`, which writes the channel's CHANNEL_RESET in place of
the core's own write ("Channel reset").

`struct obmf_channel_info` gives the driver,
besides the channel's payload limits, `max_answer`: the longest answer
to a device request the host sends on the channel.

## The function drivers

### I2C (`i2c-obmf.ko`)

Each I2C message is one channel request: Read, Write, or a Write
followed by a Read of the same target as one Write Read (OBMF-ICP
1.0.0, 5.6.1). Every request of a transfer but the last asks for no
STOP. All messages are checked before the first is sent: 7-bit
addresses only, no zero-length messages, and no message flags other
than read, DMA-safe and the PEC flag the SMBus emulation copies from
a client. The largest read
and write follow from the channel's payload limits and are set as
adapter quirks. SMBus is emulated on top of I2C, except Quick.

The bus speed comes from the channel's configuration data (5.15.2,
Table 79). A `clock-frequency` property in the firmware node must
match it, or the probe fails; the driver cannot change the speed. The
I2C core retries a lost arbitration three times, unless the channel's
quirks say that the device retries itself.

When the configuration offers bus recovery
(Table 79, options bit 0, BUS_RECOVERY_SUPPORTED), the adapter gets the
I2C core's bus recovery, a `recover_bus` that writes the channel's
CHANNEL_SPECIFIC_CONTROL (Table 69): CLEAR_STATUS, then
TRIGGER_BUS_RECOVERY, and reads I2C_CONTROLLER_STATUS until
BUS_RECOVERY_SUCCESS or BUS_RECOVERY_FAILED is set, for up to 100 ms.
Without the option the adapter has no bus recovery.

The I2C core never starts a recovery by itself;
the driver does, from its own transfer path, once per failed transfer:
when the device fails a transfer with the I2C timeout (0x40) or Bus
Busy (0x42) status, the driver reads I2C_CONTROLLER_STATUS. SDA held
low (SDA_LOW_TIMEOUT set) with the device's automatic recovery off
(AUTO_BUS_RECOVERY_ENABLE clear) starts the recovery; SCL held low
alone is only reported ("SCL held low, no bus recovery"), as is SDA
held low with the device's automatic recovery on ("SDA held low, the
device recovers the bus"). The outcome is logged and counted: "bus
recovered", "bus recovery failed on the device" (BUS_RECOVERY_FAILED),
"bus recovery failed: <errno>" (a request of the recovery failed), "bus
recovery: no result in <ms> ms"; no failure line while the device is
gone, unbinding or stopped. The transfer returns its own error
whatever the recovery did, and the client decides whether to try
again. The driver reads AUTO_BUS_RECOVERY_ENABLE and never writes it:
every write keeps it as read. The host starts no recovery on LSTP
adapters: no LSTP status maps to 0x40 or 0x42. A recovery another
kernel caller asks the I2C core for (`i2c_recover_bus()`) still runs on
any channel that offers it, LSTP channels included, whatever
AUTO_BUS_RECOVERY_ENABLE says, and a device with automatic recovery on
runs its own: each can cut another controller's transfer on a shared
bus, so the channel's controller must be the only one there
(`KNOWN-ISSUES.md`).

### Serial (`obmf_tty.ko`)

Each serial channel gets `/dev/ttyOBMF<n>`. The tty is registered
below the serial function device and has no firmware node of its own;
a udev rule for the tty can read the node's properties from its
parent. The port is not registered through serdev, so no device
described below the node is bound.

Host writes are queued in a 4 KiB buffer and sent as Write requests
(5.5.1, Table 22) of up to the channel's limit. The wait for each answer
is the default response timeout plus twice the characters' time on the
wire, at ten bits a character; at low line speeds a request carries
fewer characters, so that the wait fits the core's 10 s limit, which
also caps the wire time. Every request waits the same: a timeout with no
answer does not lengthen the wait of the next ones (before drop 6 it
doubled them). A timeout status from the device (0x02, or the line
timeout 0x40) is an answer in time, and its characters are sent again 10
ms later. Characters leave the buffer only when the device accepts them;
after a partial accept the next request starts with the first character
not accepted. Characters the device refuses (a NACK that accepts none),
answers busy (status 0x03, 5.2, Table 4) or answers with a timeout
status (0x02, or the line timeout 0x40, 5.5, Table 21) stay at the head
of the buffer, and the transmit work sends them again 10 ms after each
such answer, with no limit on the tries. Characters the device does not
answer in time stay at the head too, but are not sent again: the driver
waits for the answer the device owes (below). A write that comes in
meanwhile does not cut the delay short. While the device refuses, the
buffer fills, writers block and `tcdrain()` waits. When the same head
has been kept for 5 s, the port logs one rate-limited "transmit stalled:
<reason>, <n> characters waiting" warning (reason "refused", "busy",
"timeout status" or "no answer"), and none more until the device takes
it; a flush ends the stall. The driver cannot tell a device held off by
flow control (CTS) from one that refuses for its own reasons.

Any other error status, or an answer that accepts more than was sent
(a protocol error), drops the characters of that request, reported
as an event, "dropped <n> bytes: <errno>" (no line once the device
is gone), and the next characters go out. A flush discards what is
not yet sent; with a request in flight, the characters it carries
leave once it is answered, and characters written after the flush
stay. A hangup, an unbind, or the last close after `closing_wait`
discards the rest: a close that discards characters counts them as
dropped and logs "<n> characters not sent at close, discarded"; for a
request still in flight the line comes once it is answered or times
out, and counts the characters the device did not take.

Requests carry no tag (6.6). After a write gets no answer in time, its
channel is held ("Requests from the host"), and the driver does not
send the same characters again, which a device that took them would
get twice: it waits for the answer the device owes, in steps of
100 ms, and that answer's count says how many characters the device
took. The owed characters count in `chars_in_buffer`, so a close's
`closing_wait` waits for them. At the end of a close, at a hangup, at
a flush, and when an unbind, an unplug or a transport failure ends the
wait, they are forgotten, never sent again, and counted in
`tx_dropped` with no line; the late answer then takes nothing and is
dropped. A break is refused with `-EBUSY` while an answer is owed.

After a transport failure the port is hung up, as on Carrier Down,
and a later open fails with `-EIO` until the interface is bound
again.

System suspend stops the tries; resume starts them again. A break is
one Generate Break event; a refused break is sent again up to 20
times, 10 ms apart, and then fails with `-EIO`.

Device writes are taken whole or not at all. The answer is a NACK
with no characters accepted when the port is closed and the write
carries characters, or when the tty buffer has no room for its
characters and the marks of its events; the device is expected to
send the write again. A refused write is not acted on at all. While
the port is closed, a write with events only is taken, and its events
are counted. On an open port, Break and overrun events become
`TTY_BREAK` and `TTY_OVERRUN` marks, and Carrier Down hangs the tty up
unless `CLOCAL` is set. `TIOCGICOUNT` counts the characters, the three
events, and in `buf_overrun` the refusals for a full buffer.

The line settings are those of the channel's configuration data
(Table 78). Data bits, stop bits or parity out of range give 8N1, with
the warning "unsupported line ..., using 8N1"; a speed of 0 gives no
tty. RTS/CTS flow control is reported as `CRTSCTS`. The driver reports
the settings in termios and cannot change them yet
(`KNOWN-ISSUES.md`).

### GPIO (`gpio-obmf.ko`)

Each GPIO channel gets one GPIO chip, labelled `<device name>_<channel
name>`, below the GPIO function device. The configuration data
(OBMF-ICP 1.0.0, 5.15.2, Tables 76 and 77) gives GPIO_COUNT and an
entry for each line; the lines are numbered by GPIO_INDEX, and an
index the configuration does not list is a hole, which cannot be
requested. The index is bits [11:0] of GPIO_INDEX, the reserved bits
[15:12] are not read; a count above 4096 or an index listed twice
refuses the channel. A line whose direction,
default output, drive or bias is out of range is left out as a hole,
with one warning that gives the count. GPIO_NAME names the lines; an
empty name, or one with a control character, is left out. The
channel's payload limits give how many lines one Get Values or Set
Values carries (a per-channel quirk); a request for more lines is
split into several messages, and limits too small for one line leave
the channel without a chip.

Each line's direction is the device's (GPIO_DIRECTION); asking for the
other one fails with `-EINVAL` and sends nothing. The driver sets no
drive or bias (`KNOWN-ISSUES.md`).

Get Values (5.4.1, Table 19) reads inputs: the response is matched to
the request by line index, each line once and in any order; a stray,
repeated or out-of-range index is a protocol error (`-EPROTO`). An
output reads the value last set, from its default output on, and
sends nothing. Set Values sends the outputs' new values; the driver
keeps a message's values only when the device took them, so a Set
that fails keeps the values set before for its lines, in the driver: a
device that applied part of the failed message can leave a pin at
another level, which reads do not show (`ASSUMPTIONS.md`). A split Set
stops at the first message that fails, so the lines of the messages
before it keep their new values. A failed Set is reported
("cannot set line <n>: <errno>", or "cannot set lines: <errno>" for
several), except for a Set of an input, which is refused before
anything is sent, and a device that is gone. While the device is
stopped or suspended, reads of any line fail with the request's
errno.

The chip has an immutable interrupt chip with a bus lock; its interrupts
are nested and threaded, because configuring the device sleeps. Only
edge triggers are offered (rising, falling or both): a level type is
refused with `-EINVAL`, since Table 18 does not say when a level that
stays is reported again. An output cannot be requested as an interrupt.
The device is configured only when the bus lock is released: Set
Interrupt Config (Table 17) with the line's trigger while the line is
unmasked, else disable, sent only when it differs from what the device
last took. A trigger the device refuses keeps what the device had, so
the next change tries again; a trigger with no answer in time, or with a
malformed answer, leaves what the device has unknown, so the next change
is sent whatever it is, and the line stays armed, as the device may
report it. A failed disable is taken as sent: the line is masked and not
armed, and freeing an interrupt on a device that does not answer waits
one timeout, not two. A failure is reported ("cannot configure the
interrupt of line <n>: <errno>"). The consumer's request itself
succeeds, because the kernel's hook returns no error.

The driver takes the channel's device requests (an Interrupt Notify or
an Interrupt Notify Datagram, Table 18), each an entry for every line
that saw its edge, data 0. One bad entry (an index past the chip, a
hole, data not 0, an odd length, or no entry) makes the request
malformed: it is reported as a bad device request, a Notify is
answered invalid, and no line is handled. A Notify is answered success
before the handlers run, because a handler may read lines from the
device that waits for that answer; a Datagram gets no answer. Each
listed line that is armed runs its handler once; an event for a line
that is not counts in `gpio_irq_unused`. The events carry no level, so
a consumer of both edges reads the line. This path takes none of the
driver's locks. At unbind the device requests stop before the chip is
removed. The interrupt configuration is not sent again after a device
reset (`ASSUMPTIONS.md`).

### SPI (`spi-obmf.ko`)

One SPI controller per SPI channel (`devm_spi_alloc_host()`), with
the channel's firmware node, so the SPI core creates the clients from
device tree children (`reg` is the chip select) or ACPI
`SpiSerialBus` resources. `bus_num` is dynamic. The probe enables the
channel, reads and checks its configuration (OBMF-ICP Table 84), and
registers the controller, then publishes the channel last; a refused
configuration logs one message and binds nothing.

- Transfers: the SPI core's message loop calls `transfer_one` for each
  transfer, and the driver sends one request: Write/Read (equal sizes,
  full duplex), Write or Read (OBMF-ICP Tables 50 and 51). The driver
  has no `set_cs`: the chip select number and its assert and release
  bits travel in each request. The first transfer of a message asserts,
  the last one and a middle one with `cs_change` release; the last
  transfer's `cs_change` is ignored, so the chip select is free after
  every message that succeeds.
- Checks before anything is sent, `EINVAL`. In `optimize_message`,
  with a debug line only, as user space can send such messages at
  will and the SPI core logs nothing for them: the transfers whose
  chip select move would reach no wire (a first or last transfer
  without data, one without data that has `cs_change`, one without
  data with a delay right after a `cs_change`), `word_delay`, a delay
  on a transfer that releases the chip select (`cs_change`, or the
  last), `cs_off`. At setup: mode bits the channel
  does not have, `SPI_NO_CS` among them, are refused by the SPI core's
  own mode check (`setup: unsupported mode bits`, an error line); the
  driver refuses fewer mode bits than the channel's and a client
  slower than the channel's clock with a debug line, and chip select
  setup and hold times with an error line, and the SPI core logs
  `Failed to setup device: -22` (an error line) for each of these.
- Settings: `mode_bits` are the configured wire bits; 8 bits per
  word; one clock, the higher of the read and write maxima of Table
  84, which is also the minimum (`min_speed_hz` = `max_speed_hz`).
  `num_chipselect` is SPI_NUM_DEVICES (1 to 4).
- Limits: `max_transfer_size` is the smallest of the request limit
  less 5 header bytes, the response limit less 3, 65535, and the
  clock divided by 20 (at most 400 ms on the wire). The SPI core
  splits longer transfers with the chip select held. Every request
  uses the default wait (1000 ms).
- Errors: a device timeout status is `-ETIMEDOUT` for SPI clients, as no
  answer is; the channel statuses and the unknown channel status give
  `-EIO` and the other generic ones their errnos; a response of the
  wrong size is a protocol error, `-EPROTO`. After an error on a request
  that held or may have held the chip select, one Write with no data and
  the release bit is tried (not after `-ENODEV` or `-ESHUTDOWN`); the
  failed data is never sent again.
- Unbind and unplug: devres undoes the channel's publication first, then
  unregisters the controller. The SPI core removes every client first
  and calls the controller's `cleanup` after each; the driver then marks
  that chip select's client gone. The message in flight, if it has
  another transfer, fails there with `-ESHUTDOWN`, after one request to
  release the chip select if it is held; a message the client left
  queued fails at its first transfer and sends nothing, as
  `prepare_message` clears the held mark at the start of every message.
  The next client of that chip select clears the gone mark at its setup.
  Only then does the SPI core wait for its queue (about 5 s): the
  message in flight ends within its own request's bound, and at most one
  release follows it, so the unbind ends inside that wait for any device
  behaviour, as long as the host cancels a timed-out transfer in under
  about 0.5 s (`ASSUMPTIONS.md`), on an unbind of the SPI function
  device and of the whole interface alike. An unplug stops the core
  first, so every request ends with `-ENODEV`, or `-ESHUTDOWN` if it was
  in progress; a release that fails with `-ENODEV` sends nothing and
  logs nothing.
- Sleep: `spi_controller_suspend()` and `spi_controller_resume()`;
  nothing is cached, since the configuration does not change. A
  suspend while the device does not answer is a known issue
  (`KNOWN-ISSUES.md`).
- `auto_bind_spidev` (out of tree only, default off; for development
  and debugging only): with no firmware children, one spidev device
  per chip select, by `driver_override`, removed at unbind.

### MMIO window (`obmf_mmio.ko`)

An MMIO channel the device produces reaches a window of the device's
address space (OBMF-ICP 1.0.0, 5.3, 5.15). `obmf_mmio.ko` binds its
function device, `obmf.mmio.<id>`, and registers a misc character
device, `/dev/obmf-mmio<id>`, whose offset k is the device address
MMIO_WINDOW_BASE_ADDRESS plus k and whose size is MMIO_WINDOW_SIZE,
both read from the channel's configuration at discovery (Table 75)
and shown in `window_base` and `window_size`. A channel the device
consumes or shares has no function device of this kind. The probe
refuses a configuration shorter than Table 75's 12 bytes, a window
size of 0, and a channel whose limits fit no transaction either way.

A read or write that fits one transaction and does not cross 4 GiB is
one transaction with the caller's address and length: a Short Read or
Short Write below 4 GiB, a Long one, with an 8-byte address, from 4 GiB
on. A longer call is split into transactions of at most the direction's
largest one (for a Long transaction, from 4 GiB on, its own limit). When
that is 8 bytes or more, each but the call's last ends at an 8-byte
aligned device address, so that no aligned register of up to 8 bytes is
split; below 8 bytes the pieces run from the call's address (the Long
ones of a call that crosses 4 GiB from 4 GiB) in steps of that size,
which can split an aligned register. None crosses 4 GiB. The largest
transaction each way follows the same rule: a read carries at most the
lesser of MAX_MMIO_READ_SIZE and the channel's response payload limit
less the 2-byte head, and needs its whole request (8 bytes Short, 12
Long, the command included) within the request payload limit; a write
carries at most the lesser of MAX_MMIO_WRITE_SIZE and the request
payload limit less 6 bytes (Short) or 10 (Long). From 8 bytes up each is
rounded down to a multiple of 8. A direction with no transaction (a size
of 0, or limits too small) loses its bit in the node's mode, 0600
otherwise, and a call in it fails with `-EPERM`. A window that reaches
past 4 GiB serves a direction only when its Long transactions fit too.

The window sends one call at a time: a mutex of the window is held
across each call's transactions, so calls of all its open files take
turns, and a call that waits for it can be interrupted. Each transaction
is one request of the message layer, with its default wait, its hold
after a timeout and its errors ("Requests from the host"); `-ESHUTDOWN`
from a device that went becomes `-ENODEV`. A call returns the bytes of
the transactions answered with Success whose data it could copy. When a
transaction after the first fails with an error other than `-EFAULT` (a
buffer the driver cannot copy) or `-ENODEV` (a device that went), the
call returns the bytes done and keeps the error in that open file: the
next call of 1 byte or more on it that reaches the driver returns the
error once and sends nothing (after an unbind, `-ENODEV` instead,
below), and a close returns it if no such call came; a call of 0 bytes,
one the VFS refuses first and one interrupted while it waits for the
mutex leave it kept. `events/mmio_partial` counts each kept error. With
`-EFAULT` or `-ENODEV`, or a stop for a signal between transactions,
the call returns the bytes done and keeps nothing. A read whose copy to
the caller's buffer fails in the driver has done its transaction, and
that transaction's bytes are lost; a buffer outside the caller's address
space is refused by the VFS before any transaction.

The window's state is counted by reference, not tied to the function
device: an open file keeps it after an unbind or an unplug. A read or
write of 1 byte or more that then reaches the driver's check gets
`-ENODEV` and drops an error the file kept; a call of 0 bytes still
returns 0, a seek still works, and a close returns the kept error unless
such a call came first. A call in progress ends before its next
transaction. A call holds the window's mutex while it copies to or from
the caller's buffer, and the unbind takes the mutex once the node is
gone, so a page fault on that buffer that waits (memory a userfaultfd
serves, for example) holds the unbind until the fault ends.

A request the device sends on the channel (5.3: "the OBMF-ICP Producer
may also initiate a request") has no use defined: a write with data is
logged and counted (`events/mmio_device_write`) and then the host tries
to answer it Success, with the head of Table 5 only when the channel's
answer limit holds its 2 bytes, its data not delivered (the line stays
when the answer fails; an "answer not sent" line may follow,
rate-limited and not when the device went, and can belong to another
answer on the channel: `KNOWN-ISSUES.md`); anything else is logged and
counted (`events/mmio_device_refused`) and then the host tries to answer
it Invalid (0x01), with the same head rule. At bind, a MMIO_WINDOW_READY
of 0 or a MMIO_WINDOW_SIZE_ERROR in the status read at discovery is
logged and counted (`events/mmio_disc_not_ready`,
`events/mmio_disc_size_error`); the window binds whatever the status.
`ASSUMPTIONS.md` gives the readings the window takes where the
specification leaves a point open.

### Memory device host (`obmf_memdev_host.ko`)

A memory device channel the device consumes (DEVICE_ROLE 1, OBMF-ICP
1.0.0, 5.12, Table 59) is a memory the device reads from the host with
Memory Read requests (Table 61). The driver gives each such channel a
RAM-backed MTD device, a child of its auxiliary device, named after
the channel (CHANNEL_NAME; a channel without a name takes its
device's name). Its size, erase size and largest read come from the
channel's configuration; a configuration the host cannot serve fails
the probe. Reads are answered up to the
channel's answer limit (`max_answer`).

User space writes the image to the MTD device. Writes go to a staged
copy, which the MTD device reads back; the device is served the image
committed last: the staged copy as it was when a writer closed the
MTD device after writing every byte of it since the last commit. An
erase does not count as written; two writers at once commit what they
wrote together; a write past the end fails with `-ENOSPC`. The
committed image is kept apart from the stage until it is in place, so
a write of the next image never reaches the device as part of the
current one: this takes one more buffer of the image's size.

A channel the host switches stays off until the first commit, so the
device sees it only with a whole image, unless an earlier binding left
it on: it is switched off at bind, tried once, and if that switch-off is
put off (another party's change or the host's own reset or apply
pending, Errata 1 layout) or fails, the device's reads are answered BUSY
until an image is in place. A new image switches the channel off,
answers every read of the old image, puts the new image in place and
switches the channel on again; the same bytes again change nothing. A
switch the device refuses or does not answer is tried 5 times, 200 ms
apart, then reported, and the next commit tries again. A channel with no
image 300 s after its bind is reported once ("no image committed 300 s
after bind"). The image is lost when the driver unbinds: user space
writes it again after the next bind. With the Errata 1 layout a channel
whose RUNTIME_CONFIG_SUPPORTED reads 0 is switched by the device: it may
read before the first commit, answered BUSY, and a new image goes in
place while it may read, so a read of several requests can get parts of
two images (`KNOWN-ISSUES.md`).

A Memory Read while the channel has no image gets BUSY; a request the
driver cannot serve is refused with the status of Table 60 and reported
("request refused: status <s>, address <a>", `events/memdev_refused`).
After an answer the host could not send once the interface is live, the
driver writes the channel's reset itself, under the lock that orders its
switches ("Channel reset"). With the 1.0.0 layout the write carries
CHANNEL_ENABLE while the host keeps the channel on (on, with its image,
and no new image waiting to replace it), so such a channel stays on and
the device keeps reading the same image; otherwise the write switches
the channel off. With the Errata 1 layout the write is CHANNEL_RESET
alone and the driver takes the channel as off. A channel taken off that
way is switched on again with the image last committed when the host has
one to serve and still switches the channel, unless the reset failed in
the 1.0.0 layout, or a suspend, a transport failure or the device's loss
cut the reset short.

## The device side: the gadget function (`usb_f_obmf.ko`)

The function is a configfs gadget function, `obmf`. Its configfs
directory holds the device's attributes (`obmf_device_name`,
`vendor_id`, `device_id`) and one directory per channel, `memdev.<N>`,
each a memory device channel that the host produces and the device
consumes (OBMF-ICP 1.0.0, 5.12, Table 59), with `channel_name`,
`device_size`, `erase_size` and `max_read_size`
(`Documentation/ABI/testing/configfs-usb-gadget-obmf`). The attributes
are read when the function binds, and a write or a new channel
directory while the function is in a configuration fails with `EBUSY`.
A gadget takes one instance of the function, which may be linked into
several configurations and keeps one set of channels: OBMF-ICP over
USB 1.0, 5.4 asks for exactly one interface dedicated to OBMF-ICP.

**Bind.** The bind refuses a function without channels, two channels
of one `channel_name` and a second `obmf` function, with the reason in
the log. It builds the channel 0 register image (Table 64): the device
header, one channel header per channel (Table 65) and each channel's
configuration data (Table 87), with CAPABILITIES 0 and MEM_DEV_STATUS
write protected, since the memory is the host's. It sizes both
transfer sizes of the functional descriptor as the largest message of
any channel, header included, and at least 70 bytes, the answer to a
64-byte channel 0 read with its header and its 2-byte MMIO head. It
allocates four IN and two OUT requests.

**Interface reset.** Each time the host selects the interface
(SET_INTERFACE, or the configuration being set) the function discards
the host's run-time state, as OBMF-ICP 1.0.0, 5.15 asks of an
interface reset: every channel's CHANNEL_ENABLE and status, any
configuration the host wrote, RUNTIME_CONFIG_APPLIED, and a channel's
wait for an owed answer; the channels go offline, and a read in
flight ends with `ENODEV`, until the host enables them again.

**Channel 0.** The function answers the host's Short Reads and Short
Writes of channel 0 from the register image. Every answer starts with
the MMIO head of Table 5, the request's transaction and a reserved
byte, a Short Write's answer and a refusal included. A Short Read is
answered up to the transfer size less 6 bytes (the header and the
head); a longer one gets status 0x06 (Table 4). A read covering a
channel's CHANNEL_STATUS clears its CHANNEL_RESET_DONE after reporting
it. A Short Write acts only through each channel's CHANNEL_CONTROL;
what it writes to a channel's CHANNEL_NAME or configuration data is
buffered until an apply (below), and a read still shows the
configuration in force; a write to a read-only register succeeds and
changes nothing.

**The channel online.** A channel is online while the host has its
CHANNEL_ENABLE set (Table 65); in the Errata 1 layout,
from an apply that sets CHANNEL_ENABLE to an apply without it, a
channel reset or an interface reset ("The register layout"). The
function then adds, in process
context, an auxiliary device `usb_f_obmf.memdev.<I>` under the
gadget's device, with the read-only attributes `name` and `channel`
(`Documentation/ABI/testing/sysfs-bus-auxiliary-devices-usb_f_obmf`),
and logs `obmf: channel <n> "<name>": memory device online, <size>
bytes`; when the host clears CHANNEL_ENABLE, the interface is reset
or disabled, or the link goes, it deletes the device and logs `...
memory device offline`. `<I>` is a number of its own: each enable gets
a new device, also when the host disables and enables the channel
again before the old one was deleted, so a reader of the old device
never reads from the new one. A device that cannot be added is logged
(`obmf: channel <n> "<name>": memory device not added: <errno>`) and
counted (`add_errors`).

**Reads.** The MTD driver reads through `f_obmf_memdev_read()`, which
sends Memory Reads (Table 61) of at most `max_read_size`, one at a
time on the channel, and waits up to 1 s for each answer. A read while
the host has no image is answered busy and fails with `EBUSY`; a read
the host refuses for its size (status 0x41, Table 60) is sent again at
half the size, down to 64 bytes, and the smaller size holds until the
host next enables the channel; once the channel goes offline, reads
of its device fail with `ENODEV` for good. A host's answer longer than
the read is cut to it (`obmf: <n>-byte answer, <m> used`, debug).

**One request per channel.** OBMF-ICP keeps one outstanding request per
channel, and answers carry no tag (Table 1 #15). A read the host did not
answer in time leaves the channel waiting for that answer: nothing else
is sent on it, and a read meanwhile waits up to 1 s, then fails with
`EBUSY`, nothing sent (`obmf: read at <addr>: held, an answer is owed`,
`held_reads`). The late answer ends the wait and is dropped (`rx_late`);
a channel reset, the read turning out not to have reached the host, an
interface reset or disable, and the link going also end the wait. The
host clearing CHANNEL_ENABLE does not: the answer it owes may still
come.

**Channel reset.** A CHANNEL_CONTROL write with CHANNEL_RESET (Table
65) drops the channel's request and any answer not taken yet, ends
the wait above, drops what the host wrote and did not apply (and a
refused apply's configuration error with it), and sets
CHANNEL_RESET_DONE, all within the write that asks for it. The
configuration in force is reloaded from its persistent values, the
configfs attributes, which no host write changes. A Memory Read the
reset dropped is sent again at once, up to 5 times for each Memory
Read of a read (`reset_reads`; with debug, `obmf: read at <addr>:
reset, sent again`); the reader gets `EIO` (`obmf: read at <addr>:
reset, failed`) only when every try of one Memory Read was dropped,
and `ENODEV` when the channel went offline meanwhile, so a read never
mixes the reads of two enables. A reset that leaves CHANNEL_ENABLE set
keeps the auxiliary device and the MTD device: a reset is not a new
image. CHANNEL_ERROR_INDICATOR stays until the host's
CLEAR_CHANNEL_ERROR. That is the 1.0.0 layout: in the
Errata 1 layout a channel reset leaves the channel disabled until the
host's next apply with CHANNEL_ENABLE, also when the same write
carries an apply, so the channel goes offline, the read in flight and
a reader waiting fail with `ENODEV` and are not sent again, and the
memory device ends; the next enable adds a new one.

**Run-time configuration.** OBMF-ICP 1.0.0, 5.15 lets a host write a
channel's configuration and apply it with APPLY_CONFIGURATION. The
function keeps its own: an apply whose bytes equal the configuration
in force is taken (`applies`); any other is refused, the
configuration in force is kept, the channel reports
CONFIGURATION_VALID 0, HEALTH_STATUS 3 and CHANNEL_ERROR_INDICATOR,
RUNTIME_CONFIG_APPLIED (Table 64) is cleared, and the function logs
`obmf: channel <n>: configuration change refused` (`apply_rejected`).
A channel reset or an interface reset ends the refused state.
With the Errata 1 layout, a refused apply leaves
RUNTIME_CONFIG_APPLIED as it was, as the Errata asks.
The refusal is the same in both layouts. With the
Errata 1 layout the channels report RUNTIME_CONFIG_SUPPORTED 1, and a
taken apply also enables or disables the channel as CHANNEL_ENABLE is
written with it; CHANNEL_ENABLE written alone changes nothing and
reads back until the next apply or reset, and RUNTIME_CONFIG_DISABLE
and MANUF_CONFIG_LOCK_REQUEST have no effect and read 0: the function
has no configuration lock. With the Errata 1 layout the function
reports a channel's enable state in CHANNEL_STATUS CHANNEL_ENABLED
only: HEALTH_STATUS stays 1 on a disabled channel whose configuration
is valid, not 2 "Channel Disabled", and 3 after a refused apply,
enabled or not. A host reads CHANNEL_ENABLED for the enable state.

**Requests from the host.** A memory device channel the device
consumes carries the device's requests only (Table 59): a request the
host sends on it is answered invalid and logged (`obmf: channel <n>:
host request refused`, `rx_refused`). A request for a channel the
function does not have is answered with status 0x05 (Table 4) and
logged (`obmf: channel <n>: no such channel`, `rx_no_channel`). An
answer on a channel the function sends no request on is dropped
(`obmf: channel <n>: answer dropped, no request`, `rx_malformed`); an
answer on a memory device channel with no read waiting is late, and
is counted (`rx_late`) and dropped.

**Transfers.** Two OUT requests receive the host's messages and four
IN requests carry the answers and the reads. An OUT request the USB
device controller refuses to queue is kept and queued again at the
next completion or send (`rx_requeue`, `rx_requeue_fail`), and, when
nothing else comes, by a retry from 10 ms, doubling up to once a
minute while the interface stays selected; if the controller still
refuses after 1 s, one warning per binding says so (`obmf: OUT
requests refused by the UDC, retrying`). An OUT completion of the
current interface setting given back cancelled, shut down or aborted
(`-ECONNRESET`, `-ESHUTDOWN`, `-ECONNABORTED`) is not queued again: the
request waits, apart from the others, for the host's next selection of
the interface. Such a completion, and an IN one given back so, queue
none of the refused OUT requests either: those are left to the retry
(only those: an IN one still answers the held messages, queueing their
OUT requests again, and sends what waits). Other OUT requests can
still be queued while a controller empties the endpoint: one of an
earlier setting, which is queued again once, a held one once an IN
request is free for its answer, and a refused one from the retry, a
send or another completion, maybe more than once until the controller
takes it. The bound is per OUT request the controller takes, in the
same drain and under the same interface setting: when it comes back
with one of these statuses, or after the interface is deselected, its
completion queues nothing and nothing queues it again in that drain,
so the drain ends. Other error statuses still queue the request again
(`KNOWN-ISSUES.md` has those and the cost on a link that stays up). A
host request that finds no IN request free waits for one (`obmf: no IN
request free, host requests wait`, `rx_parked`).

**The register layout.** The function builds its register image in the
layout of OBMF-ICP 1.0.0, or in that of its Errata 1 (3 Dec 2026),
chosen when it is built: `CONFIG_USB_F_OBMF_LAYOUT_1_0_0`, `y` by
default (out of tree, `OBMF_LAYOUT_1_0_0`, the host's switch). It names
the layout when it binds (`obmf: OBMF-ICP register layout 1.0.0` or
`... errata1`). With Errata 1, the channel 0 registers from
CONFIG_STATUS on and each channel header's from CHANNEL_STATUS on sit at
their new offsets, a channel's payload limits give the payload
(`max_read_size`) rather than the message, and the functional
descriptor's transfer sizes stay message sizes. The host must be built
for the same layout: a host of the other layout is expected to see no
usable channel, so the function's channel never comes online and neither
the auxiliary device nor the MTD device appears.

### Its MTD driver (`mtd_obmf.ko`)

The driver binds the function's auxiliary devices
`usb_f_obmf.memdev.<I>` and registers one MTD device each, of type
`rom` with no erase (`MTD_NO_ERASE`), a write size of 1, the channel's
`device_size` and `erase_size`, named after the channel (with no
channel name, the MTD core names it after the auxiliary device). The
MTD device is a child of the auxiliary device; with `CONFIG_NVMEM` the
MTD core also shows it as `/sys/bus/nvmem/devices/mtd<M>/nvmem`.
Opening it for writing fails with `EACCES`, as the MTD core does for
a device without write. The driver refuses at probe a memory declared
writeable (`writeable memory not supported`, `EOPNOTSUPP`): it would
need Memory Write, which this driver does not send.

A read of the MTD device is cut into pieces of at most
`max_read_size`, each read through the function under the device's
lock, so one read is on the wire per device and a removal waits for
one piece at most. The read returns the function's errno; a read
stopped by a fatal signal while it waits for the lock returns `EINTR`.
When the auxiliary device goes, the driver unregisters the MTD device;
a reader that holds it open keeps the driver's state until its last
close, and its reads fail with `ENODEV` from then on. With
`CONFIG_MTD_PARTITIONED_MASTER`, such a held MTD device stays listed,
under the same name, until it is closed, and the next enable adds a
new one of the same name: find the MTD device under its auxiliary
device, by the auxiliary device's `name`, not by its own name or
number.

## Dialects: devices with another wire protocol

A dialect lets the core serve a device whose interface speaks another
wire protocol, as long as that protocol uses the OBMF-ICP message
header layout: channel, status with the request/response bit, and
size. The core routes every message by its channel and that bit
before a dialect sees it, and works on the OBMF-ICP form only. The
function drivers and user space never see the dialect.

The seam is `struct obmf_dialect` in `obmf-dialect.h`. Every member is
optional, and a member left unset means the native OBMF-ICP step:

| member | replaces | when unset |
|---|---|---|
| `encode` | the outgoing message, request or answer: rewritten into the wire form; may drop an answer the wire protocol has no form for | the message goes out as it is |
| `decode` | the incoming message: rebuilt in OBMF-ICP form, response or device request | the message is routed as received |
| `discover` | one discovery pass, filling the same channel records | the native pass over channel 0 |
| `status_to_errno` | the errno of a wire status with no OBMF-ICP code | the OBMF-ICP status tables |
| `ch_reg` | reads and writes of a channel header byte (status, control, channel-specific status and control) | MMIO reads and writes of channel 0 |
| `ch0_whole_msgs` (flag) | channel 0 is read in whole wire messages | 64-byte chunks |
| `keep_ch_limits` (flag) | the channel limits are the device's, in OBMF-ICP form, and are not cut to the transport's | cut to the transport |

The core gives `encode` and `decode` a buffer and its size and checks
the length each returns against that size. A length past the buffer
is the dialect's bug: it warns once and the message is not used (a
request fails with `-EINVAL`, a response is a protocol error, a device
request is malformed, an answer is not sent).

`obmf_dialect_attach()` checks the table when the interface is probed.
The probe fails with `-EINVAL` and a warning for a table that sets
only one of `encode` and `decode`, that sets nothing, or that sets
`keep_ch_limits` without `encode`.

A dialect also brings its USB profile in its match entry (above), and
can set per-channel quirks in the channel information for the function
drivers. One quirk exists today: the device retries a lost I2C
arbitration itself, so the I2C driver adds no retries.

With `CONFIG_OBMF_DIALECTS` off (no `OBMF_DIALECTS=y` and no
`OBMF_LSTP=y` out of tree), the dialect code is compiled out: the
fields and calls that serve it are gone, and `obmf.ko` is the native
driver only.

### LSTP

With `CONFIG_OBMF_LSTP` (`OBMF_LSTP=y`), `obmf-lstp.c` adds a dialect
for LSTP 1.0 devices and match entries for them (`REQUIREMENTS.md`).
Its USB profile has no functional descriptor and no zero-length
packet: each message is one bulk packet of at most 512 bytes, and
every response wait is at least 1000 ms. What it translates:

- discovery: the device header and each channel's configuration are
  read with READ_CONFIG (LSTP 1.0, 4.1.1 and 4.1.2), in slices that
  each fit one packet, and the device header is read again at the end
  of the pass, as in the native pass. A configuration ends at a short
  slice, a GPIO table at an empty one (4.3.1.4). An error status after
  the first slice ends the configuration and keeps the channel; one on
  the first slice, or busy on any slice, leaves the channel out. Short
  slices are bounded per channel and per pass;
- I2C controller channels: Read, Write, Write Read and the no-STOP
  bit, both ways, and the LSTP statuses NACK and arbitration lost to
  their OBMF-ICP I2C codes (LSTP 1.0, 4.4.2). A configuration shorter
  than 4.4.1's is taken if it has the speed byte; the fields it lacks
  read as 0;
- UART channels as OBMF-ICP serial channels: host writes and their
  acknowledgement, device writes and the host's answers (LSTP 1.0,
  4.5.2), with the first seven configuration bytes as the line
  settings (Table 78); a shorter configuration leaves the channel out.
  A refusal goes to the device as `LSTP_NACK`, and an answer with an
  error status as `LSTP_NOT_SUPP`;
- GPIO channels: the GPIO table (LSTP 1.0, 4.3.1) as the OBMF-ICP
  configuration (Tables 76 and 77), a line's index its position across
  the table's blocks; an output with LED support is an LED, not a GPIO
  line, and is left out as a hole, and a channel of LEDs only gets no
  chip (`KNOWN-ISSUES.md`); Z, which OBMF-ICP lacks, becomes the
  released level of an open-drain or open-source line. Get Values
  becomes GET_VALUE and Set Values SET_VALUE (4.3.2); as the GET_VALUE
  response carries the states only, the indices of the request are
  kept to rebuild the OBMF-ICP response. Set Interrupt Config becomes
  SET_IRQ_CONFIG, one line a request, and a device's IRQ_EVENT becomes
  an Interrupt Notify Datagram of its lines, without the state the
  event carries (`ASSUMPTIONS.md`). Get Interrupt Config is refused as
  not supported, and the reserved commands as invalid, with nothing
  sent;
- out of tree, unless the build sets `OBMF_LSTP_VENDOR_MMIO=n`: the
  vendor MMIO channel (LSTP 1.0, 4.7) as an MMIO channel the device
  produces, served by the MMIO window. LSTP gives it no window and no
  transfer limit, so its configuration is built as Table 75 at base 0
  with a size of 0xffffffff bytes, the most the 4-byte size field
  holds, and the largest transfer sizes, so that the channel's limits
  size each transaction; the byte at offset 0xffffffff is out of reach
  (`KNOWN-ISSUES.md`). The device's own configuration follows
  that as read. Short Reads and Short Writes are translated both ways;
  the window's head is rebuilt for the answer, whose length alone is
  checked. A kernel tree build leaves the channel unserved;
- the channel header bytes, which LSTP lacks: every channel reads as
  healthy, enabled and with a valid configuration. Every LSTP I2C
  channel offers bus recovery (Table 79, BUS_RECOVERY_SUPPORTED), so
  its adapter has the I2C core's bus recovery; a recovery request
  (TRIGGER_BUS_RECOVERY) is sent as the LSTP bus recovery command
  (BUS_RECOVERY, LSTP 1.0, 4.4.2), and its result reads back as
  BUS_RECOVERY_SUCCESS or BUS_RECOVERY_FAILED (Table 69). The driver
  starts none on LSTP (no LSTP status maps to 0x40 or 0x42): only a
  kernel driver that calls `i2c_recover_bus()` on the adapter sends
  one.

The channel limits are each direction's packet size (bulk OUT for
requests, bulk IN for responses) less the header, plus what the OBMF-ICP
form of the type adds. SPI channels get their configuration (LSTP 1.0,
4.2.1) translated to OBMF-ICP Table 84, with at most two chip selects (a
larger number is cut to two with one warning) and a configuration
without the device count and the clock (its first 5 bytes) ignored with
a warning, and their requests translated both ways; a posted write is
not used. A WRITE answered with status 0 and data (LSTP 1.0, 4.2.2 gives
the header alone; LSTP firmware has been seen to add a byte) becomes the
OBMF-ICP write response with a Read Data Size of 0: the status decides,
and the data is dropped with a rate-limited debug line
(`ASSUMPTIONS.md`). IPMI channels get a record but no translation and no
device yet. Channels of other LSTP types are left out with a warning:
OEM and reserved channels, and vendor channels but one: out of tree,
with `OBMF_LSTP_VENDOR_MMIO` (on unless the build sets it to n; a kernel
tree has no such switch), the vendor MMIO channel (type 0x6, LSTP 1.0,
4.7) is mapped to an MMIO channel the device produces and served by the
MMIO window ("MMIO window"). LSTP devices give no PCI-SIG vendor ID, so
the core records 0 for it.

An LSTP device that answers BUSY to its device header is asked again
in the next pass. If it is still busy on the last pass, discovery
fails with "device busy" and `-EBUSY`, and the interface is released.

The LSTP statuses are rewritten to their OBMF-ICP codes; "not
supported" (0x06) becomes "invalid", and a lost arbitration (0x05) on
a channel other than I2C a permanent error. A response that carries
an error logs, at debug level, the LSTP status next to the OBMF-ICP
status it became. An I2C write-read is one byte shorter on the wire
than its OBMF-ICP form, a plain write three, and the I2C channel's
request limit counts one, so a write-read at the adapter's write
limit fits. Only the length of a channel's raw configuration is kept;
the function drivers use its translation.

## Lifetime

**Bind.** The probe checks the interface, starts the bulk transfers
and queues discovery. Discovery then runs in a work item: it reads the
channels, looks up the firmware nodes, and creates the function
devices. A probe that fails leaves nothing behind. A discovery that
finds no channel with a function driver is valid: the counters and
the debug log still describe the device.

**Failed discovery.** When discovery fails, the core asks the USB
transport to release the interface: a work item of the transport's own
takes the USB device's lock and unbinds the driver from the interface,
if the same binding still holds it. A replug, or a reset of the USB
device and then a manual bind if the interface has no driver (a reset
that wins the USB device's lock before the release can bind it again,
and a bind then fails with -EBUSY), runs discovery again; a manual bind
alone runs it too, but the device does not see it (`KNOWN-ISSUES.md`),
and a reset alone does not bind the released interface. The release
removes the interface's counters with the binding, so the log line is
the record. A software unbind or an unplug that comes first cancels the
discovery and the release is not needed.

**Software unbind** (writing to the USB driver's `unbind` file, or
unloading `obmf.ko`). A discovery still running is ended at its next
request or in the wait between passes, and the unbind waits for it.
The device is still there, so the function devices are removed first,
while requests still work: their drivers answer the device requests
they kept, and a channel the host switched on is switched off (with
the Errata 1 layout, not while another party's change is pending). Then
the core stops reading the device and answers every device request it
has read and not yet answered, and only then stops the transfers. The
first request or answer that times out, in its send or in its
response, and the first request refused on a held channel, stop the
device: later requests fail at once and no more answers are sent, so a
device that stops answering, or whose bulk OUT stops completing, costs
the unbind one timeout. A channel reset in progress is waited for.
The driver sends the device nothing to reset it, at unbind or at the
next bind, so what the device still owes reaches the next binding
("Channel 0 and discovery").

**Function driver unbind** (writing to a function driver's `unbind`
file, or unloading its module). The device and the other channels
stay in use. The driver's teardown runs while its channel still
works, and each of its requests ends on its own timeout: if the
device does not answer, the first request times out and holds the
channel, and each later one fails with `EBUSY` after its own wait
(about 1 s with the default wait), nothing sent; other channels'
sends do not lengthen it. A device request the driver kept
is answered with the default answer ("Requests from the device"
above).

**Unplug.** The device is gone, so the transfers stop first. Waiting
requests fail at once, with `-ESHUTDOWN` (a
request made after that, or one the USB core refuses before the
disconnect runs, `-ENODEV`), and then the function devices are
removed. A switch-off that fails because the device is gone is not
reported.

**Module unload.** `i2c-obmf.ko`, `obmf_tty.ko`, `gpio-obmf.ko`,
`spi-obmf.ko` and `obmf_memdev_host.ko` use symbols of `obmf.ko`, so
they are unloaded first; each unbinds its devices. An MTD device of the
memory device host that is open keeps the module in use; one that is
closed only after its device was removed is the case of
`KNOWN-ISSUES.md` (the MTD core's module reference). A GPIO line that a
consumer holds keeps `gpio-obmf.ko` in use until it is released.
Unloading `obmf.ko` then unbinds every interface the software way, and
waits for the device-link releases that the removed function devices
queued, so that none runs after the module is gone. An open `/dev/i2c-N`
holds `i2c-obmf.ko` (`KNOWN-ISSUES.md`); an open tty is hung up when its
device goes, and an open that races the teardown fails with `-ENODEV`.

**Transport failure.** After ten bulk IN errors in a row the device
is stopped and every request fails with `-EIO`. The core then calls
the `failed` operation of each published function driver, once, from
a work item; the serial driver hangs its tty up. The function devices
stay until the interface is unbound, or the device is unplugged.

**System suspend and resume.** Each function device suspends before the
interface, because it is the interface's child: the I2C adapter is
marked suspended, and the serial port stops sending. The interface then
waits for the requests in flight, stops delivering device requests, and
stops the transfers; the transport refuses new sends and waits for every
send in flight, each within its own timeout. New requests fail with
`-EAGAIN` until resume. A channel held for a late response stays held
across the suspend and the resume. A channel reset in progress stops at
its next channel 0 request and runs again at the resume. Resume starts
the transfers again and delivers the device requests that were queued. A
resume that cannot start the transfers stops the device, as a transport
failure. When the USB core resets the device during resume, the
interface is unbound and bound again, with a new discovery and new
function devices. A suspend that comes while discovery runs ends it at
its next request or in the wait between passes, and resume runs it
again; if that discovery fails, the interface is released as above, at
most once (`KNOWN-ISSUES.md` has the case of function devices that
discovery adds while the system prepares to suspend).

**Runtime power management.** The driver has no autosuspend support,
so the USB core keeps the device active while it is bound.

**A device that needs a reset.** The interface's
read-only `obmf/state` reads `needs_reset` while the device needs a
reset of the USB device to work again: after a transport failure
stopped it; while channel 0 is held after one of its requests got no
response and a later one was refused for it (no channel can then be
switched on, off or reset); or after a channel reset that followed an
unsent answer failed, before it was sent or before the device confirmed
it. Otherwise it reads `live`, also while
discovery runs. A held channel 0 ends when its response comes, and a
failed channel reset when that channel's reset succeeds or an answer
is sent on it; the file then reads `live` again unless another cause
still holds. A stopped device ends
only when the interface is bound again. A change of the value sends
a uevent with `ACTION=change` and `OBMF_STATE=<value>` on the
interface and wakes `poll()` on the file, from a work that sends the
value it reads when it runs and only if it differs from the last one
sent: a value that changes and changes back before then, or a new
cause while it stays `needs_reset`, sends nothing, and a uevent that
cannot be sent is not sent again. The log lines say when each cause
began, not whether it still holds; the file says what holds now. The
driver never resets the
USB device itself: that is the platform's choice, for example from a
udev rule on that uevent. A device whose configuration cannot be read
is released, as above: its signal is the interface's unbind uevent,
after a "discovery failed" line. A suspend and a successful
resume change nothing; a failed resume of a device that was live reads
`needs_reset`.

**The device side.** The gadget function's channel goes offline, and
its auxiliary device and MTD device go, when the host disables the
channel, when the host resets or selects the interface again, when
the gadget is disconnected (`soft_connect` off, the `UDC` attribute
cleared, the cable out, a USB reset of the device) or unbound, and
when a channel's configfs directory is removed while the function is
in a configuration, which unbinds the gadget. A read in flight then
ends with `ENODEV`. `mtd_obmf.ko` uses symbols of `usb_f_obmf.ko`;
while an MTD device of it is open, neither module can be unloaded.
One that is closed only after its device was removed is the case of
`KNOWN-ISSUES.md` (the MTD core's module reference), as for the memory
device host.

## Counters

Each bound interface has a debugfs directory
`usb/obmf/<interface>/` (for example `usb/obmf/1-1:1.0/`), from the
bind on: it is there while discovery runs, and after a discovery that
failed until the interface is released. Its read-only counters:

| file | counts |
|---|---|
| `rx_messages`, `tx_messages` | messages received and sent |
| `rx_malformed` | received messages shorter than a header or than their header size, dropped; longer ones, kept without the extra bytes; device requests that cannot be decoded, answered invalid; with a dialect, messages it cannot decode |
| `rx_no_channel` | messages for a channel with no record; before the channel table is published, a second device request for one channel, and a kept one for a channel the table does not list |
| `rx_early` | device requests that came before the channel table was published, kept to be answered once it is |
| `rx_urb_errors`, `tx_urb_errors` | failed bulk IN and bulk OUT transfers |
| `stalls` | stalled endpoints |
| `fatal_errors` | transport failures that stopped the device |

A subdirectory `ch<n>/` exists for channel 0 and for each channel with
a function device:

| file | counts |
|---|---|
| `tx_requests`, `rx_responses` | host requests sent and their responses |
| `timeouts` | host requests that got no response in time |
| `rx_late` | responses after their request timed out: collected by the request that timed out, or dropped; during discovery's first wait, what the device still sent for an earlier binding |
| `held_refused` | host requests refused on a channel held for a late response |
| `channel_resets` | channel resets of a memory device channel the host switches |
| `reset_dropped` | device requests that arrived while a channel reset dropped them (from the lost answer until the reset write was answered) |
| `reset_discarded` | device requests read and not answered (queued, owed, or kept by the driver) that a channel reset ended, as the device drops them |
| `switch_deferred` | Errata 1 layout: checks that found another party's configuration change pending, so the host's switch was put off |
| `device_switched` | Errata 1 layout: the channel found switched by the device (RUNTIME_CONFIG_SUPPORTED 0), counted once while the driver is bound |
| `own_apply_pending` | Errata 1 layout: checks that found the host's own earlier apply still running, so its switch was put off |
| `own_reset_pending` | Errata 1 layout: checks that found the host's own unconfirmed channel reset still pending, so its switch was put off |
| `rx_dropped` | device requests not delivered for want of a record (a due answer still goes out as the default answer), requests that wait for no answer ended by the driver, left queued when the channel is freed, or answers with no wire form |
| `status_errors` | responses with a nonzero status |
| `protocol_errors` | malformed responses |
| `tx_errors` | requests or answers that could not be sent |
| `rx_device_requests` | device requests received |
| `tx_answers` | answers sent by a function driver |
| `default_answers` | default and invalid answers sent by the core |
| `rx_replaced` | reserved, stays 0 |
| `dreq_max_depth` | the most device requests the channel held at once (at most 19: 3 reserved records and a queue of 16) |

The interface directory also has `events/`, one file per event of
"Events" above, named `transport_failed`, `in_stalled`, `out_stalled`,
`in_clear_halt_failed`, `out_clear_halt_failed`, `in_overflow`,
`no_response`, `device_error`, `bad_response`, `rx_short`,
`rx_size_over_transfer`, `rx_trailing_bytes`, `rx_unknown_channel`,
`bad_device_request`, `answer_not_sent`, `channel_health`,
`device_request_queue_full`, `device_request_too_large`,
`channel_held`, `channel_reset`, `channel_reset_failed`,
`switch_failed`, `tx_dropped`, `gpio_set_failed`,
`gpio_irq_config_failed`, `gpio_irq_unused`, `memdev_refused`,
`memdev_not_ready` and `memdev_no_image`; `mmio_no_head`,
`early_unanswered`; `int_in_response`, `int_in_unexpected` (the
Interrupt IN endpoint, "Requests from the device"); `i2c_scl_held`,
`i2c_device_recovers`, `i2c_recovered`, `i2c_recovery_failed` and
`i2c_recovery_no_result`; `mmio_disc_not_ready`,
`mmio_disc_size_error`, `mmio_partial`, `mmio_device_write` and
`mmio_device_refused` (the MMIO window, "MMIO window"). The interrupt
IN endpoint's stalls, failed halt clears and overflows count in
`in_stalled`, `in_clear_halt_failed` and `in_overflow`. Each counts
the events of the interface, also those the rate limit kept out of the
log.

The gadget function has a debugfs directory named after the gadget's
device, `usb/<gadget device>/` (for example `usb/gadget.0/`), from its
bind to its unbind, with these read-only counters:

| file | counts |
|---|---|
| `rx_malformed` | messages dropped for their length or form, among them answers on a channel the function sends no request on |
| `ch0_requests` | channel 0 requests answered |
| `tx_errors` | IN messages the controller refused or ended in an error, and OUT requests it refused; not those a disconnect refuses or gives back |
| `tx_cancels` | IN messages the controller gave back cancelled |
| `rx_no_channel` | host requests for a channel number the function lacks |
| `rx_requeue`, `rx_requeue_fail` | OUT requests the controller had refused, queued again; and those it refused again |
| `rx_stale` | OUT messages of an interface setting before the current one, dropped unread |
| `set_alt_errors` | interface selections whose endpoints could not be enabled, which left the interface down |
| `rx_parked` | host requests that waited for an IN request for their answer, as the host had not read the answers before |

and one directory per channel, `ch<N>/`:

| file | counts |
|---|---|
| `tx_requests`, `rx_answers` | Memory Reads the controller took, and answers matched to one |
| `timeouts` | reads the host did not answer in time |
| `rx_late` | answers with no read waiting, dropped |
| `status_errors` | answers with a status other than success or busy |
| `size_cuts` | reads the host refused for their size, sent again smaller |
| `held_reads` | reads not sent while an answer was owed |
| `rx_refused` | host requests refused, as a memory device channel serves none |
| `add_errors` | auxiliary devices that could not be added |
| `applies`, `apply_rejected` | applies of the configuration in force, taken; applies of another, refused |
| `resets` | CHANNEL_RESET writes |
| `reset_reads` | reads a channel reset failed, in flight or not taken yet |
| `unsent_reads` | reads not sent, as no IN request was free for them |

Each serial port has a directory `obmf_tty/<tty>/` (for example
`obmf_tty/ttyOBMF0/`) with `tx_dropped`, the characters dropped after
an error or at close, and `tx_stalls`, the "transmit stalled" lines.
It goes at unbind.

With `CONFIG_FAULT_INJECTION_DEBUG_FS`, the interface directory also
holds `fail_bulk_in/` and `fail_bulk_out/`. They follow the kernel's
fault injection attributes, and their `error` file sets the errno a
failed transfer gets (default `EPROTO`).
