# Assumptions

Where the specifications leave a point open, this driver takes one
reading until the point is confirmed; each item says what is open, the
readings, what this driver does, what your device needs to work with
it, and what a device that reads it otherwise sees. The numbers are
stable: please quote them in reports, and tell us if your device takes
another reading. Gaps in the numbering are items already closed, or
items about code or tools that are not in this drop, or about one
platform as a whole.

## AS-2: whether the size limits count the 4-byte header

- Specification: `wMaxWrTransferSize` and `wMaxRdTransferSize`
  (OBMF-ICP over USB 1.0, 5.2, p11) bound a whole message, header
  included: a message is the data "that fits into USB Transfer"
  (OBMF-ICP over USB 1.0, 3.5, p7). `MAX_REQUEST_PAYLOAD_SIZE` and
  `MAX_RESPONSE_PAYLOAD_SIZE` (OBMF-ICP 1.0.0, Table 65, p65) give the
  largest request and response of a channel, but not whether the
  4-byte message header is counted. OBMF-ICP 1.0.0 Errata 1 (3 Dec
  2026), Issue 7, settles it: each limit is "the maximum size of the
  Payload" of a Request or a Response "for this channel, in bytes. The
  4-byte OBMF-ICP Message header (Table 3) is not included."
- Options: the header is counted; only the payload is counted
  (Errata 1).
- This driver: the reading depends on the layout the driver is built
  for. In both builds it sends messages of at most `wMaxWrTransferSize`
  bytes, and each bulk IN buffer is `wMaxRdTransferSize` + 4 bytes. New
  in drop 6: both builds also cap the messages they send at 4100 bytes
  (a 4096-byte payload): a larger write transfer size is cut to it, and
  larger channel limits to 4096; a transfer size above 4100 bytes gets a
  notice line.
  - A build for the 1.0.0 layout (the default) keeps the reading of
    drop 5, which works under both: it sends payloads of at most each
    channel limit - 4, header included in the limit, and accepts a
    response or device request payload of up to the limit + 4.
  - A build for Errata 1 (3 Dec 2026), new in drop 6, follows Errata 1:
    it sends, and accepts, a payload of up to each full limit, the
    header not counted.
- Prerequisites: transfer sizes of at least 64 bytes; channel limits
  with room for the channel's fixed fields, and in a build for the
  1.0.0 layout for the header too; a zero-length packet after a
  message whose length is a multiple of the bulk IN packet size
  (OBMF-ICP over USB 1.0, 6.1).
- If your device differs: a device that sends no zero-length packet
  after a message whose length is a multiple of the bulk IN packet size
  has it merged with the next message; both are dropped and counted in
  `rx_malformed` (KI-4). With a build for the 1.0.0 layout, a device
  that follows Errata 1 gets requests 4 bytes smaller than it could
  take; nothing fails. With a build for Errata 1, a device that counts
  the header in its limits gets requests up to 4 bytes larger than it
  can take.
- Closes when: the bulk IN buffer is sized exactly (KI-4); the build
  for Errata 1 already follows the settled reading.

## AS-8: on a serial channel both ends may have a request outstanding

- Specification: OBMF-ICP 1.0.0, Table 20 (p34), makes both ends of a
  serial channel requesters, and Table 1 #15 (p12) allows one
  outstanding request per channel without saying per direction. LSTP
  UART (LSTP 1.0, 4.5.2, p26) has the same pattern.
- Options: one request per direction; one per channel in total.
- This driver: answers a device write while its own write to the
  device may be in flight; the two are independent.
- Prerequisites: accept and answer a host write while the device's own
  write is still unanswered; tell the host's answer from the host's
  request by the request/response bit.
- If your device differs: a host write it answers busy is kept and sent
  again 10 ms later until the device takes it, so the host's transmit
  stalls while the device's own write is pending ("transmit stalled"
  after 5 s). From drop 6, a host write it does not answer is not sent
  again: it and every write behind it wait for the answer the device
  owes, until an unplug, a close, a hangup or a flush (AS-29). In drop 5
  such a write was sent again too, and a device that had taken the
  characters before it dropped the request got them twice.
- Closes when: the specification confirms the count.

## AS-10: an LSTP UART NACK is LSTP_NACK (0x04) only

- Specification: LSTP 1.0, 4.5.2 (p27): "Status field in the header is
  used to indicate ACK/NACK", with no value given; 3.1.1 (p8) names
  0x04 `LSTP_NACK` "LSTP link error or not established" and 0x06
  `LSTP_NOT_SUPP` "Device does not support this command or option".
- Options: 0x04 only; any nonzero status; 0x04 and 0x03.
- This driver: keeps the characters of a write the device answers
  with 0x04, busy 0x03 or timeout 0x02, and sends them again 10 ms
  later; any other nonzero status drops them. It answers a device
  write it refuses (its port is closed, or its buffer is full) with
  0x04. A device write it cannot decode, an unknown UART command for
  example, is answered with 0x06, so that the device does not send it
  again.
- Prerequisites: refuse a host write with 0x04; read 0x04 from the
  host as "send again later", and 0x06 as "do not send this again".
- If your device differs: a refusal sent as a status other than 0x04,
  0x03 or 0x02 loses the characters ("dropped <n> bytes: <errno>"). A
  device that sends a write again after 0x06 gets 0x06 again.
- Closes when: the specification names the value.

## AS-11: LSTP_TIMEOUT and LSTP_BUSY on I2C are the generic timeout and busy

- Specification: LSTP 1.0, 3.1.1 (p8), has one status set for all
  channels; on I2C, 0x02 "Command timed out" and 0x03 "LSTP link busy,
  retry later" can mean the OBMF-ICP I2C codes 0x40 and 0x42 (Table 25,
  p37) or the generic 0x02 and 0x03 (Table 4, p26).
- Options: generic codes; I2C codes.
- This driver: maps them to the generic codes. The caller gets
  `-ETIMEDOUT` and `-EBUSY` either way; the driver starts no bus
  recovery on LSTP (AS-18), and the client decides whether to retry.
- Prerequisites: none beyond LSTP 1.0 today.
- If your device differs: both readings give the caller the same
  error. A bus timeout reported this way starts no bus recovery,
  where an OBMF-ICP device's I2C timeout or Bus Busy status with SDA
  held low can (AS-20).
- Closes when: the specification answers it.

## AS-14: a device sends no device requests until discovery is done

- Specification: OBMF-ICP 1.0.0, 4.3 (p22), step 2a has the host
  enable a consumed channel to tell the device it may use it; step 3
  has channels enabled from manufacturing and says only when the host
  starts using them. This driver writes the enable bit only on a
  consumed channel whose host driver switches it on (a memory device
  channel, AS-47), so nothing tells the device the host is ready on
  the other channels.
- Options: no device requests before the host has read channel 0;
  the host answers early ones busy (0x03) so the device retries; the
  host keeps early ones and answers or delivers them once the channel
  is set up.
- This driver: new in drop 6, it keeps the first device request that
  arrives on a channel before discovery has read the channels, counts it
  in `rx_early` (debugfs), and once the channels are read gives it the
  answer of a channel that has no driver, without delivering it: a
  serial write is refused with nothing taken, which the device may send
  again. A second one on the same channel before then is dropped without
  an answer and counted in `rx_early` and `rx_no_channel`, unless, on an
  OBMF-ICP device, the kept one may need no answer (no payload, or a
  GPIO Interrupt Notify Datagram): the second then takes its place. If
  the bind fails, or the driver is unbound before the channels are read,
  the kept requests get no answer; a failed bind says so once (`<n>
  device requests not answered: reset the device`). Before every
  discovery pass, the first included, discovery waits while device
  requests keep arriving, up to the 30 s limit of that discovery run,
  checked after each 1 s wait, so about 31 s at most per run under
  normal scheduling (a run after a late answer has its own limit). Drop
  5 dropped every early device request without an answer, and waited
  only before a repeated pass.
- Prerequisites: send at most one device request on a channel before
  the host's first request there, and take a refusal with nothing
  taken as "send it again". At a rebind of the host's USB interface
  the device cannot tell the new binding from the old one (KI-47).
- If your device differs: a second device request on a channel before
  the channels are read is dropped, or takes the place of a kept one
  that may need no answer; the kept one is answered late, after the
  bind's wait. If the bind fails or the driver is unbound first, the
  channel waits until a USB reset or a replug. A device that keeps
  sending device requests while the host binds makes every bind wait
  longer before it reads the channels, up to about 31 s per discovery
  run, plus the time the reads take.
- Closes when: the specification says when a device may start using
  a channel enabled from manufacturing.

## AS-18: every LSTP I2C channel implements BUS_RECOVERY, with no side effect

- Specification: LSTP 1.0, 4.4.2, lists BUS_RECOVERY (command 0x00)
  among the I2C commands, with no further text; the I2C configuration
  of 4.4.1 has no field that says whether a channel implements it.
- Options: offer recovery on every LSTP I2C channel; never offer it
  for LSTP; offer it from a firmware version or capability bit, which
  LSTP 1.0 does not define.
- This driver: marks every LSTP I2C channel as offering recovery. Again
  from drop 6, as in drop 1, `i2c-obmf.ko` registers that recovery with
  the I2C core, so a caller of `i2c_recover_bus()` sends one
  BUS_RECOVERY. The driver itself starts none on LSTP, and a failed
  transfer sends nothing more. (Drops 2 to 5 registered no recovery:
  nothing sent BUS_RECOVERY, and a caller of `i2c_recover_bus()` got
  `-EBUSY`. In drop 1 the driver itself sent one after every transfer
  that failed with a timeout or busy status or got no response.)
- Prerequisites: for a direct `i2c_recover_bus()` call: implement
  BUS_RECOVERY on every I2C channel, or answer it with an error status
  (`LSTP_NOT_SUPP`, for example), and run it without effect on requests
  in flight on other channels.
- If your device differs: a bus held low stays held until the device
  clears it or is reset or replugged. Only a direct
  `i2c_recover_bus()` caller sees a device that lacks the command (it
  gets `-EBUSY` and the line "bus recovery failed on the device") or
  whose recovery disturbs other requests.
- Closes when: the specification says whether BUS_RECOVERY is
  mandatory and free of side effects, or adds a capability bit.

## AS-19: a nonzero LSTP Bus Arbitration Retries means the device retries

- Specification: LSTP 1.0, 4.4.1, has a Bus Arbitration Retries byte
  (0x00 "No Multimaster Support", 0x01 "1 Retry", 0xFF "256 Retries"),
  but does not say who retries a lost arbitration, or whether
  `LSTP_ARB_LOST` comes only after the device's own retries.
- Options: the device retries when the byte is nonzero, the host does
  not; the host always retries; the host retries the configured count.
- This driver: with a nonzero byte the I2C adapter does no retries of
  its own; with 0, or a configuration too short to hold the byte, the
  I2C core retries a lost arbitration up to three times.
- Prerequisites: set the byte to 0 on a channel whose firmware does
  not retry a lost arbitration; with a nonzero value, retry before
  answering `LSTP_ARB_LOST`.
- If your device differs: a device that sets the byte but does not
  retry gets no retry at all; the client sees `-EAGAIN` at the first
  lost arbitration. Only multimaster buses see it.
- Closes when: the specification says who retries.

## AS-20: an OBMF-ICP I2C bus recovery posts its result within 100 ms

- Specification: OBMF-ICP 1.0.0, 5.15.1, Table 69 (p67), defines
  TRIGGER_BUS_RECOVERY and the sticky BUS_RECOVERY_SUCCESS and
  BUS_RECOVERY_FAILED bits, but no time from the trigger to either.
- Options: poll for 100 ms; a longer window; also poll after a lost
  trigger response.
- This driver: again from drop 6, as in drop 1, a channel that offers
  bus recovery (5.15.2, Table 79, options bit 0) gets it registered with
  the I2C core. When the device fails a transfer with its I2C timeout or
  Bus Busy status, reports SDA held low and has its automatic recovery
  off, the driver runs the channel's recovery once inside that transfer:
  it clears the sticky status, sets TRIGGER_BUS_RECOVERY, and reads the
  status every 2.5 to 10 ms for a 100 ms window. Each read is a channel
  0 exchange with its own wait for the reply, so the transfer can last
  about 7 s. With no result in the window it logs `bus recovery: no
  result in <ms> ms`, counted in `events/i2c_recovery_no_result`, and
  the transfer returns its own error. (Drops 2 to 5 registered no bus
  recovery and never wrote TRIGGER_BUS_RECOVERY; drop 1 triggered a
  recovery after every transfer that failed with a timeout or busy
  status or got no response, and polled for its result for 100 ms.)
- Prerequisites: post a recovery's result within 100 ms of the
  trigger.
- If your device differs: a slower device's recovery is reported with
  no result, and the transfer fails with its own error. The recovery
  may still finish on the device, and the next recovery's poll can
  then take its result as its own; only the event line is affected.
- Closes when: the specification bounds the time, and a case where a
  recovery is due is defined.

## AS-22: a device whose channel configuration changes re-enumerates

- Specification: OBMF-ICP 1.0.0, 5.15 (p59-60), describes the
  configuration the host reads at discovery, but not whether the
  channel table may change while the USB device stays enumerated.
- Options: read the table once at bind, a change needs re-enumeration;
  read it again after a device-side reset is seen.
- This driver: reads the channel table once, when the interface is
  bound, and keeps it until it is unbound. It has no USB reset
  handling of its own, so a USB reset unbinds and binds the interface,
  and the table is read again.
- Prerequisites: re-enumerate, or reset the USB device, whenever the
  channel configuration changes.
- If your device differs: requests go to channels that changed type or
  limits; they fail with device errors or time out, and the function
  drivers stay bound to channels that no longer match.
- Closes when: the specification says what may change while the
  device stays enumerated.

## AS-24: an LSTP device ends configuration slices short a bounded number of times

- Specification: LSTP 1.0, 4.3.1.4, has a GPIO table of up to 255
  blocks of a count byte and 48-byte entries, and 4.1.2 lets a
  READ_CONFIG return "as much data as is available"; nothing bounds
  how short a device may make each slice.
- Options: bound the short slices of a channel and of a discovery
  pass; bound only the bytes read; also allow a slice per field
  boundary.
- This driver: reads a GPIO table until an empty slice. A channel may
  have at most 683 short slices (one 48-byte entry per slice over its
  32 KiB space), and a discovery pass at most 5461 (its 256 KiB budget
  over 48); full slices do not count. Past the channel's bound that
  channel is left out, and past the pass's bound every later channel
  of the pass too, each with "channel <n>: over budget, ignored".
- Prerequisites: send a GPIO table in full slices, or in slices that
  average at least 48 bytes.
- If your device differs: a long table, or the later channels of the
  pass, are left out with that warning.
- Closes when: the specification bounds the slicing, or the slice
  pattern of each device is known.

## AS-25: a device keeps its serial bytes under a NACK that lasts until the port opens

- Specification: OBMF-ICP 1.0.0, 5.5.2, Table 23, defines the NACK of
  a serial write, but neither specification says what a device does
  with a NACK that lasts minutes or hours, as for a console nobody has
  opened.
- Options: refuse device writes with characters while the port is
  closed; take and drop them; keep them in the tty buffer for the next
  open.
- This driver: while the port is closed, a device write with
  characters gets a NACK with a count of 0; one with events only is
  taken. On an open port a write gets the same NACK when the buffer
  has no room for its characters and the marks of its events. A
  refused write is not acted on at all: its events count, and Carrier
  Down hangs up, only when the write is sent again and taken. The host
  keeps the characters the device refuses in the same way: until the
  device takes them, or the port is flushed, hung up or closed.
- Prerequisites: keep a refused write and send it again, with its
  events; retry no faster than every few milliseconds, and keep the
  other channels going between retries; do not reset the channel
  because of the refusals.
- If your device differs: a device that retries without a delay fills
  the bus while a port is closed; one that drops a refused write loses
  that input (KI-20); one that resets the channel or stops its other
  channels makes a closed port cost more than lost output.
- Closes when: the device's retry pattern under a long NACK is known.

## AS-26: a device reports a nonzero serial line speed

- Specification: OBMF-ICP 1.0.0, 5.15.2, Table 78, gives the line
  speed and framing of a serial channel; it does not say whether 0 or
  an out-of-range field may appear.
- Options: refuse a speed of 0; use a default speed for it.
- This driver: refuses a channel whose speed is 0, with "line speed
  0", because the wait for each write is computed from it. Data bits,
  stop bits or parity out of range give 8N1, with a warning.
- Prerequisites: report the real line speed of every serial channel.
- If your device differs: that channel gets no tty.
- Closes when: the specification requires a nonzero speed.

## AS-27: the serial "transmit overrun" event means characters lost on their way to the host

- Specification: OBMF-ICP 1.0.0, 5.5.1, Table 22, bit 2, "Transmit
  overrun (typically remote Serial/UART interface to BMC)". It does
  not say whether the lost characters were bound for the host or for
  the device's remote line.
- Options: a loss mark in the host's receive stream and a count; a
  count only.
- This driver: inserts a `TTY_OVERRUN` mark where the event arrives,
  and counts it in `overrun` of `TIOCGICOUNT`.
- Prerequisites: set the bit only when characters on their way to the
  host were lost.
- If your device differs: a reader with `PARMRK` sees a loss mark
  where no character bound for the host was lost; the count is still
  right as a count of events.
- Closes when: the specification says which direction the bit
  describes.

## AS-28: the device chooses the length of a Generate Break

- Specification: OBMF-ICP 1.0.0, 5.5.1, Table 22, bit 0, Generate
  Break, has no length and no "break off" form.
- Options: one request per "break on"; a request per "on" and per
  "off", which has no form in Table 22.
- This driver: sends one Generate Break when the tty layer turns a break
  on, and nothing when it turns it off. A refused break is sent again,
  up to 20 times 10 ms apart, then fails with `-EIO`. New in drop 6:
  while the answer to a write is still owed (AS-29), a break fails at
  once with `-EBUSY`.
- Prerequisites: generate a complete break for each request.
- If your device differs: a device that waits for an "off" holds the
  line in break until the next request; `tcsendbreak()` lengths are
  not honoured.
- Closes when: the specification defines the break length.

## AS-29: a device answers a serial write within the default timeout plus its wire time

- Specification: OBMF-ICP 1.0.0, 5.5.2, Table 23, gives the answer to
  a serial write, but no time for it, for example while the device's
  own flow control holds its line.
- Options: a wait bounded by the default timeout and the characters'
  time on the wire, then drop the characters (drop 1); the same wait,
  then send them again (drops 2 to 5); the same wait, then wait for the
  answer the device still owes (from drop 6); no bound while the
  device's line is stopped.
- This driver: waits the default response timeout (1000 ms) plus twice
  the characters' time on the wire at ten bits a character, and cuts
  each request so that the wait fits 10 s. From drop 6, no timeout
  lengthens the wait (drop 5 doubled it after each timeout with no
  answer, up to 10 s, until the port was opened again), and a write that
  gets no answer in time is not sent again: its characters stay at the
  head, with every write behind them, and the next tries wait for the
  answer the device owes, which says how many it took. They are sent
  again only when no answer is owed (the request's own transfer timed
  out) or after a timeout status (0x02, 0x40). One "transmit stalled"
  line comes once the characters have been kept 5 s: 5 s after a
  refusal, about 6 s after a write that got no answer. On LSTP, a device
  write the host cannot decode, too large or with an unknown command, is
  answered 0x06 (`LSTP_NOT_SUPP`), not 0x07 (`LSTP_TOO_LARGE`).
- Prerequisites: answer each serial write at once: accept what you can
  take and NACK the rest; do not hold the answer until your line
  drains. Treat 0x06 for an oversized write as 0x07.
- If your device differs: a device that stays silent, for example while
  its remote line is stopped, blocks writers and stalls the transmit
  (the "transmit stalled" line and the channel's `timeouts` counter show
  it) until an unplug, a close, a hangup or a flush. In drop 5 a late
  answer could repeat or lose characters; from drop 6 the driver waits
  for it instead.
- Closes when: a run on hardware with the device's remote line
  stopped shows how long its answers take.

## AS-30: a device does not send again a request answered "invalid"

- Specification: OBMF-ICP 1.0.0, 5.2, Table 4, defines the invalid
  status, but no rule on whether a device may send the same request
  again after it.
- Options: answer an undecodable request invalid; leave it
  unanswered; send the type's default answer, which for serial is a
  NACK the device sends again unchanged.
- This driver: answers a serial write or IPMI request that it cannot
  decode with the invalid status and no body past the IPMI echo, after
  the other answers owed on the channel, and counts it in
  `rx_malformed`.
- Prerequisites: treat an invalid answer as final for that request;
  keep one outstanding request per channel.
- If your device differs: a device that sends an invalid request again
  loops with the driver, one answer per resend; one that has more than
  one request outstanding may match the invalid answer to a later
  request.
- Closes when: the specification defines the retry rule.

## AS-33: a device sends no GPIO interrupt events while no interrupt is configured

- Specification: neither OBMF-ICP 1.0.0 nor LSTP 1.0 says which
  interrupt configuration a line has before the host sets one.
- Options: none, so no events until the host configures a line; some.
- This driver: sets a line's interrupt only while a consumer holds it
  enabled, and runs the line's handler only then. An event for any
  other line is counted in `events/gpio_irq_unused`, with no log line,
  and dropped; an Interrupt Notify is still answered, and an LSTP
  interrupt event gets no answer. With no GPIO driver bound, the core
  gives each GPIO device request that is owed an answer its default
  answer (an Interrupt Notify: success), counted; a datagram, an LSTP
  interrupt event included, is dropped, counted.
- Prerequisites: send no interrupt event for a line whose interrupt
  was never configured.
- If your device differs: the counter grows; no line is affected.
- Closes when: the specification says what a line's interrupt
  configuration is before the host sets one.

## AS-34: a failed multi-line GPIO Set may have applied some entries

- Specification: neither OBMF-ICP 1.0.0 nor LSTP 1.0 says what a
  failed Set Values applied.
- Options: none of its entries; any prefix of them.
- This driver: cannot tell, so it keeps the values set before for
  every line of a Set message the device refuses, reads nothing back,
  and reports the failure ("cannot set line <n>: <errno>" or "cannot
  set lines: <errno>", counted in `events/gpio_set_failed`). A Set
  split over several messages stops at the first refused one; the
  messages before it stay set.
- Prerequisites: apply all entries of a Set Values message or none
  (AS-104).
- If your device differs: after a refused Set an output can be at a
  level the driver does not know: reads give the value set before,
  until the line is set again.
- Closes when: the specification says what a failed Set applies.

## AS-36: an LSTP line with a Z default starts at its released level

- Specification: LSTP 1.0, 4.3.1.2, allows a Z default output, which
  OBMF-ICP does not have; its level depends on the board.
- Options: the released level; leave the line out; refuse the channel.
- This driver: an open-drain output with a Z default starts high, an
  open-source one low; a push-pull output with Z stays an output and
  starts low.
- Prerequisites: use Z only on lines whose released level is the
  board's pull.
- If your device differs: the line reads a wrong level until it is
  set; nothing is driven because of it.
- Closes when: the LSTP specification gives the level of Z.

## AS-37: a cut LSTP GPIO table keeps its whole entries

- Specification: discovery can end an LSTP GPIO table early, at the
  READ_CONFIG range or on an error status after the first slice
  (`REQUIREMENTS.md`, "Device requirements: LSTP").
- Options: keep the whole entries; refuse the channel.
- This driver: keeps the whole lines and leaves a partial one out,
  with "channel <n>: GPIO table cut in line <m>".
- Prerequisites: keep the GPIO table within the READ_CONFIG range and
  answer every slice of it.
- If your device differs: the lines past the cut are missing; the log
  has one warning.
- Closes when: every device's GPIO table is shown to fit and to be read
  whole.

## AS-38: an LSTP GPIO table ends after 255 blocks or with its data

- Specification: LSTP 1.0, 4.3.1.4, gives the limit of 255 blocks but
  no end marker, and nothing on what may follow.
- Options: read up to 255 blocks or to the end of the data; a block
  with count 0 ends the table.
- This driver: reads up to 255 blocks; a block with count 0 adds no
  line; bytes after the 255th block are ignored with the debug line
  "channel <n>: <k> bytes after 255 GPIO blocks ignored" (a warning in
  drop 5).
- Prerequisites: send no data after the GPIO table.
- If your device differs: a debug line; no line is added.
- Closes when: the LSTP specification says how a table ends.

## AS-39: an LSTP GPIO channel always sends its first block count

- Specification: LSTP 1.0 does not say whether a GPIO channel may have
  an empty configuration.
- Options: leave the channel out; keep a channel with no lines.
- This driver: leaves a GPIO channel with an empty configuration out.
- Prerequisites: send at least the first block count for every GPIO
  channel.
- If your device differs: a GPIO channel with no lines gets no device;
  nothing else changes.
- Closes when: the LSTP specification says how a channel with no lines
  is described.

## AS-40: an LSTP GPIO error response carries no data the host needs

- Specification: LSTP 1.0 does not say whether an error response may
  carry data.
- Options: ignore the data; take the response as malformed.
- This driver: ignores data after an error status and reports the
  status.
- Prerequisites: put nothing the host needs after an error status.
- If your device differs: what a device puts after an error status is
  lost; the error itself is reported.
- Closes when: the LSTP specification says what an error response
  holds.

## AS-41: LSTP GPIO names are UTF-8 and persist states are 0 or 1

- Specification: LSTP 1.0 gives no encoding for GPIO names and no range
  for the persist state.
- Options: copy both as sent; check them and leave the line out.
- This driver: copies both as sent; the GPIO driver keeps at most 32
  bytes of a name and gives no name to a line whose name is empty or
  holds a control character (below 0x20, or 0x7f); bytes 0x80 and up
  are kept.
- Prerequisites: send UTF-8 names, NUL-padded, and a persist state of
  0 or 1.
- If your device differs: a line's name shows odd characters, is cut
  at 32 bytes or is missing; a persist state above 1 is not used by
  the host.
- Closes when: the LSTP specification gives the name encoding and the
  persist range.

## AS-44: a board description puts no devices below a serial channel's node

- Specification: neither specification covers firmware descriptions.
  A serial channel's node names the channel or disables it; the
  kernel could also bind devices described below it.
- Options: no devices below a serial node; register the port so that
  devices described below it bind.
- This driver: registers the tty without serdev, so a device described
  below a serial node (a Bluetooth chip, a GNSS receiver or a console)
  is not bound.
- Prerequisites: none for the device; describe no client devices
  below a serial channel's node.
- If your device differs: a client described below a serial node never
  appears; user space can still open the tty.
- Closes when: a board needs such a client.

## AS-45: ACPI tables for the device use the interface-object layout

- Specification: neither specification covers ACPI tables, and a USB
  interface has no ACPI object of its own (`REQUIREMENTS.md`, "ACPI
  example").
- Options: only channel objects below an interface object; also
  channel objects directly below the port object.
- This driver: looks for channel objects only below the interface
  object whose `_ADR` is the interface number, and says nothing when
  there is none.
- Prerequisites: place the channel objects below such an interface
  object.
- If your device differs: with channel objects directly below the port
  object, no channel gets a node, and a channel object with `_STA` 0
  there does not keep its channel from getting a device. If a channel
  number equals the interface number, that channel object is taken as
  the interface object. No warning says why.
- Closes when: a fielded ACPI table for such a device is known.

## AS-46: an LSTP status 0x04 on an I2C channel is a target NACK

- Specification: LSTP 1.0, 3.1.1 (p8), names 0x04 `LSTP_NACK` "LSTP
  link error or not established"; the I2C text of 4.4 gives no status
  for a target that does not acknowledge.
- Options: 0x04 is a target NACK; 0x04 is a link failure.
- This driver: on an I2C channel, takes 0x04 as a target NACK and
  returns `-ENXIO`, as for an absent device, without a message.
- Prerequisites: on an I2C channel, answer a target NACK with 0x04,
  and a link or controller failure with another nonzero status.
- If your device differs: a link failure on an LSTP I2C channel looks
  like an empty bus: `i2cdetect` finds nothing, and a client probe
  fails quietly.
- Closes when: the specification names the status of a target NACK.

## AS-47: the device enables every channel the host is to use

- Specification: OBMF-ICP 1.0.0, 4.3 (p22), step 3, has producer
  channels "pre-configured in Manufacturing and always enabled", but
  step 2a makes the host's enable the condition for channels the
  device consumes ("If it is not met, the Device boot will not
  proceed"), and 5.15 (p59) says the host "should enable all the
  necessary channels".
- Options: the device enables its channels and the host never writes
  the enable; the host enables a valid, disabled channel it is to use.
- This driver: leaves out, with a warning, a channel that is not
  enabled or not valid, and never writes CHANNEL_ENABLE on a channel
  the device produces or shares (DEVICE_ROLE 0 or 2). New since drop
  5: a memory device channel the device consumes is kept when it is
  found off; the memory device host switches it on at the first
  commit of an image, switches it off at bind if the device may have
  it on, and switches it off when it unbinds. A consumed channel of
  another type found off is left out as before. In a build for Errata 1
  (3 Dec 2026) the host makes these switches only on a channel that
  reads RUNTIME_CONFIG_SUPPORTED 1; the device switches one that reads
  0, which is kept only if found on (KI-53). At unbind a channel the
  host switches is left on while another party's configuration change
  is pending (KI-52).
- Prerequisites: enable every channel the host is to use, with a
  valid configuration, before the host reads channel 0; do not wait
  for an enable from the host, except on a memory device channel you
  consume, which the host switches on (in a build for Errata 1 (3 Dec
  2026), one that reads RUNTIME_CONFIG_SUPPORTED 1).
- If your device differs: its disabled channels get no device
  ("channel <n>: not enabled, ignored"), except a memory device channel
  it consumes that the host switches. A device that waits for the
  host's enable on any other channel it consumes does not finish
  booting; in a build for Errata 1 (3 Dec 2026) that includes a memory
  device channel that reads RUNTIME_CONFIG_SUPPORTED 0 (KI-53).
- Closes when: a device with consumer channels, or one that boots
  with its channels disabled, is to be supported, or the specification
  says the host must enable.

## AS-49: a device that answers a serial write busy did not take the characters

- Specification: OBMF-ICP 1.0.0, Table 4 (p26), lists 0x03 "Channel
  not ready / busy" with no count, and LSTP 1.0, 3.1.1 (p8), says
  "retry later"; neither says whether a serial device took any of the
  request's characters before answering busy.
- Options: busy means none were taken, keep them and send again; busy
  is an error, drop them with a warning (drop 1).
- This driver: keeps the characters and sends them again 10 ms later,
  with no limit; after 5 s, one "transmit stalled: busy" line.
- Prerequisites: answer busy only when you took none of the request's
  characters, and take them on a later try.
- If your device differs: characters it took before answering busy go
  out twice.
- Closes when: the specification says what busy means on a serial
  channel.

## AS-50: ten lines per five seconds per place in the code are enough to diagnose a device

- Specification: none; OBMF-ICP does not say how a host reports a
  device's faults.
- Options: one rate limit per place in the code, shared by all
  devices, with a counter per event; a rate limit per device; none.
- This driver: counts every event in the interface's `events/`
  directory in debugfs and logs it at most 10 times per 5 s from each
  place in the code, for all devices together. The configuration
  warnings of a bind are not part of this: each bind logs its first
  ten and then one line with the number not logged.
- Prerequisites: a report carries the first lines and the `events/`
  counters (`TESTING.md`, "What to send with a report").
- If your setup differs: with several devices failing at once, the
  lines of all but the first few are suppressed; the counters still
  count each device.
- Closes when: reports show the lines are enough, or need more.

## AS-51: a request whose send timed out has no answer worth waiting for

- Specification: OBMF-ICP does not say what a device does with a
  message it received only in part.
- Options: wait for a late answer only after a response timeout; also
  wait after a send that failed or timed out once the USB core had
  accepted it (planned, KI-48).
- This driver: holds the channel's next request only after a response
  timeout; a send that times out fails at once and holds nothing. From
  drop 6 on, no timer ends the hold after a response timeout: the next
  request waits up to its own timeout for the late answer, then fails
  with `EBUSY`, and nothing is sent.
- Prerequisites: do not answer a message whose send the host saw time
  out (the host cancels the transfer after its wait), or answer it
  before the host's next request.
- If your device differs: its late answer to such a message is taken
  by the next request on the channel (KI-1).
- Closes when: the specification says what a partly received message
  gets, a device is seen to answer such a message, or this driver
  holds the channel after such a send (KI-48).

## AS-53: a function driver's `failed` operation does not unbind, publish or wait for its own device requests

- Specification: none; a rule of this driver's interface for function
  drivers.
- Options: call the operation under the lock that delivers device
  requests, with the rule documented; call it without the lock.
- This driver: calls each published function driver's `failed`
  operation once after a transport failure, under that lock; the
  serial driver only marks its port failed and hangs it up.
- Prerequisites: a function driver's `failed` operation only marks
  its state and wakes or hangs up its users.
- If a driver differs: an operation that unbinds or waits for one of
  its own device requests deadlocks the channel when the device fails.
- Closes when: the operation is called without the lock.

## AS-54: every response on a channel held after a timeout is the late one

- Specification: responses carry no tag (OBMF-ICP 1.0.0, Table 3,
  p26).
- Options: take any response as the late one; match it to the
  timed-out request first.
- This driver: a response that comes while the channel is held and no
  request waits is counted in `rx_late` and ends the hold. In drop 5 it
  was dropped; from drop 6 it is kept for the request that timed out,
  and answers no other request.
- Prerequisites: send a response only to a request.
- If your device differs: an unsolicited response ends the hold early,
  and a late answer after it is taken by the next request (KI-1).
- Closes when: the specification adds a tag.

## AS-57: a device sends serial writes to the host without waiting for each answer

- Specification: OBMF-ICP 1.0.0, 5.5, does not say whether a device
  waits for the host's answer to a device write before it sends the
  next.
- Options: a queue per channel with a reported limit; one device
  request in flight per channel.
- This driver: queues up to 16 device requests per channel beyond 3
  reserved; a request that finds no room is refused with the default
  answer and logs "channel <n>: device request queue full, request
  refused"; `dreq_max_depth` in debugfs shows the most it held.
- Prerequisites: send a refused write again later.
- If your device differs: a device that waits for each answer never
  fills the queue, and a queue-full line then points to another cause
  (KI-20).
- Closes when: the specification says how many device requests may be
  in flight.

## AS-59: a function driver never needs to report one of the core's events itself

- Specification: none; a rule of this driver's interface for function
  drivers.
- Options: function drivers report their own events, and a malformed
  response through `obmf_fdev_protocol_error()`; export the core's
  report for any event.
- This driver: `obmf_fdev_report()` takes only the function drivers'
  events and warns once for one of the core's; a malformed response
  is reported as the core's bad response.
- Prerequisites: a function driver sees no core-level fault other
  than a malformed response.
- If a driver differs: that fault is not counted as the core's event
  until the interface gains a way to report it.
- Closes when: a function driver needs another core event.

## AS-60: an LSTP I2C channel has no target mode

- Specification: LSTP 1.0 I2C (4.4.2, pages 23-25) describes the
  channel as a controller only.
- Options: no target mode; a target mode over device requests, which
  needs a specification.
- This driver: the I2C adapter does not offer target registration.
- Prerequisites: a board does not use an LSTP I2C channel as a target.
- If your board differs: registering an I2C target on the channel
  fails with `-EOPNOTSUPP`.
- Closes when: LSTP or OBMF-ICP defines a target mode.

## AS-62: a Set Interrupt Config trigger the device refuses leaves the line as the device last took it

- Specification: OBMF-ICP 1.0.0, Table 17, lets a device refuse a Set
  Interrupt Config; the kernel sends the configuration after the
  consumer's call has returned, so the refusal cannot reach the
  consumer.
- Options: report it, count it, keep the line as the device last took
  it and send a refused trigger again at the next change; take any
  refusal as sent (not chosen: the device refuses line by line, so a
  refused first trigger leaves the line without an interrupt); refuse
  at request time, from a per-line capability the device does not
  describe.
- This driver: logs "cannot configure the interrupt of line <n>:
  <errno>" and counts `events/gpio_irq_config_failed`. A refused first
  trigger leaves the interrupt off: the line's events are counted in
  `events/gpio_irq_unused`. A refused change keeps the trigger the
  device last took. (Corrected in drop 6: drop 5 said every refusal
  leaves the interrupt off.) The next change of the line's interrupt
  sends the configuration again. New since drop 5: a refused disable is
  taken as sent and not sent again; a trigger with no answer in time or
  a malformed answer leaves the interrupt on, and the next change is
  sent whatever it is.
- Prerequisites: answer success only for a line whose edges you will
  report.
- If your device differs: a consumer waits for edges that never come;
  the log line and the counter show it. A device that refuses a
  disable keeps reporting the freed line until it is requested again
  or the function driver unbinds; each Interrupt Notify is answered, and
  each report is counted in `events/gpio_irq_unused`, none delivered. A
  trigger whose USB transfer fails after the device took it is taken as
  refused, so a change back to the recorded trigger is not sent (KI-38).
- Closes when: the specification says how a device tells which lines
  can interrupt.

## AS-63: a device sends one interrupt entry per edge and none after a disable

- Specification: OBMF-ICP 1.0.0, Table 18, does not say whether two
  edges between notifications give one entry or two, or whether a
  notification may follow a disable.
- Options: one handler run per entry, entries for lines without an
  interrupt counted and dropped; a read of the line on every entry.
- This driver: runs the handler of a line with its interrupt enabled
  once for each entry; counts the other entries in
  `events/gpio_irq_unused`.
- Prerequisites: send one entry per edge, or merge close edges into
  one; send nothing for a line after a disable is answered.
- If your device differs: a handler runs more or less often than edges
  came; a consumer that reads the line still sees its level.
- Closes when: the specification answers both points.

## AS-64: a device keeps a line's interrupt configuration until the host changes it

- Specification: OBMF-ICP 1.0.0 does not say whether a device keeps a
  GPIO line's interrupt configuration across a reset.
- Options: send it on change only; send every enabled line's
  configuration again after the device comes back.
- This driver: sends Set Interrupt Config only when the trigger differs
  from the last one the device took, or, new in drop 6, when that is
  unknown after an answer that did not come in time or was malformed.
- Prerequisites: keep each line's interrupt configuration while the
  interface stays bound.
- If your device differs: after the device loses the configuration,
  the line gives no more interrupts, with no log line, until a
  consumer changes the line's interrupt.
- Closes when: the specification says what a reset clears.

## AS-65: the state of an LSTP interrupt event is not used

- Specification: LSTP 1.0, 4.3.2, gives a state with each line of an
  IRQ_EVENT and does not say what it means.
- Options: drop it unread; check it and drop it; pass it on as a
  level, which no OBMF-ICP field holds.
- This driver: an event becomes an Interrupt Notify Datagram of the
  lines, without the states, which are not read. Changed since drop 5:
  an event with a state above 1 is no longer malformed and dropped.
- Prerequisites: none on the device; a consumer that needs the level
  reads the line.
- If your device differs: a consumer that reads the line after a short
  pulse sees the level after it; the edge is still delivered.
- Closes when: the LSTP specification says what the state means.

## AS-66: a device may send the next GPIO notification before the handlers finish

- Specification: OBMF-ICP 1.0.0, Table 18, does not say whether a
  device waits for the host's handlers before its next notification.
- Options: answer first and queue the next; answer after the handlers,
  which would block a handler that reads a line.
- This driver: answers an Interrupt Notify before the handlers run;
  the core holds up to 16 device requests per channel beyond 3
  reserved (AS-57). One more is not delivered and is counted in
  `rx_dropped`: an Interrupt Notify still gets the default answer,
  success (KI-76), and the log says "channel <n>: device request queue
  full, request refused"; a Datagram gets no answer ("request
  dropped").
  (Corrected in drop 6: drop 5 said the core holds up to 16 and
  refuses one more.)
- Prerequisites: send no more notifications than the queue holds while
  the handlers run, or merge edges.
- If your device differs: later notifications of a burst are lost,
  with that line and the channel's `dreq_max_depth` in debugfs.
- Closes when: a device with GPIO interrupts is run under a burst of
  edges.

## AS-68: a request the device does not take off the bus within the response wait would not have been answered

- Specification: OBMF-ICP over USB 1.0 gives no time within which a
  device must accept a request on its bulk OUT endpoint.
- Options: one wait for sending and answering, both `ETIMEDOUT`; a
  shorter send wait with its own errno.
- This driver: waits for the bulk OUT transfer for the whole response
  wait; a send that does not finish in that time fails with `ETIMEDOUT`.
  Each request has its own bulk OUT transfer, cancelled when its wait
  runs out, whatever the other channels send; the time it spends queued
  on the endpoint behind other channels' transfers counts against its
  wait. In drop 5, on a serial channel the wait then doubled as after no
  answer; from drop 6 no serial wait doubles.
- Prerequisites: take a request off the bus within the response wait,
  or do not answer it either.
- If your device differs: a device that takes requests slowly but
  answers at once costs the whole wait per request, also when the
  time went on other channels' transfers queued ahead of it on the
  endpoint.
- Closes when: a device is seen whose bulk OUT transfer does not
  finish within the response wait.

## AS-69: a device sends a timeout status only after its own timeout ran

- Specification: OBMF-ICP 1.0.0 Table 4 (status 0x02) and Table 21
  (0x40) do not say how long the device waits before it answers with
  them.
- Options: keep the serial wait on a timeout status; double it as after
  no answer (from drop 6, a missing answer does not double it either).
- This driver: a timeout status is an answer in time; the serial
  driver keeps its wait and sends the characters again 10 ms later.
- Prerequisites: answer 0x02 or 0x40 only after the request's own time
  on the line ran out.
- If your device differs: a device that answers 0x40 at once gets the
  same characters every 10 ms plus the request's time, with one
  "transmit stalled" line in the log after 5 s. (Corrected in drop 6:
  drop 5 said "transmit stalled" lines; one comes for each stall.)
- Closes when: the time a device waits before 0x02 or 0x40 is known.

## AS-70: a timeout status on channel 0 during discovery means the device is still starting

- Specification: OBMF-ICP 1.0.0 Table 4 gives status 0x02 but not when
  channel 0 sends it.
- Options: run the discovery pass again; fail the bind at once (the
  reading now taken, not built in this drop).
- This driver: discards a discovery pass that ends in a timeout
  status, a malformed response or a changed channel 0 header, and runs
  it again after a settle wait, up to three passes in one run of
  discovery; a failed pass runs again only if it ended within that
  run's deadline (30 s), so its last pass starts at most about 31 s
  after the run began, under normal scheduling, and a pass under way
  runs on. The run once more after a late answer (below) has its own
  three passes and 30 s. Changed
  since drop 5: a read with no answer no longer starts another pass.
  It holds channel 0; the bind waits one more response wait for the
  late answer, runs discovery once more if it comes, and fails
  otherwise.
- Prerequisites: answer a channel 0 read with 0x02 only while starting
  up.
- If your device differs: a device whose channel 0 answers 0x02 for
  longer than three passes, or always, fails the bind after the third
  pass, and the interface is released.
- Closes when: this driver fails the bind on a failed channel 0 read,
  or the use of 0x02 on channel 0 is known.

## AS-72: a request in flight at an unplug can time out before the disconnect

- Specification: none; the USB core calls the driver's disconnect some
  time after the cable is pulled, with no bound against the response
  wait.
- Options: return what happens first; turn a timeout followed by a
  disconnect into `ENODEV`, which would delay every timeout.
- This driver: a request whose wait runs out before the disconnect
  fails with `ETIMEDOUT`; the disconnect ends the other requests in
  progress, and cancels a send in flight at once. Changed since drop
  5: such a request fails with `ESHUTDOWN` (I2C clients still see
  `ENODEV`); a request made after the disconnect fails with `ENODEV`.
- Prerequisites: none from the device. Callers do not read
  `ETIMEDOUT` as "the device is still there".
- If your setup differs: a caller that retries after `ETIMEDOUT` makes
  one more request, which fails too: with `ESHUTDOWN` if the
  disconnect ends it, with `ENODEV` if it comes after the disconnect.
- Closes when: unplug runs show which errnos occur.

## AS-73: a device acknowledges a Generate Break, whether or not it can make one

- Specification: LSTP 1.0, 4.5.2, asks a device to ignore an event
  flag it does not support; OBMF-ICP 1.0.0 Table 22 says nothing.
- Options: a break request succeeds when the device acknowledges it;
  also accept a refusal as "no break support".
- This driver: `tcsendbreak()` (TCSBRK) sends one Generate Break; a
  refusal (NACK) is sent again up to 20 times, 10 ms apart, then fails
  with `EIO`.
- Prerequisites: a device without break support acknowledges the
  request.
- If your device differs: after 20 refusals `tcsendbreak()` fails with
  `EIO` after at least 190 ms; an error status fails it with `EIO` at
  once. On LSTP, "not supported" (0x06) gives "Operation not
  supported", which the kernel's tty layer turns into success: no
  break is sent, and the channel's `status_errors` counts it (seen on
  the USB4715 board's LSTP UART, KI-35). A success shows only that the
  device took the request, not that a break reached the line.
- Seen in drop 5's and drop 6's runs: the development microcontroller
  board's OBMF-ICP and LSTP firmware acknowledge it; in drop 5's, the
  USB4715 board's LSTP UART refuses it (KI-35).
- Closes when: each device's break support is known.

## AS-74: an LSTP device does not send a lost arbitration on a serial channel

- Specification: LSTP 1.0 defines ARB_LOST (0x05) for any request; a
  UART has no arbitration.
- Options: treat it as a permanent error; give it a code of its own.
- This driver: on a channel other than I2C, ARB_LOST is reported as
  the OBMF-ICP permanent error, the same status a serial NACK has
  (AS-10), with `EIO`. A debug line gives the LSTP status next to the
  OBMF-ICP one.
- Prerequisites: send ARB_LOST only on I2C channels.
- If your device differs: a serial lost arbitration and a serial NACK
  give the same status and errno; only the debug line tells them
  apart.
- Closes when: LSTP device makers confirm it, or a run with the debug
  line shows which status a device sends on a serial channel.

## AS-76: an SPI Write without data and with de-assert only releases the chip select

- Specification: Table 50 (p51) gives Write Data Size and the CS Control
  bits with no minimum size. A device may refuse a zero-length Write, or
  clock nothing and still not move the chip select.
- Options: (a) rely on it (chosen); (b) no release on native devices:
  the chip select waits for the next message's assert; (c) ask the
  authors first.
- This driver: On every error but -ENODEV and -ESHUTDOWN the controller
  tries the Write with CS Control 0b01 and sizes 0 (`obmf_spi_release()`
  in `spi-obmf.c`); a failure is logged at most ten times in five
  seconds and the next message asserts afresh. From drop 6, after a
  response timeout the channel is held: the release waits up to its own
  timeout for the late answer and goes out once that ends the hold; else
  it fails with -EBUSY, is not sent, and is logged "chip select N not
  released". Once an unbind of the interface has stopped the core, the
  release fails with -ENODEV at once, not sent and not logged.
- Prerequisites: A device takes an SPI Write with Write Data Size 0 and
  moves the chip select by the CS Control bits alone.
- If your device differs: The release fails ("chip select N not
  released") or does nothing, and the chip select stays asserted until
  the next message asserts it again; a device on another chip select may
  see two selected.
- Seen in drop 5's and drop 6's runs: the development microcontroller
  board's LSTP firmware answers this release with status 0x01 (KI-34).
- Closes when: The firmware authors confirm a zero-length Write, or a
  run shows the chip select released after an error.

## AS-77: an OBMF-ICP SPI Write/Read is full duplex

- Specification: Table 50 has separate Write and Read Data Sizes for
  Write/Read and does not say whether the read happens during or after
  the write.
- Options: (a) full duplex (chosen; LSTP's reading); (b) write then
  read: the controller would set SPI_CONTROLLER_HALF_DUPLEX and the SPI
  core would refuse tx+rx transfers.
- This driver: tx and rx in one transfer are one Write/Read with Write
  Data Size = Read Data Size = len.
- Prerequisites: A native device clocks both directions at once for
  Write/Read.
- If your device differs: Read data shifted by the write length; flash
  ID reads return the wrong bytes. The fix is one flag.
- Closes when: The OBMF-ICP authors say how a Write/Read clocks.

## AS-78: on OBMF-ICP, a command with neither CS Control bit keeps the chip select as it was

- Specification: Table 50 defines bit 5 (assert before) and bit 4
  (de-assert after) but not what a command with neither does.
- Options: (a) held to the next command (chosen); (b) released after
  each command: no chip select held across transfers or the core's cut;
  (c) ask.
- This driver: The first transfer asserts, the middle ones keep, the
  last de-asserts.
- Prerequisites: A device leaves the chip select as it was when a
  command has neither bit set.
- If your device differs: Multi-transfer flash commands (command,
  address, then data) lose the chip select between transfers and fail.
- Closes when: The OBMF-ICP authors say what a command with neither
  bit does.

## AS-79: the LSTP SPI command's chip select bits are those of its bit table

- Specification: LSTP 1.0 4.2.2 says "The upper 3 indicate what CS pins
  to use" (p13), which could read as a mask of three pins, while the
  table on p15 gives bits 4-5 as CS state flags and bit 6 as the CS
  select.
- Options: (a) the bit table (chosen; what existing LSTP devices use);
  (b) the "upper 3 bits" mask: three chip selects, no CS state flags.
- This driver: CS0 0x00 and CS1 0x40 with assert 0x20 and de-assert
  0x10; CS2 and CS3 refused.
- Prerequisites: An LSTP device reads bits 4-6 as the bit table on p15
  says.
- If your device differs: The wrong chip select, or none, is driven; a
  flash ID read returns 0x00 or 0xff.
- Closes when: The LSTP authors confirm the bit table, or a hardware
  run reads the right ID on each chip select.

## AS-80: an LSTP SPI channel runs mode 0 with 8-bit words, most significant bit first

- Specification: LSTP 1.0 4.2.1 lists no mode, polarity, bit order or
  word size, and the device cannot be asked.
- Options: (a) mode 0, 8 bits, MSB first (chosen; what SPI NOR flash
  uses); (b) refuse clients until the mode is known.
- This driver: Table 84 flags 0: the controller offers mode 0 only and
  8-bit words; a client asking another mode is refused at setup.
- Prerequisites: An LSTP device clocks mode 0, 8 bits, MSB first.
- If your device differs: Garbage on every transfer; the setup check
  cannot catch it because the device's mode is unknown.
- Closes when: The LSTP authors say which mode and word size a device
  runs.

## AS-81: only 8-bit SPI words are served

- Specification: Table 84 (p76) defines the word-size fields; Tables 50
  and 51 carry bytes only.
- Options: (a) 8 bits only, another width refused at probe (chosen); (b)
  a byte layout guessed (little endian words padded to bytes).
- This driver: A channel configured for another width gets no controller
  and the probe message names the widths.
- Prerequisites: A device that wants other widths is reconfigured to 8
  bits, or the authors define the layout.
- If your device differs: The channel is not served; visible at probe,
  never wrong data.
- Closes when: The spec defines the layout of wider words.

## AS-82: the higher of the read and write clocks is the channel's clock

- Specification: Table 84 (p77) names both as "Requested maximum SPI
  clock frequency" for each direction, not how one transfer in both
  directions is clocked.
- Options: (a) the higher (chosen): no client is overclocked; (b)
  the lower: a client rated between the two runs
  above its rating in one direction.
- This driver: min_speed_hz = max_speed_hz = max(RD, WR); setup refuses
  a client slower than that; the length cut uses min(RD, WR).
- Prerequisites: A device clocks each direction at or below its own
  maximum.
- If your device differs: A client rated below the higher clock is
  refused at setup though it would work in one direction.
- Closes when: Device behaviour is known or the authors say which clock
  a Write/Read uses.

## AS-83: an SPI transfer of at most 400 ms on the wire is answered within the default timeout

- Specification: Neither specification bounds the device's time to
  answer a long SPI transfer.
- Options: (a) the default wait and the clock / 20 cut (chosen); (b) a
  wait scaled by the length (up to 10 s, longer than the SPI core
  waits at unbind); (c) a smaller cut.
- This driver: Requests pass timeout 0 (the default); max_transfer_size
  includes clock / 20.
- Prerequisites: A device answers an SPI request within 1000 ms when its
  wire time is at most 400 ms.
- If your device differs: -ETIMEDOUT, and the message fails. From drop 6
  the channel is then held: the release waits up to its own timeout for
  the late answer and goes out once that ends the hold; else it fails
  with -EBUSY, is not sent, and is logged "chip select N not released"
  (in drop 5 it went out after the hold of at most one default timeout
  ended). Once an unbind of the interface has stopped the core, the
  release fails with -ENODEV at once, not sent and not logged.
- Closes when: A hardware run of long reads at the slowest clock, or a
  device timing statement.

## AS-90: an LSTP NOT_SUPP means the request is not valid for that channel

- Specification: LSTP 1.0 3.1.1 has NOT_SUPP (0x06), "Device does not
  support this command or option"; OBMF-ICP 1.0.0 Table 4 has no such
  code, and its own 0x06 means "Request size not supported".
- Options: INVALID with `-EOPNOTSUPP` (chosen); INVALID with `-EIO`, as
  LSTP_ERROR and a native INVALID; the raw 0x06 passed through (read as
  a size error; the old behaviour).
- This driver: NOT_SUPP becomes OBMF-ICP INVALID on every channel type;
  the caller gets `-EOPNOTSUPP`; the channel's status errors count it;
  no device-error line is logged.
- Prerequisites: a device sends NOT_SUPP only for a command or option
  the channel never supports, and LSTP_ERROR for a bad parameter.
- If your device differs: a device fault answered NOT_SUPP fails the
  request with `-EOPNOTSUPP`, the same as a host refusal, with no
  device-error line; only the counter and the debug line show it.
- Closes when: the firmware authors say when a device sends NOT_SUPP, or
  a run with the debug line shows which requests get it.

## AS-91: ten configuration warnings a bind, and a count of the rest, are enough to diagnose a device's channel table

- Specification: neither specification bounds how many channels a device
  lists with faults or says what a host logs about them.
- Options: ten lines a bind and a count (chosen); one line per bad
  channel; a ratelimit per call site; the count or the list in debugfs
  as well.
- This driver: the first ten channel warnings of each bind are logged,
  then "N more configuration warnings not logged".
- Prerequisites: a device's channel faults are few or repeat one cause.
- If your device differs: with more than ten different faults, the log
  says how many are missing, not which.
- Closes when: field use shows ten lines are enough, or a report needs
  the rest.

## AS-93: the device sets a consumer memory device channel's sizes, and the host fits them

- Specification: OBMF-ICP 1.0.0, Table 87 (p78-79), gives every size
  field of a memory device channel access "r", read only (Table 63,
  p61), so the device sets the sizes; on a consumer channel the memory
  is the host's, and the specification does not say how the host states
  the limits of its own store.
- Options: the device declares the sizes and the host fits them
  (chosen); the host writes `MEM_DEV_CFG` before APPLY_CONFIGURATION;
  another answer.
- This driver: the gadget function declares `DEVICE_SIZE`, `ERASE_SIZE`
  and `MAX_READ_SIZE` of each memory device channel from configfs, from
  the channel's directory `memdev.N`. The memory device host reads them
  and never writes `MEM_DEV_CFG`; it registers its image as an MTD
  device of `DEVICE_SIZE`, so a write past the end gets `ENOSPC`. It
  serves an image only once every byte of the device was written since
  the last commit: a shorter image is padded by the provisioning (with
  0xFF, for example), and a writer's close commits an image cut at the
  size.
- Prerequisites: the device's size fits every image the host is to
  serve.
- If your device differs: a device that waits for the host to write the
  sizes never comes online.
- Closes when: the specification authors say how a host states the
  limits of its own store. Sizes that stay device-declared confirm this
  reading; a size the host states or writes changes the host, which then
  writes it before APPLY_CONFIGURATION, and the gadget function, which
  takes its size from it.

## AS-94: on a consumer memory device channel the device reports write-protected and no media error, and the host reads neither

- Specification: OBMF-ICP 1.0.0, Table 74 (p69), describes the medium's
  write protection and media errors; on a consumer channel the medium is
  the host's.
- Options: the device reports write-protected and no media error, and
  the host reads neither (chosen); the device relays a media state of
  the host's.
- This driver: the gadget function reports `WRITE_PROTECTED` 1 and
  `MEDIA_ERROR` 0, and answers a `MEM_DEV_CONTROL` write with success
  and no effect; the memory device host reads neither.
- Prerequisites: none on another device.
- If your device differs: nothing today; the host's store is RAM and has
  no media errors.
- Closes when: the specification authors say what a consumer device
  reports, or a host store that can fail is to be served.

## AS-95: a consumer memory device read needs no consistency while the host's image is rewritten

- Specification: OBMF-ICP 1.0.0 has no generation or consistency field
  for a memory device channel.
- Options: no guarantee, the image written in place; whole images only,
  staged and swapped with the channel off (chosen); a generation the
  reader compares.
- This driver: the memory device host's writes go to a staged copy; a
  writer's close commits it only when every byte was written since the
  last commit, and the commit copies the staged image. Where the host
  switches the channel, that copy goes in with the channel off, after
  every read of the old image was answered, so the memory device the
  device reads is replaced: no answer, and no read of one such memory
  device, mixes two images or sees an erase. A write or an erase after
  the commit waits for the next commit. In a build for Errata 1 (3 Dec
  2026), on a channel that reads RUNTIME_CONFIG_SUPPORTED 0 the device
  switches the channel, and the copy goes in place while it reads
  (KI-53): each answer still comes from one image, but a read that
  takes several requests can get parts of two.
- Prerequisites: none for consistency where the host switches the
  channel; a read before an image is in place is answered 0x03
  (AS-115). On a channel the device switches (KI-53), the device's
  reader checks the checksums of what it reads. After a host answer
  lost once the interface is live, a device that answers the
  CHANNEL_RESET write before it resets can get the data of another
  read of the same size (KI-58): there a reader trusts the bytes only
  with firmware that resets before it answers that write, or after the
  USB device was reset or replugged, the image committed again and the
  bytes the device reads checked.
- If your device differs: where the host switches the channel, a
  reader that trusts the bytes it reads gets them from one image, but
  for KI-58: after a lost answer, a device that answers the
  CHANNEL_RESET write before it resets can get the data of the read
  before. On a channel the device switches (KI-53), a read that takes
  several requests can mix two images.
- Closes when: the owner of the device's reader confirms that it
  checks the checksums of what it reads, which matters only with a host
  that rewrites the image in place.

## AS-98: a 5-byte LSTP SPI configuration (count and clock) is complete

- Specification: LSTP 1.0 4.2.1 lists 13 bytes and does not say whether
  a device may send only the fields a host uses.
- Options: 5 bytes complete (chosen, as for the UART and I2C
  translations); all 13 bytes required.
- This driver: reads the device count and the clock from the first 5
  bytes; a shorter configuration is the "short config (N), ignored" bind
  warning and drops the channel.
- Prerequisites: a device's SPI configuration carries the device count
  and the clock in its first 5 bytes.
- If your device differs: nothing is lost (the later fields are not
  used); under 5 bytes the SPI channel is dropped with a bind warning.
- Closes when: the LSTP firmware authors say which fields a device
  always sends, or a hardware run shows each SPI device's configuration
  length.

## AS-99: an OBMF-ICP SPI Write's response may end after the echo

- Specification: Table 51 shows a Read Data Size in every SPI response
  and does not say whether a write-only response may leave it out.
- Options: both forms accepted (chosen, as the I2C driver's write-only
  response); Read Data Size 0 required; only the echo.
- This driver: a write-only request answered with no payload, or with a
  Read Data Size of 0, succeeds; any other payload is -EPROTO, counted
  as a protocol error.
- Prerequisites: a device answers an SPI Write with no payload or with a
  Read Data Size of 0.
- If your device differs: that write fails with -EPROTO and a
  protocol-error count; nothing is lost silently.
- Closes when: the OBMF-ICP authors say which form a write-only response
  takes, or a hardware run shows the device's form.

## AS-100: a hardware USB device controller enumerates again after a `soft_connect` disconnect and connect

- Specification: none; this is the Linux USB device controller core. Its
  `soft_connect` connect starts the controller again without re-enabling
  its async callbacks; the emulated controller (`dummy_hcd`) then never
  enumerates. The gadget function has not been run on a hardware
  controller.
- Options: assume a hardware controller comes back, and test the
  `soft_connect` step on hardware (chosen); avoid `soft_connect` and
  come back only by an unbind and bind of the gadget.
- This driver: the gadget function's online state follows the interface
  (`set_alt` and `disable`), not the controller's state, so it is the
  same either way: a disconnect removes the auxiliary device and its MTD
  device, and they come back once the host enumerates the device again
  and enables the channel. Our test on `dummy_hcd` brings the device
  back through the root-hub port and a rewrite of the gadget's `UDC`;
  `soft_connect` on is not run.
- Prerequisites: the device's USB device controller driver does not
  clear its async-callback state when the controller stops.
- If your device differs: after `soft_connect` off and on, the host does
  not see the device until the gadget is unbound and bound again.
- Closes when: the `soft_connect` case passes on a hardware controller,
  or its driver is read and found to clear the state.

## AS-101: the device's kernel has configfs gadgets, the auxiliary bus and MTD, and its reader reads the gadget function's MTD device as root

- Specification: none; these are what the device side of this driver
  needs from the device's kernel and from the program that reads the
  memory device.
- Options: none to choose; they are stated here as prerequisites.
- This driver: the gadget function needs `CONFIG_USB_CONFIGFS` and
  `CONFIG_AUXILIARY_BUS`; its MTD driver `mtd_obmf` (`CONFIG_MTD_OBMF`)
  needs `CONFIG_MTD` and registers the memory as a read-only MTD device
  `/dev/mtdM` (mode 0600), the child of the auxiliary device
  `usb_f_obmf.memdev.<I>`; the MTD core's nvmem view of it needs
  `CONFIG_NVMEM` only.
- Prerequisites: the device's kernel enables `CONFIG_USB_CONFIGFS`,
  `CONFIG_AUXILIARY_BUS` and `CONFIG_MTD`, and loads `mtd_obmf`; the
  reader reads the MTD device as root through one open checked to be
  the device found under its parent each time, not by its path or
  nvmem view again (AS-120).
- If your device differs: without these options the function or its MTD
  driver does not build or load, and no MTD device appears; a reader
  without root gets `EACCES`; a reader that opens an MTD device by
  number or name, or opens the path again after finding it, may open
  another one.
- Closes when: the integrator confirms that its device image meets these
  prerequisites, or a run on the device reads the memory through its
  reader.

## AS-102: a device whose firmware has stopped NAKs bulk OUT, so host sends time out

- Specification: OBMF-ICP over USB 1.0 names a NAK only for bulk IN
  with no data, and a STALL as the failure signal (6, p14; 8.1, p17);
  it does not say what a device that stops taking OUT data does.
- Options: it NAKs, and the host's sends time out; it keeps taking
  data, and the responses time out; it stalls or does not answer the
  transfer, and sends fail at once.
- This driver: sends each request in its own bulk OUT transfer, waits
  for it at most the request's timeout and then cancels it, whatever
  the other channels send; so every option is bounded the same way.
- Prerequisites: none.
- If your device differs: a stuck device that keeps taking data shows a
  response timeout ("no response") instead of send timeouts, and its
  channel is then held: later requests on it fail with `EBUSY`, not
  sent, until the late response comes or a disconnect, an unbind of the
  interface or a transport failure ends the hold (AS-123, KI-1). One
  that stalls or does not answer the transfer gives `EPIPE` or `EIO` at
  once.
- Closes when: a run with the firmware halted shows which, or the
  device controller's documentation says it.

## AS-103: the host cancels a timed-out send within about 0.5 s, so an SPI unbind with a silent device ends inside the SPI core's wait

- Specification: none; this is host behaviour. With a device that does
  not answer, an SPI unbind waits for the message in flight and one
  request to release its chip select, against the SPI core's wait for
  its queue of at least 5 s. From drop 6 on, no timer ends the hold
  after a response timeout: the message in flight ends after its wait
  (plus the cancel time if its send timed out), and the release is
  refused after its own wait without being sent, or, after a send
  timeout, is sent and ends after its wait plus the cancel time. That is
  at most about 2 s plus twice the cancel time; a device whose late
  responses come just inside each wait makes it about 4 s plus twice the
  cancel time. Once an unbind of the interface has stopped the core, the
  release fails with `ENODEV` at once, without being sent. In drop 5
  each was a hold, a wait and the cancel of its transfer: about 4 s plus
  twice the cancel time.
- Options: rely on a cancel within about 0.5 s; skip the release for a
  removed client, which would halve the bound.
- This driver: tries one release after the request in flight fails, also
  when its client is gone; after a response timeout the release waits
  for the late response and, if none comes within its wait, fails busy
  without being sent, or, once an unbind of the interface has stopped
  the core, fails with `ENODEV` at once, also without being sent; every
  later message of a removed client fails at once with `ESHUTDOWN`.
- Prerequisites: none from the device; the host's USB controller cancels
  a bulk OUT transfer, and a small buffer is allocated, within about 0.5
  s each.
- If your setup differs: on a host that is much slower, the SPI core
  gives up waiting for its queue ("problem destroying queue") while a
  message is still running; that message can then use memory the unbind
  has freed and crash the host (the use after free drop 5 fixed, KI-31
  in `CHANGELOG.md`).
- Closes when: the cancel time is measured on the target hosts, or an
  SPI unbind with a silent device runs under KASAN on a device.

## AS-104: a GPIO Set Values message with an invalid entry changes no line and returns one status

- Specification: a Set Values response has one status for the whole
  message (OBMF-ICP 1.0.0 Table 19, p33; Table 3, p26); neither OBMF-ICP
  1.0.0, 5.4 (p30), nor LSTP 1.0, 4.3.2 (p19), says whether a message
  with one invalid entry changes the other lines, or which status the
  device returns. OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026), Issue 2, adds
  status 0x43, "The operation failed for at least one of the requested
  GPIOs.", and is still silent on the other lines.
- Options: all or none per message; the valid entries applied (the host
  would then have to read the lines back).
- This driver: never sends an invalid entry itself; after a refused Set
  it keeps the values set before for that message's lines and reads
  nothing back (AS-34); a Set of more lines than one message holds goes
  out as several messages.
- Prerequisites: on a Set with any invalid entry, change no line, and
  answer 0x40 for an unknown index, 0x42 for a write to an input, 0x01
  for reserved data or a bad payload, the first failing entry in the
  message deciding.
- If your device differs: lines it did change read back their old
  values, without an error, until they are set again.
- Closes when: the specification authors answer the question put to
  them, or the device's documentation says it.

## AS-106: an LSTP SPI WRITE answer may carry data; it is ignored

- Specification: LSTP 1.0, 4.2.2 (p14) gives the response to a WRITE
  as the 4-byte header alone; whether a longer one is malformed is not
  said. LSTP firmware has been seen to answer a WRITE with status
  0 and one data byte. Not stated in the specification.
- Options: the status decides and the data is ignored (chosen); the
  header only, data an error (every write-only SPI transfer then fails
  on such firmware); exactly one extra byte.
- This driver: a WRITE answered with status 0 and any data succeeds
  with nothing read; the data is not passed on, and a rate-limited
  debug line gives the channel and the length. An error status decides
  the outcome whatever data follows; an answer longer than the
  request's buffer is still a protocol error (`EPROTO`).
- Prerequisites: status 0 on a WRITE means the data was written; data
  after the header carries nothing the host needs.
- If your device differs: if the data reports a partial write, the
  host reports success for a write the device did not finish.
- Closes when: the firmware or specification authors say what the data
  is.

## AS-107: writing CHANNEL_CONTROL as one byte may clear a pending lock selection

- Specification: OBMF-ICP 1.0.0, Table 65 (p64-65), makes
  MANUF_CONFIG_LOCK_REQUEST "rw" and "Write-1, self-clearing"; it does
  not say whether a CHANNEL_CONTROL write must preserve it. Not stated
  clearly in the specification. Under OBMF-ICP 1.0.0 Errata 1 (3 Dec
  2026) the lock selection and bit 5, RUNTIME_CONFIG_DISABLE, read back
  until consumed, so the point holds for a build for the 1.0.0 layout
  only (KI-55).
- Options: one write of CHANNEL_ENABLE or 0, the other bits 0; read,
  then write back with only CHANNEL_ENABLE changed (two requests; a
  write-1 bit read as 1 would be requested again).
- This driver: in a build for the 1.0.0 layout (the default), switches a
  channel the device consumes on and off with one channel 0 write each,
  CHANNEL_ENABLE or 0 with the other bits 0, and resets a memory device
  channel with one write too: CHANNEL_RESET, with CHANNEL_ENABLE while
  the host has the channel on, the other bits 0. A build for Errata 1 (3
  Dec 2026) switches only after reading CHANNEL_STATUS and
  CHANNEL_CONTROL, writing nothing while another party's bit reads 1;
  its channel reset reads CHANNEL_STATUS only and writes CHANNEL_RESET
  alone, which clears a lock selection by the specification's own rule
  (Errata 1, Issue 7, Table 65: "self-clearing after global commit or
  reset"). So that build does not rest on this reading.
- Prerequisites: in a build for the 1.0.0 layout, no manufacturing lock
  flow runs on that channel while the host switches it on or off or
  resets it.
- If your device differs: a channel a tool selected for locking is not
  locked at the next commit.
- Closes when: the specification authors say whether the bit must be
  preserved.

## AS-110: a consumed channel stays enabled across a reset the USB core does not see

- Specification: OBMF-ICP 1.0.0, 5.15 (p60), says an OBMF or interface
  reset discards the runtime overrides, but not whether the enable the
  host writes on a consumed channel is one of them, nor how the host
  learns of a reset that does not re-enumerate the USB device.
- Options: the enable survives such a reset; the host detects the reset
  and switches the channel on again.
- This driver: at bind the host switches a consumed channel off when the
  device may have it on, and off again at unbind; the memory device host
  switches it on at its first whole-image commit, and off and on again
  around each new image. A USB reset, a resume with a reset or a
  re-enumeration unbinds and binds the driver again, and the new binding
  switches the channel on at the next commit. Nothing follows a reset
  inside the device. In a build for Errata 1 (3 Dec 2026), a channel
  reset by the memory device host writes CHANNEL_RESET alone and, once
  an image is committed, is followed by a switch-on (CHANNEL_ENABLE with
  APPLY_CONFIGURATION), whatever the reset reloaded, so that build does
  not rest on this reading for its own resets. In a build for the 1.0.0
  layout, a channel reset by the memory device host writes
  CHANNEL_ENABLE with CHANNEL_RESET while it has the channel on, so the
  channel stays on; only a reset that wrote it off is followed by a
  switch-on. In a build for Errata 1 (3 Dec 2026) the host makes all
  these switches only on a channel that reads RUNTIME_CONFIG_SUPPORTED
  1; the device switches one that reads 0 (KI-53).
- Prerequisites: a device keeps CHANNEL_ENABLE of a consumed channel
  the host switches across any reset that does not re-enumerate the USB
  device, or resets only with a USB reset or a disconnect.
- If your device differs: after such a reset it sees the channel off
  while the host's driver is bound, until the interface is bound again
  and an image is committed, a new image is committed, or a channel
  reset by the host switches it on again; the host logs nothing. On a
  channel the device switches (KI-53) neither a new image nor a new
  binding switches it on, and a channel reset by the host does so only
  once the device confirms it and the channel reads
  RUNTIME_CONFIG_SUPPORTED 1 again: until then the device has to, and a
  channel it has off at a new bind is not served.
- Closes when: the specification authors say whether the enable survives
  such a reset, or a device, or this driver's gadget function, is seen
  to keep or drop it.

## AS-111: the gadget function's channel 0 answers requests the specification leaves open

- Specification: OBMF-ICP 1.0.0, 5.3 and 5.15, make Short Read and Short
  Write on channel 0 mandatory, but do not say what a device answers to
  a read outside its register space or longer than its limit, to a Long
  Read or Write it does not offer, or to a write that spans read-only
  registers; nor what HEALTH_STATUS reads while a consumed channel waits
  for the host's enable, or when CHANNEL_RESET_DONE clears.
- Options: as below (chosen); stricter answers: 0x01 to any write of a
  read-only register, HEALTH_STATUS 2 while disabled, CHANNEL_RESET_DONE
  cleared once read (the gadget function takes this last one).
- This driver (the gadget function, in a build for the 1.0.0 layout):
  every channel 0 answer, refusals included, starts with the 2-byte MMIO
  head (the request's transaction, then 0; {0,0} for an empty request).
  It answers 0x01 to a Short Read of 0 bytes or past its register space
  (channel 0's header and one header per channel, up to 16), and to Long
  Read, Long Write and the reserved transactions; 0x06 to a Short Read
  longer than its largest message, set by its largest channel, less the
  4-byte header and the 2-byte head. A Short Write with data inside its
  register space succeeds (one with no data byte or past the space gets
  0x01, AS-139): it applies CHANNEL_CONTROL and stages CHANNEL_NAME and
  CONFIGURATION_DATA until APPLY_CONFIGURATION, a read showing the
  configuration in force; an apply of the bytes in force is taken and
  any other refused (CONFIGURATION_VALID 0, HEALTH_STATUS 3, the error
  indicator), the channel serving on with its configfs values (AS-124).
  CHANNEL_CONTROL reads back CHANNEL_ENABLE only; CHANNEL_STATUS reads
  HEALTH_STATUS 1 and CONFIGURATION_VALID whether the channel is enabled
  or not; CHANNEL_RESET_DONE clears when a Short Read covers
  CHANNEL_STATUS. A build for Errata 1 (3 Dec 2026) differs here:
  CHANNEL_STATUS also reports RUNTIME_CONFIG_SUPPORTED 1 and
  CHANNEL_ENABLED, which the CHANNEL_ENABLE of the last apply taken sets
  and a channel reset clears; a CHANNEL_ENABLE written alone reads back
  until the next apply or reset, which clears it, and switches nothing;
  RUNTIME_CONFIG_DISABLE and MANUF_CONFIG_LOCK_REQUEST have no effect
  and read 0, as the gadget function has no configuration lock.
- Prerequisites: a host reads channel 0 within the space it describes,
  at most 64 bytes at a time, writes only CHANNEL_CONTROL and
  CHANNEL_SPECIFIC_CONTROL, and does not read HEALTH_STATUS as the
  enable state (this driver's host does all three).
- If your host differs: it gets a status instead of data and may refuse
  the device, or misreads the channel state; a host that reads
  CHANNEL_RESET_DONE twice to see it set sees it once only. This
  driver's host is not affected.
- Closes when: the specification authors state the answers, or another
  host is seen to read the gadget function without these cases.

## AS-115: a host may enable a consumed channel before it has the content, and answers 0x03 until then

- Specification: OBMF-ICP 1.0.0, 4.3 (p22), has the host enable a
  consumed channel to tell the device it "can start using" it, with a
  boot image as the example; whether the content must exist by then, and
  what the device does with 0x03 "Channel not ready / busy" (Table 4,
  p26), is not stated.
- Options: enable when the driver serves the channel, and answer 0x03
  until the content exists; enable only once the content exists
  (chosen); a status or field the specification authors add.
- This driver: at bind the host switches a consumed channel off when the
  device may have it on, never on. The memory device host switches it on
  at the first commit of a whole image (a writer's close with every byte
  written since the last commit), and off and on again around each new
  image; a switch the device does not take is tried 5 times, 200 ms
  apart, and then reported, and a channel with no image 300 s after bind
  is reported. In a build for Errata 1 (3 Dec 2026) the host makes these
  switches only on a channel that reads RUNTIME_CONFIG_SUPPORTED 1; the
  device switches one that reads 0 (KI-53). A read before an image is in
  place is answered 0x03. On a channel the host switches it comes from a
  device that reads a channel it was not given, or from one that still
  has the channel on from before the memory device driver bound, when
  the switch-off at that bind is put off (KI-52) or fails (KI-45). The
  gadget function comes online on the enable and fails a read answered
  0x03 with `EBUSY`, without retrying.
- Prerequisites: with this driver's host, none on a channel the host
  switches, which it enables only with its content, except one still on
  from before the memory device driver bound whose switch-off at that
  bind is put off (KI-52) or fails (KI-45): its reads are answered 0x03
  until an image is in place, and the device needs the same as with a
  host that enables earlier. In a build for Errata 1 (3 Dec 2026), a
  channel that reads RUNTIME_CONFIG_SUPPORTED 0 is switched by the
  device (KI-53) and may be on before the first commit, when a read is
  answered 0x03; there the device needs the same as with a host that
  enables earlier. A consumer device served by a host that enables
  earlier does not take the enable as "content ready": it retries a
  request answered 0x03 later, and bounds its own retries.
- If your device differs: a consumer that reads the enable as "ready"
  reads at once and, from a host that enables before the content, gets
  0x03 and may fail its boot or give up the channel.
- Closes when: the specification authors say whether the content must
  exist at the enable, and what a device does with 0x03.

## AS-116: no device this driver serves needs OBMF-ICP messages above 4100 bytes

- Specification: OBMF-ICP allows messages of up to 64 kB (OBMF-ICP
  1.0.0, Table 1 #25, p13) and transfer sizes of up to 65535 bytes
  (OBMF-ICP over USB 1.0, 5.2, p11); this driver limits each channel to
  4100 bytes to bound the memory a device can make it allocate. On USB a
  host cannot refuse an IN message larger than its receive buffer (the
  transfer fails before its header is seen), so the receive buffer keeps
  the declared read size and the refusal is per channel.
- Options: a fixed limit of 4100 bytes on each channel, the receive
  buffer at the declared size (chosen); a module parameter; no limit;
  the receive buffer cut too (a longer message overflows it and is not
  answered); a receive buffer that continues a long message across
  buffers (later).
- This driver: cuts every channel's limits to 4096 bytes of payload,
  4100 with the header; answers a device request above its channel's
  limit with 0x06 (0x41 on a memory device) and logs it; keeps each bulk
  IN buffer at the declared read size; cuts its own write transfers to
  4100 bytes; names the declared sizes and the limit in one notice line.
  LSTP keeps its packet size. The memory device host refuses a read
  above 4096 bytes with 0x41.
- Prerequisites: none beyond the device's own declaration.
- If your device differs: its device requests above 4100 bytes are
  refused with 0x06 or 0x41 and logged, not lost silently; a memory
  device consumer that reads more than 4096 bytes at a time gets 0x41.
- Closes when: you tell us your device's largest message, or a device
  that needs more is found.

## AS-118: this driver's MTD devices sit beside a BMC's own flash MTD devices without disturbing its flash tools

- Specification: none; this is how this driver's MTD devices share a
  system with the MTD devices of its firmware flash.
- Options: the MTD core's names and numbers, readers finding ours under
  the parent device (chosen); a fixed prefix or a device tree label.
- This driver: on both sides, the memory device host and the gadget
  function's MTD driver, an MTD device takes its channel's name (for
  example `fru`); the parent's name (`obmf.memdev_host.<N>` on the host,
  `usb_f_obmf.memdev.<I>` on the device) only for a channel with no
  name, or on the host one the driver discards (not valid UTF-8, or
  holding a character below U+0020 or U+007F). On the device a channel's
  `channel_name` is by default its configfs directory's name,
  `memdev.<N>`, so only an empty one gives the parent's name. The MTD
  core gives a device without a device tree alias `mtd<n>` the lowest
  number free. With `CONFIG_MTD_PARTITIONED_MASTER=y` an MTD device
  held open across a removal keeps its name until closed, so two can
  share it.
- Prerequisites: channel names that neither equal nor contain the names
  of the BMC's own flash MTD devices; the BMC's flash tools find their
  own MTD devices by name or device tree label, not by number or by
  walking every `/dev/mtd*`; this driver's modules load after the flash
  driver. The build commands of `README.md` leave the memory device
  modules out (`OBMF_MEMDEV_HOST=n OBMF_GADGET_MTD=n`; in a kernel tree
  `CONFIG_USB_OBMF_MEMDEV_HOST` and `CONFIG_MTD_OBMF` unset; a plain
  `make` builds them where the kernel has MTD, and so do its profile
  examples marked bench only, `OBMF_PROFILE=memdev-host` and
  `OBMF_PROFILE=gadget`), and an upgrade, made before either side is
  connected, deletes the copies an earlier build installed under one
  named release and module root, the root given to the install as
  `INSTALL_MOD_PATH`, before the new ones are installed (an install of
  the same form goes to the same paths; old copies are looked for under
  the whole module directory, compressed ones too, through links, and a
  failed search stops the upgrade), runs `depmod` for that release and
  root after the install, rebuilds that release's initramfs, and checks
  each side's running kernel, after a checked reboot into a replaced
  kernel or image of a running release, for neither driver registered on
  the auxiliary bus, a check that fails or cannot be made holding the
  connection, booting an image without one that stays: a driver still
  loaded or built in binds a new channel with no load. They are built
  only for a bench BMC, and a bench USB device, whose boot command line,
  module options and aliases, initramfs, mounts and crash-log or UBI
  configuration the integrator controls and has checked. There no
  storage consumer selects one of this driver's MTD devices: by name
  (each name they take, the channel's or the parent's above, as the
  device actually sends it, again after the device is reconfigured or
  replaced: an mtd-id of `mtdparts=` or `cmdlinepart.mtdparts=`, the
  text given to `mtdoops.mtddev=` or `pstore_blk.blkdev=` (a number
  given to these is also compared as a name, first: a channel named `3`
  is taken by `mtdoops.mtddev=3`), the board's flash MTD names, the
  names its scripts search `/proc/mtd` for); by number (the MTD core
  gives a new device the lowest number free, and `mtdoops` keeps the
  number of a device it found by name after that device is removed); by
  block or character device number or path (with `pstore_blk` built in
  and `pstore_blk.best_effort=Y`, `pstore_blk.blkdev=31:3` or `1f03` is
  `/dev/mtdblock3`; a module passes the text on as a path; `ubi.mtd=`
  takes `/dev/mtd<n>`); through an option given under a module alias; or
  by a mount or `block2mtd`. A match is a selection: the consumer takes
  this driver's MTD device, and its attach, its writes or its log may
  then fail. A consumer that starts later takes this driver's MTD device
  when it starts (`pstore_blk` best effort at its init; `ubi.mtd=` when
  UBI attaches: at its module's load, or at late init when built in;
  `block2mtd` at its init or a later parameter write). The pstore MTD
  back end (`mtdpstore`) keeps the number of a device it matched by name
  or number while it had none attached and then cannot use (smaller than
  twice its `kmsg_size`, 128 KiB at the default, or of an erase or write
  size it cannot take), and that device's removal then crashes the
  kernel: wherever that back end can run, also with no log device
  attached, keep this driver's names, and its numbers in any form it
  reads as a number, out of the effective `pstore_blk.blkdev=` before
  its MTD device can register. The checks in `TESTING.md`, "Memory
  device host", help there; they do not cover every way a kernel selects
  a storage device, so passing them does not clear a board. A
  `blacklist` line in a `.conf` file of `/etc/modprobe.d/` is an
  optional extra control, not a fallback: it stops a load by the
  device's alias, not one as another module's dependency, from an
  initramfs built without it or by hand, nor a driver built into the
  kernel (`=y`).
- If your setup differs: a tool that walks every MTD device reads or
  writes ours; one that opens a fixed number may open ours. A channel
  whose name matches an mtd-id of `mtdparts=` or the text given to
  `mtdoops.mtddev=` or `pstore_blk.blkdev=`, or whose MTD device takes
  a number one of these selects (a number given to it, or one
  `mtdoops` kept from a device it found by name), is partitioned as its
  MTD device registers, or the kernel's oops log or pstore records are
  directed to it as it is added, before udev or a flash tool sees it,
  or when `mtdoops` or the pstore MTD backend loads later; on the host
  its oops or pstore records go to the image being staged and reach
  the device only if a later commit takes them. A match the pstore MTD
  back end then cannot use crashes the kernel at this driver's MTD
  device's removal where that back end had no device attached; where
  it had the board's device attached, a name match moves the match to
  this driver's device, and its removal detaches pstore from the
  board's device. On the device the MTD
  device is read only, so no oops or pstore record is
  written to it (the device's own records are lost), but a matched
  mtd-id of `mtdparts=` still partitions it. With
  `CONFIG_MTD_PARTITIONED_MASTER` unset, a matched mtd-id of
  `mtdparts=` registers only the partitions, never the whole device,
  so a reader that looks for the channel name finds none.
- Closes when: each integrator confirms its BMC's flash tools, or a run
  on each BMC image shows them unaffected.

## AS-119: the memory device host's MTD device writes bytes as given, not with flash's clear-bits-only semantics

- Specification: none; NOR flash only clears bits until erased, and the
  host's image is RAM.
- Options: bytes as given, as on a RAM MTD device (chosen); emulate
  NOR's clear-bits-only writes.
- This driver: a write replaces the bytes of the staged image, which the
  device is served only once a writer's close commits a write of every
  byte since the last commit; an erase sets whole blocks to 0xFF; the
  MTD device is of type RAM (`MTD_RAM`), its flags `MTD_CAP_RAM`, which
  add `MTD_NO_ERASE` to the flags of NOR flash: no erase is needed, and
  a write replaces the bytes. `MTD_BIT_WRITEABLE` alone does not tell
  the two apart: NOR flash sets it too.
- Prerequisites: the provisioning writes whole images only through a
  checked writer: a checked read open of the MTD device found under its
  parent, then a write open made from it and checked again before a byte
  goes (AS-120; `TESTING.md`, "Memory device host"), not with a tool
  given the path such as `dd` or `flashcp`.
- If your setup differs: a tool that expects clear-bits-only writes
  leaves the bytes it wrote, with no error; a partial write commits
  nothing, so the device keeps the image it is served, and a whole-image
  write is served as written.
- Closes when: the integrator names its provisioning tool, and it writes
  whole images.

## AS-120: readers find this driver's MTD devices under their parent device, not by number or name

- Specification: none; MTD device numbers are reused at once, and with
  `CONFIG_MTD_PARTITIONED_MASTER=y` an MTD device held open keeps its
  number and name until closed.
- Options: find it under its parent each time (chosen); a udev symlink
  on the name; by number.
- This driver: on the device, the MTD device is the `mtd/mtdN` child of
  the auxiliary device `usb_f_obmf.memdev.<I>`, added each time the
  channel comes online; `<I>` is the lowest free id, not the channel
  number, so match the channel by the auxiliary device's `name` or
  `channel`; a new image switches the channel off and on, so it is a new
  device each time. On the host, it is the child of
  `obmf.memdev_host.<N>`, added at each bind. Each MTD device is named
  after its channel (for example `fru`).
- Prerequisites: the reader and the provisioning find the MTD device
  under its parent each time (the host's by its USB interface and
  channel number, the device's by its gadget and channel number, from
  exactly one match), and again after each connect, bind or channel
  switch (a directory found before one can be another channel's, and the
  checks cover the directory given, not the channel), and use it only
  through checked opens: they note the directory (named `mtd` and
  digits) and its inode number, open the device for reading and, to
  write, again for writing through `/proc/self/fd/N`; after each open,
  before a byte moves, that open file is a character device with the
  device number in the directory's `dev` file and the directory still
  has the inode number noted (`TESTING.md`, "Memory device host"); they
  then use that open file only, not the path again nor the nvmem view
  `/sys/bus/nvmem/devices/mtdN/nvmem` (both named by a number another
  MTD device can take once this one goes), close it on `ENODEV` and find
  it again. One writer at a time, with or without
  `CONFIG_MTD_PARTITIONED_MASTER`: the record of the bytes written is
  the device's, and a writer's close syncs the whole device, so two
  writers can mix their images and either close commits a full stage.
  Without `CONFIG_MTD_PARTITIONED_MASTER` a write open that reached a
  device which took the number between the opens is refused, but its
  close still syncs that device. A registration change is what can put
  another device on the number, so a write by hand or on the bench
  keeps every MTD device on that side as it is from the pick to the end
  of the write (no connect, bind, channel switch or flash change). A
  provisioning that starts at each MTD device's `add` event cannot keep
  that rule, since a bind during its run can add a device; it relies on
  one writer at a time instead (run it under a lock): a device added
  during the run has nothing written to it, since each MTD device starts
  with an empty record of the bytes written and its own run waits for
  the lock, so the sync of a refused write open commits nothing. With
  32-bit inode numbers the inode number can come back after a wrap, so
  the check holds for a bench procedure, not as a lasting identity.
- If your setup differs: a reader by number or name, or one that finds
  it under its parent and then opens its path or nvmem view again, may
  open another MTD device, or a held one that reads `ENODEV`.
- Closes when: the integrators confirm their readers, or a run on each
  side across a reconnect.

## AS-121: a kernel caller's erase of the gadget function's MTD device gets `-ENOTSUPP`

- Specification: none; the MTD core checks for an erase operation before
  it checks for a writeable device.
- Options: no erase operation, so `-ENOTSUPP` (chosen); an erase that
  returns `-EROFS`.
- This driver: the gadget function's MTD device is read only, with no
  erase operation; user space is refused at an open for writing
  (`EACCES`), and an erase ioctl on a read-only open (`EPERM`), before
  it reaches the MTD device.
- Prerequisites: no kernel user on the device erases it, or it takes any
  error as a refusal.
- If your setup differs: a kernel user that tests for `-EROFS` alone
  sees error 524.
- Closes when: a write path is planned, or the device's image has no
  in-kernel user of this MTD device.

## AS-122: no in-kernel user holds the MTD core's nvmem view of this driver's MTD devices

- Specification: none; the MTD core adds a read-only nvmem view to every
  MTD device, and a held view outlives the MTD device.
- Options: no device tree node, cells or layout, so no consumer finds
  the view (chosen); keep the state until the view is gone.
- This driver: sets no device tree node on its MTD devices, and frees
  their state at the last MTD reference.
- Prerequisites: no kernel driver, device tree or nvmem layout on the
  device or the host binds a consumer to these MTD devices.
- If your setup differs: a read through a held view after removal
  touches freed memory.
- Closes when: the device's and the host's platforms are read and have
  no such consumer.

## AS-123: an owed answer comes, or a failing state edge drops it on both sides

- Specification: answers carry no tag (OBMF-ICP 1.0.0, Table 62,
  p58), one request is outstanding per channel (Table 1 #15, p12), and
  CHANNEL_RESET has no stated effect on an owed answer (Table 65, p64).
  OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026), Issue 7, states that a channel
  reset "is expected to drop all pending requests and responses" (for
  a 1.0.0 device, AS-140). It states no effect on a pending request of
  an apply that disables a channel.
- Options: hold the channel until the answer or a state edge (chosen);
  a timed hold; a reset that drops owed answers.
- This driver: a timeout fails the caller and leaves the request
  outstanding; a new request on the channel waits up to its own timeout,
  then fails with `EBUSY`, counted and not sent. The late answer, a
  disconnect, the interface disabled or reset, or an unbind of the
  interface ends the hold; an unbind or a disable of the interface ends
  it on the host only, the device is not told (KI-47). Taking the
  channel offline does not end it. The host counts a late answer and
  keeps it for the request that timed out alone (AS-54). From drop 6 on,
  no timer ends the hold: drop 5 held a channel for at most 1 s after a
  timeout. The gadget function holds a channel the same way, and drops
  and counts a late answer. A host's CHANNEL_RESET ends a hold on the
  gadget. In a build for the 1.0.0 layout the gadget's reader then sends
  a read the reset dropped again, as a new request, up to 5 times; in a
  build for Errata 1 (3 Dec 2026) the reset disables the channel and the
  read fails. A read already at the gadget's USB device controller still
  reaches the host, which drops the channel's device requests until its
  reset write is answered. The gadget keeps an owed request across an
  apply that disables the channel: of the host's channel control writes
  only a reset ends it; the late answer and an interface reset end it
  too. The host built for Errata 1 (3 Dec 2026) resets a memory device
  channel after a lost answer whatever the channel's enable, so it never
  takes an apply as the end of a hold; an answer lost while the host
  binds schedules no reset (KI-60).
- Prerequisites: a peer answers every request it has read exactly
  once, or gives it up only with a state edge both sides see: a
  disconnect or replug, a USB reset, or for a data channel a
  CHANNEL_RESET. A device that takes a host's CHANNEL_RESET drops the
  channel's pending requests, and sends none of them, before it answers
  the CHANNEL_RESET write: the host treats every request of the channel
  after that answer as new. The specification does not order the
  answer and the reset.
- If your device differs: the channel stays held, its requests failing
  with `EBUSY`, until a state edge; after a response timeout, no wrong
  data within one binding, but for the reset order below (a request
  whose bulk OUT transfer fails after the USB core accepted it, with a
  transfer error, a short transfer or a stall, or does not finish
  within its wait, leaves the channel unheld, so a late answer to it
  can answer the next request within the same binding: KI-48, KI-1);
  across a rebind a late answer can answer a request of the next
  binding (KI-47). A device that answers
  the CHANNEL_RESET write before it drops the channel's old requests
  can, after a host answer that was lost although the device received
  it, have a read from before the reset answered after it; each later
  read of the same size then gets the data of the read before it,
  within one binding (KI-58).
- Closes when: the specification authors settle the rest of the
  CHANNEL_RESET path; Errata 1 (3 Dec 2026) settles the drop of pending
  requests and responses at a reset.

## AS-124: run-time configuration writes wait for APPLY_CONFIGURATION, and an apply reports whether it took

- Specification: OBMF-ICP 1.0.0, 5.15 (p60), buffers run-time writes
  until APPLY_CONFIGURATION and reports the apply in
  CONFIGURATION_VALID and HEALTH_STATUS, but does not say what a read
  returns before the apply, whether CHANNEL_NAME is applied, what state
  a refused apply leaves, what CONFIGURATION_VALID 0 then describes, or
  the order of the bytes of one write. OBMF-ICP 1.0.0 Errata 1 (3 Dec
  2026) says that a read "returns the currently applied configuration,
  not buffered values that have not been applied yet", and that
  CONFIGURATION_VALID alone reports the apply; whether CHANNEL_NAME is
  applied, the state a refused apply leaves and the byte order stay
  open.
- Options: writes buffered, reads showing the configuration in force,
  every apply reported, the channel serving on after a refusal
  (chosen); a read returns the buffered bytes; a refused apply stops
  the channel; CHANNEL_NAME outside the apply.
- This driver: the gadget function, in both builds, buffers CHANNEL_NAME
  and CONFIGURATION_DATA writes until APPLY_CONFIGURATION, a read still
  showing the configuration in force. It takes an apply with nothing
  written or with what is in force, and refuses any other:
  CONFIGURATION_VALID 0, HEALTH_STATUS 3, CHANNEL_ERROR_INDICATOR set,
  counted (`apply_rejected`) and logged
  (`obmf: channel <n>: configuration change refused`), the channel
  serving on; the written bytes are dropped either way. A refused apply
  clears RUNTIME_CONFIG_APPLIED in a build for the 1.0.0 layout and
  leaves it as it was in a build for Errata 1 (3 Dec 2026). In a build
  for Errata 1 every channel reports RUNTIME_CONFIG_SUPPORTED 1, and
  Channel 0's OBMF_DEVICE_NAME is buffered the same way and refused with
  CONFIGURATION_VALID 0 in CONFIG_STATUS and one log line only (AS-128).
  The host writes no channel's CHANNEL_NAME or CONFIGURATION_DATA.
- Prerequisites: a device buffers writes until the apply, reads back
  the bytes in force, reports every apply, keeps serving after a
  refusal, and stores every byte of one write before its
  CHANNEL_CONTROL acts.
- If your device differs: a read-back shows a change no apply took, or
  a refused change stops a working channel until a valid apply or an
  interface reset.
- Closes when: the specification authors answer these points.

## AS-126: a channel reset reapplies the configuration in force

- Specification: OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026), Issue 7, says
  a channel reset resets the channel's state machine and reapplies
  the channel configuration from its persistent values, and Table 64
  clears RUNTIME_CONFIG_APPLIED "on reset"; it does not say what
  becomes of a refused apply's error state, CHANNEL_ERROR_INDICATOR,
  the global RUNTIME_CONFIG_APPLIED or CHANNEL_ENABLE. Errata 1 also
  says "A rejected apply does not change this bit" of
  RUNTIME_CONFIG_APPLIED.
- Options: the unapplied bytes and the refused state dropped, the
  indicator and RUNTIME_CONFIG_APPLIED kept (chosen); the indicator
  cleared too; the refused state kept.
- This driver: in the gadget function, a CHANNEL_RESET drops the
  buffered bytes and the refused state, so HEALTH_STATUS and
  CONFIGURATION_VALID describe the configuration in force;
  CHANNEL_ERROR_INDICATOR stays set until CLEAR_CHANNEL_ERROR, and
  RUNTIME_CONFIG_APPLIED is kept. In a build for the 1.0.0 layout
  CHANNEL_ENABLE is what the reset's own write sets it to: the register
  is written whole, so a host writes CHANNEL_ENABLE with CHANNEL_RESET
  to keep the channel on, and a write of CHANNEL_RESET alone switches
  it off. In a build for Errata 1 (3 Dec 2026) the
  gadget keeps no persistent value of the enable, so the reset leaves
  the channel disabled until the host's next apply with CHANNEL_ENABLE.
- Prerequisites: the configuration in force is the persistent one (the
  gadget refuses every change a host applies, AS-124); a host clears
  the indicator with CLEAR_CHANNEL_ERROR.
- If your host differs: one more write to clear the indicator, or the
  channel reads valid where the specification reads refused until the
  next apply; no wrong data.
- Closes when: the specification authors say what a reset does to
  these points.

## AS-127: in one CHANNEL_CONTROL write the request bits act as CLEAR_CHANNEL_ERROR, then APPLY_CONFIGURATION, then CHANNEL_RESET

- Specification: OBMF-ICP 1.0.0 Table 65 (p64-65) gives
  CHANNEL_CONTROL three write-1 requests and no order between them
  within one write. OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026) states no
  order either; there CHANNEL_ENABLE is a latch an apply uses and a
  reset clears, so the order also decides whether a combined write's
  apply sees the enable.
- Options: clear, apply, reset (chosen); reset first (a refused change
  reads as taken); apply before clear (the write hides its own
  refusal).
- This driver: the gadget function acts in that order: an apply is
  judged on the bytes written before a reset in the same write drops
  them, and in a build for Errata 1 (3 Dec 2026) it takes the
  CHANNEL_ENABLE of the same write, which a reset in that write then
  clears again (AS-126). A reset with an apply of a differing
  configuration leaves the refusal shown by CHANNEL_ERROR_INDICATOR. The
  host never sets two of these bits in one write.
- Prerequisites: a host that needs a definite order sets the bits in
  separate writes, or reads CHANNEL_STATUS after a combined write.
- If your host differs: a host that judges the refused apply of a write
  that also carries CHANNEL_RESET by CONFIGURATION_VALID and
  HEALTH_STATUS alone (5.15, runtime step 4; Errata 1 (3 Dec 2026) names
  CONFIGURATION_VALID alone) reads success; CHANNEL_ERROR_INDICATOR
  shows the refusal, and in a build for the 1.0.0 layout
  RUNTIME_CONFIG_APPLIED 0 too. None for a host that writes the bits
  separately.
- Closes when: the specification states an order, or a host that sets
  two of these bits in one write is seen.

## AS-128: a device without configuration lock support advertises runtime configuration of Channel 0 and may still refuse every change of it

- Specification: OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026) makes Channel
  0's RUNTIME_CONFIG_SUPPORTED "Always 1 when
  MANUF_CONFIG_LOCK_SUPPORTED = 0" and lets an apply be refused ("A
  rejected apply does not change this bit"), but does not say whether
  such a device may refuse every change of Channel 0's configuration.
- Options: advertise 1 and refuse every changed name at the apply
  (chosen); take a changed name at the apply; a rule of the
  specification authors' own.
- This driver: the gadget function, in a build for Errata 1 (3 Dec
  2026), buffers OBMF_DEVICE_NAME writes until APPLY_CONFIGURATION,
  takes an apply of the name in force and refuses any other
  (CONFIGURATION_VALID 0, RUNTIME_CONFIG_APPLIED left as it was, one
  `obmf: channel 0: configuration change refused` line); the gadget
  has no configuration lock support.
- Prerequisites: a host that writes OBMF_DEVICE_NAME reads
  CONFIGURATION_VALID after its apply and treats 0 as refused, the
  name in force kept.
- If your host differs: a host that takes RUNTIME_CONFIG_SUPPORTED 1
  as a promise sees every name change refused and the old name kept;
  no wrong data.
- Closes when: the specification authors say whether such a device may
  refuse every change of Channel 0's configuration.

## AS-129: once an apply, a commit or a reset has consumed a CHANNEL_CONTROL latch, the bit reads 0

- Specification: OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026) makes
  CHANNEL_ENABLE, MANUF_CONFIG_LOCK_REQUEST and RUNTIME_CONFIG_DISABLE
  "Write-1, self-clearing" latches and says what a read returns before
  the apply or commit ("the value written"), not after it;
  CHANNEL_STATUS[9] CHANNEL_ENABLED is the enable status (p30-32).
- Options: the bits read 0 once consumed, the enable read from
  CHANNEL_STATUS[9] (chosen); they keep the last value written (a host
  would need another sign of a pending option).
- This driver: built for Errata 1 (3 Dec 2026), the host reads
  CHANNEL_CONTROL before each apply of a memory device channel and
  writes nothing while bit 0, 1, 2, 3 or 5 reads 1, deferring the
  switch; it takes the channel's enable from CHANNEL_STATUS[9].
- Prerequisites: a device clears these bits to 0 when the apply, the
  global commit or a reset consumes them.
- If your device differs: a bit 0 that keeps reading 1 after the apply
  that enabled the channel makes every later switch defer (one info
  line, then at most one line a minute); image swaps and the switch off
  at unbind do not go out.
- Closes when: the specification authors say what these bits read
  after they are consumed.

## AS-130: an apply uses the CHANNEL_ENABLE written in the same CHANNEL_CONTROL write

- Specification: OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026) says the apply
  "uses the values of CHANNEL_ENABLE and RUNTIME_CONFIG_DISABLE that
  are set when this bit is written" (p31), not whether values written
  in that same write count.
- Options: one write of CHANNEL_ENABLE with APPLY_CONFIGURATION
  (chosen); two writes, the enable first (one more exchange, and a
  window in which another party's apply consumes the host's enable).
- This driver: built for Errata 1 (3 Dec 2026), the host writes
  CHANNEL_CONTROL 0x0005 (CHANNEL_ENABLE and APPLY_CONFIGURATION) to
  switch a memory device channel on and 0x0004 (APPLY_CONFIGURATION
  alone) to switch it off, then checks CHANNEL_STATUS[9].
- Prerequisites: a device applies with the CHANNEL_ENABLE and
  RUNTIME_CONFIG_DISABLE of the write that sets APPLY_CONFIGURATION.
- If your device differs: the host's switch-on disables the channel;
  the host reads CHANNEL_ENABLED 0, the switch fails and is retried,
  after five tries it is reported failed, and the image is not served.
- Closes when: the specification authors say whether one write's
  enable is the one its apply uses.

## AS-131: a read of CHANNEL_CONTROL or CONFIG_CONTROL has no side effect

- Specification: OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026) names a read
  side effect only for CHANNEL_RESET_DONE ("cleared when it is read",
  p29); for CHANNEL_CONTROL and CONFIG_CONTROL it names none, and it
  does not ask a host to read CHANNEL_CONTROL at all.
- Options: a read changes nothing, and the host reads before it
  applies (chosen); write without reading (the host's apply would then
  consume another party's pending options).
- This driver: built for Errata 1 (3 Dec 2026), the host reads
  CHANNEL_STATUS with CHANNEL_CONTROL in one read before each apply,
  CONFIG_CONTROL too on a device that supports configuration locking
  and is not yet locked, and polls CHANNEL_CONTROL until the apply
  completes.
- Prerequisites: a device's read of these registers returns their
  value and changes nothing.
- If your device differs: a read that clears a latch loses another
  party's pending option or lock selection at the host's check.
- Closes when: the specification authors say whether a host may read
  these registers without side effect.

## AS-132: APPLY_CONFIGURATION reads 1 until the apply completes

- Specification: OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026) says the bit
  "self-clears when the apply completes" (p17) and that completion is
  reported by CONFIGURATION_VALID (p31), not whether the device answers
  the write before or after the apply, nor whether a read in between
  returns 1.
- Options: the bit reads 1 until the apply completes (chosen); the
  apply completes before the write's answer (no change needed); the bit
  clears at once while the apply runs (the host may read the old
  enable).
- This driver: built for Errata 1 (3 Dec 2026), the host polls
  APPLY_CONFIGURATION until it reads 0, within its 1 s reset bound,
  then reads CHANNEL_STATUS once; CHANNEL_ENABLED not as asked fails
  the switch (`EIO`; the memory device host retries it and reports it
  after five tries). An apply that never completes leaves the switch
  pending without a report (KI-56).
- Prerequisites: a device keeps APPLY_CONFIGURATION at 1 until the
  apply's result can be read, or completes the apply before it answers
  the write.
- If your device differs: a switch that was taken is reported as
  failed and retried by the memory device host; at worst the image is
  not served after its tries.
- Closes when: the specification authors say when the apply bit clears
  relative to the apply and the write's answer.

## AS-133: a CLEAR_FEATURE(ENDPOINT_HALT) is not an "OBMF/interface reset"

- Specification: OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026), runtime step
  6, discards runtime overrides "On every OBMF/interface reset" (p18);
  OBMF-ICP over USB 1.0, 8.2, says a halt clear and a bus reset "MAY
  result in OBMF-ICP protocol recovery". Which USB events are such a
  reset is not stated; for now this point is not put to the
  specification authors.
- Options: a halt clear is not one, the channels stay as they were
  (chosen); it is one, and the host switches its channels again after
  it.
- This driver: clears a stalled endpoint's halt and lets later
  transfers through (the message whose send stalled is not sent
  again); it neither runs discovery again nor switches channels again.
  Built for Errata 1 (3 Dec 2026), it keeps a memory device channel it
  switched on taken as on.
- Prerequisites: a device keeps its channels' enable and applied
  configuration across a halt clear of its OBMF-ICP endpoints.
- If your device differs: a channel the host had switched on may be
  off until the host switches it on again (at a commit of a different
  image, the first commit after a rebind, or a channel reset of its
  own); the memory device's reads stop meanwhile.
- Closes when: the specification says which USB events are an
  interface reset.

## AS-134: CHANNEL_SPECIFIC_CONTROL is not configuration buffered until an apply

- Specification: OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026) buffers
  "configuration fields" in Manufacturing configuration until an apply
  and lists "channel-specific settings" among what a tool writes
  (p16); runtime step 5 offers recovery "anytime via ...
  CHANNEL_SPECIFIC_CONTROL" (p18). Whether that register is buffered
  in Manufacturing configuration is not stated.
- Options: not buffered, writes act at once (chosen); buffered (the
  host's read-modify-write writes the applied bits over a tool's
  buffered ones); skip the recovery during a tool's flow (not built).
- This driver: starts an I2C bus recovery with read-modify-writes of
  CHANNEL_SPECIFIC_CONTROL (clear status, then trigger) after an answer
  that reports a held bus, whatever the device's manufacturing state.
- Prerequisites: a device acts on CHANNEL_SPECIFIC_CONTROL writes at
  once and reads back its current value, in both configurations.
- If your device differs: on a device that supports configuration
  locking, during a tool's flow on that I2C channel, the host's
  recovery writes the applied bits over the tool's buffered ones
  (KI-51), and the recovery itself may not act until an apply, so the
  bus stays held until then.
- Closes when: the specification authors say whether
  CHANNEL_SPECIFIC_CONTROL is buffered in Manufacturing configuration.

## AS-135: a CHANNEL_RESET of a disabled channel completes and sets CHANNEL_RESET_DONE

- Specification: OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026) offers a reset
  "while the channel is enabled" (runtime step 5, p18) and does not say
  what a reset written to a disabled channel does.
- Options: it completes and sets CHANNEL_RESET_DONE (chosen); it is
  ignored and CHANNEL_RESET_DONE stays 0; reset only an enabled channel
  (not taken: a disabled channel still owes the lost request).
- This driver: built for Errata 1 (3 Dec 2026), after a lost answer
  once the interface is live (not while it binds: KI-60), the host
  writes CHANNEL_RESET to the memory device channel whatever its enable
  and waits up to 1 s for CHANNEL_RESET_DONE; a timeout is reported
  once, the drop of device requests ends, and `obmf/state` reads
  `needs_reset` until an answer on the channel goes out or a later
  reset of the channel succeeds.
- Prerequisites: a device carries out a reset of a disabled channel,
  ends the request it owed there, and sets CHANNEL_RESET_DONE.
- If your device differs: a failed reset is reported and `obmf/state`
  reads `needs_reset` until an answer on the channel goes out or a later
  reset of the channel succeeds (the host switches the channel on again
  after the failed reset when it wants it on, except a channel the
  device switches after the reset, KI-53, which stays as the device has
  it); a device still waiting for the lost answer fails its reads until
  a USB reset or a replug (KI-50).
- Closes when: the specification authors say what a reset of a
  disabled channel does.

## AS-136: a device sends requests on a channel only while the channel is enabled

- Specification: OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026) offers runtime
  operations "while the channel is enabled" (p18) and gives
  CHANNEL_STATUS[9] as the enable status (p30); it does not say that a
  device sends no request on a disabled channel.
- Options: requests only while enabled, so a lost answer shows the
  channel was enabled (chosen); gate the reset on the host's last read
  of the enable (stale on a channel the device switches); no reset on
  such a channel.
- This driver: built for Errata 1 (3 Dec 2026), the host resets a
  memory device channel the device switches after a lost answer on it
  once the interface is live (not while it binds: KI-60), whatever its
  last read of the enable said.
- Prerequisites: a device sends no request on a channel whose
  CHANNEL_STATUS[9] reads 0.
- If your device differs: a reset is written to a disabled channel
  (AS-135); on a channel the device switches, the reset also reloads
  its persistent configuration (KI-50).
- Closes when: the specification authors say whether a device may send
  requests on a disabled channel.

## AS-138: in a build for Errata 1 (3 Dec 2026) the gadget function reports HEALTH_STATUS 1 on a disabled channel, not 2

- Specification: OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026), Table 65 as
  updated, adds CHANNEL_STATUS [9] CHANNEL_ENABLED (p30) and keeps
  HEALTH_STATUS with "2 - Channel Disabled" and "3 - Channel not
  ready, configuration not present or configuration error" (p29). It
  does not say whether HEALTH_STATUS must read 2 whenever
  CHANNEL_ENABLED reads 0, nor which of 2 and 3 a disabled channel
  with a refused apply reports.
- Options: HEALTH_STATUS as in 1.0.0, the enable state in
  CHANNEL_ENABLED only (chosen); HEALTH_STATUS 2 while CHANNEL_ENABLED
  is 0 (and 2 or 3 for a disabled channel with a refused apply), which
  changes every expectation of a disabled channel's status.
- This driver: the gadget function, built for Errata 1 (3 Dec 2026),
  reports HEALTH_STATUS 1 while the configuration in force is valid
  and 3 after a refused apply, enabled or not, and sets CHANNEL_ENABLED
  for an enabled channel. The host built for Errata 1 (3 Dec 2026)
  takes the enable state from CHANNEL_ENABLED, never from
  HEALTH_STATUS, which it only reports in a warning (at discovery,
  and after a switch-on that leaves CONFIGURATION_VALID 0).
- Prerequisites: a host of the gadget reads the enable state from
  CHANNEL_ENABLED, never from HEALTH_STATUS 2.
- If your host differs: one that waits for HEALTH_STATUS 2 before
  enabling a channel, or takes 1 as enabled, misreads a disabled
  channel of the gadget as ready.
- Closes when: the specification authors say whether HEALTH_STATUS
  must read 2 while CHANNEL_ENABLED is 0, and which of 2 and 3 wins.

## AS-139: the gadget refuses an MMIO write with no Data, and any Long Write, with status 0x01

- Specification: OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026), Issue 1 (p7),
  says a Short Write and a Long Write Request "shall carry at least one
  byte of Data", and names no status for a device that gets one
  without; OBMF-ICP 1.0.0 Table 4 (p26) has 0x01 and 0x06, neither
  named for it.
- Options: 0x01 for a write with no Data and for any transaction the
  gadget does not serve (chosen); 0x06 (request size not supported)
  for a write with no Data.
- This driver: the gadget function, in both builds, answers a Short
  Write with no Data byte after its address, and every Long Read or Long
  Write, with 0x01, and writes no register; it keeps 0x06 for a Short
  Read whose answer does not fit a message. The host never sends a write
  with no Data.
- Prerequisites: a host of the gadget sends no write without Data and
  no Long transaction on channel 0, or takes 0x01 as the refusal.
- If your host differs: one that expects 0x06 gets 0x01; both are
  refusals, and no register changes.
- Closes when: the specification authors say which status a device
  returns for a write with no Data.

## AS-140: a 1.0.0 device, like an Errata 1 device, drops the requests and responses pending on a channel at its CHANNEL_RESET

- Specification: OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026), Issue 7 (p31):
  "Channel reset is expected to drop all pending requests and
  responses"; OBMF-ICP 1.0.0 Table 65 (p64) names the reset and its
  completion only.
- Options: a 1.0.0 device drops them too (chosen); it keeps a device
  request it sent across the reset (the host would answer the
  discarded ones after it); it still sends an answer it owed (the host
  would drop the first answer after it).
- This driver: built for the 1.0.0 layout, after a lost answer on a
  memory device channel the device consumes, once the interface is
  live (not while it binds: KI-60), the host drops the channel's device
  requests, resets the channel alone, discards every request it had
  queued or owed there without answering it (counted in
  `reset_discarded`) and ends its hold on its own lost request; built
  for Errata 1 (3 Dec 2026) it does the same under Issue 7.
- Prerequisites: a 1.0.0 device, at a channel's reset, drops the
  requests it sent there and waits for no answer to them, and sends no
  answer it owed from before the reset.
- If your device differs: a device that keeps its request waits for
  an answer the host discarded (a memory device read stays held until
  a USB reset or a replug); one that still answers can complete the
  host's next request with the old answer.
- Closes when: the specification authors, who have been asked, say
  what a 1.0.0 channel reset does to pending requests and responses.

## AS-141: a device whose wMaxRdInterruptSize exceeds the Interrupt IN endpoint's packet size ends an interrupt IN message that fills its last packet and is shorter than wMaxRdInterruptSize with a zero-length packet

- Specification: OBMF-ICP over USB 1.0, 6 (p14): a message on an
  interrupt endpoint "SHALL fit within a single USB transfer.
  Multi-packet spanning is NOT SUPPORTED on Interrupt endpoints."; 6.1
  item 2 gives the zero-length packet rule for Bulk IN only; item 4
  (p15) says an Interrupt IN transfer ends on each service interval, for
  up to wMaxRdInterruptSize bytes. "NOT SUPPORTED" can be read as one
  message per packet (a wMaxRdInterruptSize above the packet size would
  then have no use) or as no message spread over two transfers, which
  item 4's transfer of up to wMaxRdInterruptSize bytes allows. None says
  how a message that fills its last packet ends when wMaxRdInterruptSize
  is larger than the packet size. The chosen option stays until the
  specification authors answer: under the second reading a buffer of one
  packet would split a message sent over two packets of one service
  interval.
- Options: the device ends it with a zero-length packet, as on Bulk IN
  (chosen); one message is one packet, and wMaxRdInterruptSize above the
  packet size is not meant for longer messages (the host would size the
  buffer at one packet); the device pads or splits so that no message
  fills its last packet (no host change).
- This driver: new in drop 8, it reads the Interrupt IN endpoint when
  wMaxRdInterruptSize is not 0 and fits what the endpoint moves in one
  service interval: it sizes the endpoint's buffer at
  wMaxRdInterruptSize and takes each completed transfer as one message.
- Prerequisites: such a device sends a zero-length packet after an
  interrupt IN message whose length is a multiple of the packet size and
  below wMaxRdInterruptSize, and sends no message longer than
  wMaxRdInterruptSize.
- If your device differs: the message is delivered late, at a later
  short packet or a full buffer; a message that follows it is merged
  into the same transfer: a valid first message may still be delivered,
  and the bytes after it are counted as malformed and ignored, so the
  second is lost (a GPIO interrupt or an I3C event not seen); a transfer
  the host controller ends with an overflow is counted and logged, and
  its data is dropped.
- Closes when: the specification authors say how an interrupt IN message
  that fills its last packet ends.

## AS-142: an MMIO receiver takes the transaction from bits [2:0] of the payload's first byte and ignores the reserved bits

- Specification: OBMF-ICP 1.0.0, Table 5 (p27): an MMIO payload starts
  with a 2-byte head whose first byte carries the transaction in bits
  [2:0]; bits [7:3] and the second byte are reserved, "Set as 0", which
  is a rule for the sender. The text gives a receiver no rule for a
  reserved bit that is set.
- Options: the receiver reads the transaction from bits [2:0] and
  ignores the reserved bits (chosen); the receiver refuses a payload
  with a reserved bit set (a device's request answered invalid, a
  response head taken as malformed).
- This driver: matches the head of an MMIO response to the request by
  bits [2:0] alone; the MMIO window, new in drop 8, reads a request the
  device sends on the channel by bits [2:0], so a write with a reserved
  bit set is reported as a device write and the driver attempts to
  answer it Success. Every head the driver sends has the reserved bits
  at 0.
- Prerequisites: a device sets the reserved bits of its requests and
  response heads to 0, or means nothing by them.
- If your device differs: a meaning a device puts in a reserved bit is
  lost without a counter or a log line; a write the other reading would
  refuse is reported, and the driver attempts to answer it Success, and
  a response head the other reading would call malformed is accepted.
- Closes when: the specification authors say whether a receiver ignores
  or refuses a set reserved bit in an MMIO payload.

## AS-143: an MMIO answer with a status other than Success still carries the 2-byte head

- Specification: OBMF-ICP 1.0.0, Table 5 (p27) frames every MMIO payload
  with the 2-byte head, the rest "as defined in subsequent sections";
  Tables 9 and 13 (p28, p29) leave out, for a status other than Success,
  the Data field only, and Tables 11 and 15 give a write's response "No
  Payload". None says per status whether the head stays.
- Options: the head stays, and an error answer is the head alone
  (chosen); an error answer has no payload at all.
- This driver: takes an error answer's errno from its status and reads
  none of its body, so either form is accepted from a device. The MMIO
  window, new in drop 8, attempts the refusal of a request the device
  sends that it does not accept (a read, a reserved transaction, a write
  without Data) with status 0x01 and the head alone, or with no payload
  when the channel's answer limit is below the head's 2 bytes; on an
  LSTP device's vendor MMIO channel, also new in drop 8, the driver
  gives every translated answer the head.
- Prerequisites: a device that sends a request on its MMIO channel
  accepts a 2-byte payload with a refusal.
- If your device differs: a device that takes extra payload on an error
  answer as malformed may drop the refusal of its own request and wait
  for an answer until the channel is reset. The driver change would send
  the refusal with no payload.
- Closes when: a device or the specification authors show the form of an
  MMIO error answer.

## AS-144: an LSTP device answers a vendor MMIO offset its firmware does not map with an error status

- Specification: LSTP 1.0, 4.7 and 4.7.2 (p28-29) give the vendor MMIO
  channel a READ and a WRITE at a 4-byte offset and say nothing of an
  offset the firmware does not map; 3.1.1 (p8-9) has LSTP_ERROR (0x01),
  "Invalid command or parameter", as the status for a refused parameter.
- Options: the device answers an unmapped offset with an error status
  such as LSTP_ERROR (chosen); it answers Success, with zeros for a read
  and the write dropped; it sends no answer.
- This driver: built out of tree (new in drop 8), it serves the vendor
  MMIO channel through the MMIO window as a window at base 0 of offsets
  0 to 0xfffffffe (AS-156; offset 0xffffffff is out of reach, KI-84) and
  passes each access on; it does not guess a map. An answer with
  LSTP_ERROR fails the access with EIO and is logged as a device error
  at a rate limit; any other status is mapped as on the other channels;
  a Success answer is taken as data.
- Prerequisites: a device answers an offset it does not map with a
  status other than Success, so that a caller can tell a register from a
  hole. Read only a register range the device's vendor documents.
- If your device differs: an answer of Success makes a read of a hole
  return zeros and a write to it appear to succeed, with nothing
  reported; a device that sends no answer makes the access fail with
  ETIMEDOUT after the host's wait, and the channel waits for the late
  answer.
- Closes when: a run on an adapter with LSTP firmware shows what it
  answers for an unmapped offset.

## AS-145: an MMIO transaction's address is the window's base plus the offset into it

- Specification: OBMF-ICP 1.0.0, Tables 8, 10, 12 and 14 (p28-29) give
  each MMIO transaction an "address of data to read" (or write), and
  Table 75 (p69) gives each channel an MMIO_WINDOW_BASE_ADDRESS and an
  MMIO_WINDOW_SIZE. The text does not say whether the address is
  absolute or an offset into the window.
- Options: absolute, base plus offset (chosen); an offset into the
  window, to which the device adds its base.
- This driver: the MMIO window, new in drop 8, sends each transaction at
  MMIO_WINDOW_BASE_ADDRESS plus the file offset. With base 0 both
  readings agree.
- Prerequisites: a device whose window base is not 0 serves the
  addresses from its base to its base plus its size less 1, and answers
  an address outside them with 0x40.
- If your device differs: a device that adds its base again answers 0x40
  (EINVAL) for each access whose doubled address is past its window;
  where it is still inside the window, the read or write reaches another
  register than the caller asked for, with no error.
- Closes when: the specification states whether the address is absolute
  or an offset (its authors have been asked).

## AS-146: on an MMIO channel the device produces, the device describes its own window

- Specification: OBMF-ICP 1.0.0, Table 75 (p69) gives MMIO_WINDOW_SIZE
  as the "Desired size" of the window, and Table 66 (p66) has
  MMIO_WINDOW_SIZE_ERROR (rw), a window "too small - cannot be used by
  the OBMF-ICP Consumer", and MMIO_WINDOW_READY. Who sets the window,
  who writes the error bit, and what READY gates are not stated.
- Options: the device describes its window, and the host reads, reports
  and serves it (chosen); the host sizes or acknowledges the window
  (writes the error bit, or waits for READY before an access).
- This driver: the MMIO window, new in drop 8, reads the base and size
  the device reports at discovery and refuses only a size of 0; reports
  MMIO_WINDOW_READY clear and MMIO_WINDOW_SIZE_ERROR set once at bind;
  writes neither bit and does not wait for READY.
- Prerequisites: the device sets the window's base and size before
  discovery, and answers an access it cannot serve yet with a status
  (0x03 busy or 0x40), not with silence.
- If your device differs: a device that waits for the host to write the
  error bit or to see READY answers the window's calls with 0x03 (EBUSY)
  or 0x40 (EINVAL) until then; a READY clear at discovery was reported
  at bind.
- Closes when: the specification states who sets the window and the bits
  (its authors have been asked what a write of the error bit does).

## AS-147: a MAX_MMIO_READ_SIZE or MAX_MMIO_WRITE_SIZE of 0 means the channel does not take that direction

- Specification: OBMF-ICP 1.0.0, Table 75 (p69) gives the largest read
  and write transfer, each "capped to a 16-bit value", and does not say
  what 0 means.
- Options: 0 turns the direction off (chosen); 0 is an invalid
  configuration and the channel is refused; 0 means the channel's
  payload limits apply.
- This driver: the MMIO window, new in drop 8, fails calls in a
  direction whose size is 0 with EPERM, sending nothing, and the node
  has no mode bit for it; the other direction works only if its
  transactions fit the channel's request and response limits over the
  whole window (the Long ones from 4 GiB on), else it is off too; a
  channel with no direction left is not bound.
- Prerequisites: a device gives a direction it serves a size of at least
  1, and 0 to a direction it does not serve.
- If your device differs: a device that means "the channel's limits
  apply" by 0 loses that direction on this host: calls fail EPERM with
  nothing sent.
- Closes when: a device or a revision of Table 75 states what 0 means.

## AS-148: the two MMIO transfer sizes bound Long transactions as well as Short ones

- Specification: OBMF-ICP 1.0.0, Table 75 (p69) has one transfer size
  per direction and names no transaction kind; a Long Read's length is a
  16-bit field as a Short Read's (Table 12, p29).
- Options: one limit per direction for Short and Long (chosen); the
  fields bound Short transactions only.
- This driver: the MMIO window, new in drop 8, sizes the Short and the
  Long transactions of a direction from the same field. A read carries
  at most the lesser of MAX_MMIO_READ_SIZE and the channel's response
  payload limit less the 2-byte head, and needs its whole request (8
  bytes for a Short Read, 12 for a Long one, the command included)
  within the request payload limit; a write carries at most the lesser
  of MAX_MMIO_WRITE_SIZE and the request payload limit less 6 bytes for
  a Short Write or 10 for a Long one (the command and the write's
  header). From 8 bytes up each is rounded down to a multiple of 8. A
  Long transaction carries no more data than a Short one.
- Prerequisites: a device that serves Long transactions accepts a Long
  Read or Write of up to the declared size, as a Short one.
- If your device differs: a device that takes larger Long transactions
  gets more, smaller ones above 4 GiB; nothing fails.
- Closes when: a device with Long transactions or a revision of Table 75
  shows the bound.

## AS-149: an MMIO device carries out an aligned access of 1, 2, 4 or 8 bytes as one access of that width

- Specification: OBMF-ICP 1.0.0, Tables 8 to 15 (p28-29) give an address
  "(no alignment restrictions)" and a length, and no access width or
  rule for how a device carries a transaction out on its own bus.
- Options: the device keeps the width of each transaction (chosen); the
  device splits or merges accesses internally.
- This driver: the MMIO window, new in drop 8, sends a call that fits
  one transaction as exactly one, at the caller's address and length: a
  register is read or written whole only when the call covers it at its
  address and its full width fits both the rest of the window from that
  offset and the direction's transaction limit at the device address
  (the window's base plus the offset), without crossing 4 GiB; the limit
  is the `read <r>, write <w> per transaction, <lr>, <lw> per Long one`
  of the bind's dynamic-debug line, the Long ones from 4 GiB on. A call
  past the window's end is cut there. A longer call is split: when the
  limit is 8 bytes or more, each transaction but the last ends at an
  8-byte aligned address, so no aligned register of up to 8 bytes that
  the call covers is split; below 8 bytes into pieces of the limit from
  the call's address (the Long pieces of a call that crosses 4 GiB from
  4 GiB), which can split an aligned register (KI-90): read and write
  such a device's registers one register per call, at its address and
  width. An access that must be made at a width the limit cannot carry
  cannot go through the window. It never merges calls.
- Prerequisites: a device carries out an aligned transaction of 1, 2, 4
  or 8 bytes as one access of that width, or documents its own rule.
- If your device differs: a register that needs one 4-byte access may
  see byte accesses (a torn read, a side effect repeated); the host
  cannot see it, the answer can be Success.
- Closes when: the device's documentation states its access width.

## AS-150: a native MMIO device refuses an access it cannot carry out with 0x40, 0x41 or 0x06, not with 0x01 or 0x04

- Specification: OBMF-ICP 1.0.0, Tables 4 and 7 (p26-27) give the
  statuses, and Tables 8 to 15 name none for an unsupported length,
  alignment or transaction kind.
- Options: the statuses taken as each comes, 0x01 and 0x04 logged as the
  device's failure (chosen); 0x01 treated as a routine refusal on MMIO.
- This driver: returns 0x40 as EINVAL, 0x41 as EACCES and 0x06 as
  EMSGSIZE without a log line; 0x01 and 0x04 as EIO and 0x05 as ECHRNG
  with a rate-limited "device error" line.
- Prerequisites: a device refuses an address it does not serve with
  0x40, an access it does not allow with 0x41 and a length it cannot
  carry with 0x06, and keeps 0x01 for a request it cannot parse.
- If your device differs: a device that answers 0x01 for a routine
  refusal makes each such call fail EIO and log a device error at the
  rate limit; the caller still gets an errno.
- Closes when: the specification authors state which status covers which
  refusal.

## AS-151: a write the device sends on an MMIO channel it produces is a notification

- Specification: OBMF-ICP 1.0.0, 5.3 (p27) lets a Producer send a
  request to the Consumer, "for example, to notify the Consumer of an
  asynchronous change", and defines no notification transaction and no
  expected answer.
- Options: a device write is a notification, acknowledged and logged,
  its data not delivered, and a device read is refused (chosen); the
  host keeps the data and serves reads; the host answers busy.
- This driver: the MMIO window, new in drop 8, logs a device's Short or
  Long Write with at least one data byte, its length and address, and
  then attempts to answer it Success; logs a device's read, a reserved
  transaction or a write without data, and then attempts to answer it
  Invalid (0x01); either answer carries the 2-byte head only when the
  channel's answer limit holds 2 bytes, else no payload. An answer that
  fails to go out is reported by the rate-limited line `channel <n>:
  answer not sent: <errno>`, which names the channel, not the request,
  and by none when the device went (ENODEV, ESHUTDOWN; KI-89). With no
  window bound, the core attempts a busy answer (0x03).
- Prerequisites: a device's request on its MMIO channel is a write that
  needs only an acknowledgement; the device accepts Success with a
  2-byte payload.
- If your device differs: a device that expects its data kept or its
  read served loses that content. The host attempts an answer to each
  request; one that fails to go out is not sent again, and the device
  may then keep waiting for it, holding the channel, until a reset of
  the USB device or a replug.
- Closes when: the specification authors state what a Producer's request
  is and the answer it expects.

## AS-152: an MMIO device answers each transaction, a slow memory write included, within 1000 ms

- Specification: OBMF-ICP 1.0.0, 6.6 (p81) and OBMF-ICP 1.0.0 Errata 1
  (3 Dec 2026) leave timeouts to the host; no response time is stated,
  and a device may use the channel for slow one-time-programmable memory
  writes.
- Options: the default wait of 1000 ms for every transaction (chosen); a
  longer wait for writes, up to 10 s.
- This driver: the MMIO window, new in drop 8, waits 1000 ms for each
  transaction's answer. A transaction with no answer by then fails
  ETIMEDOUT, and the channel is held for the late answer: later calls
  wait their own wait, then fail EBUSY, sending nothing, until it comes.
- Prerequisites: a device answers each transaction within 1000 ms, a
  memory program cycle included.
- If your device differs: a slower write fails ETIMEDOUT although the
  device may still carry it out (an uncertain outcome: check the device
  before repeating it); the channel is held until the late answer.
- Closes when: the device's vendor states its worst-case time for a
  write.

## AS-153: the host reads the MMIO transfer sizes at discovery and never writes them, and no one changes them while the interface is bound

- Specification: OBMF-ICP 1.0.0, Table 75 (p69) gives MAX_MMIO_READ_SIZE
  and MAX_MMIO_WRITE_SIZE access "rw", and OBMF-ICP 1.0.0 Errata 1 (3
  Dec 2026) lets a Consumer change a channel's configuration at runtime.
  Whether the host must write them, and whether they may change while
  the host uses the channel, is not stated.
- Options: read at discovery, never written, a change seen at the next
  bind (chosen); the host writes them at bind; the host reads them
  before each call.
- This driver: the MMIO window, new in drop 8, sizes its transactions
  once at bind from the values read at discovery and writes no
  configuration field.
- Prerequisites: a device keeps the sizes it declared while the host's
  interface is bound, and serves transactions up to them without a write
  from the host; a tool that changes them does so with the host's driver
  unbound, or rebinds it.
- If your device differs: after a size is lowered at runtime the driver
  keeps the transaction size it set at bind until the interface is bound
  again, and a transaction above the new size may fail, with EMSGSIZE
  when the device answers status 0x06 (a call that fails after some of
  its transactions returns the bytes done); a device that waits for a
  write from the host refuses calls until then.
- Closes when: the specification authors state who writes the sizes and
  how a change reaches a bound host.

## AS-154: an MMIO read of 0 bytes is not sent

- Specification: OBMF-ICP 1.0.0, Tables 8 and 12 (p28-29) give the Read
  Length no minimum; OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026) forbids only a
  write without data.
- Options: a call of 0 bytes returns 0 and sends nothing (chosen); a
  read of 0 bytes sends a Read with Read Length 0.
- This driver: the MMIO window, new in drop 8, returns 0 for a read or
  write of 0 bytes and sends nothing. On an LSTP device's vendor MMIO
  channel this replaces the empty request of the `lstp` driver's node.
- Prerequisites: none on the device. A script that probed the channel
  with an empty access reads at least one byte at a documented offset
  instead.
- If your device differs: nothing changes on a device; a script that
  used an empty access as a probe learns nothing from it.
- Closes when: the specification authors state whether a Read Length of
  0 is allowed.

## AS-155: a device's OTP access over the MMIO channel is plain window reads and writes

- Specification: OBMF-ICP 1.0.0, 5.3 (Table 5, p27), defines the MMIO
  channel's Short and Long Reads and Writes at an address of the
  window; neither OBMF-ICP 1.0.0 nor OBMF-ICP over USB 1.0 says how a
  device's one-time-programmable (OTP) memory is reached through them.
- Options: OTP access is plain reads and writes of the window, any
  sequence of them issued by user space (chosen); a sequence with
  timing between the writes, or a program cycle slower than the host's
  wait; an access the four transaction types cannot express.
- This driver: the MMIO window has no device-specific code: a read or
  write that fits one transaction is one transaction at the caller's
  address and length, and any order or delay between accesses is the
  caller's.
- Prerequisites: a device's OTP memory is reached with Short and Long
  Reads and Writes at addresses its vendor documents, any order or
  delay it needs is kept by the caller, and each transaction is
  answered within the host's wait (1 s).
- If your device differs: a write that its OTP program cycle keeps
  past the host's wait fails with `ETIMEDOUT` and holds the channel
  until the late answer; an access the four transaction types cannot
  express is not served through the window. Tell us how your device's
  OTP access works.
- Closes when: a device's vendor publishes how its OTP memory is
  reached over the MMIO channel.

## AS-156: an LSTP vendor MMIO channel is a window at base 0 of offsets 0 to 0xfffffffe, bound only by the bulk packet sizes

- Specification: LSTP 1.0, 4.7 (p28-29) gives the vendor MMIO channel a
  Read and a Write at a 4-byte offset, and no window and no transfer
  limit.
- Options: a window at base 0 of size 0xffffffff, both transfer sizes
  0xffff, the packet limits deciding (chosen); a window or limit from
  the device's vendor configuration (no layout is defined); a smaller
  default.
- This driver: built out of tree (new in drop 8), it builds the OBMF-ICP
  MMIO configuration for the channel (base 0, size 0xffffffff, transfer
  sizes 0xffff) before the device's own configuration bytes, and serves
  it as an MMIO window whose transactions the channel's packet limits
  size (a read by the bulk IN packet, a write by the bulk OUT packet).
  Offset 0xffffffff is out of reach (KI-84).
- Prerequisites: an LSTP device answers a Read or Write at any offset
  its firmware maps, of any length its packet carries, and answers an
  offset it does not map with an error status (AS-144).
- If your device differs: an offset past a smaller window is answered as
  for an unmapped offset; a length above a smaller limit is refused
  (TOO_LARGE gives EMSGSIZE); `window_size` then overstates what the
  device serves.
- Closes when: the LSTP specification's owner states whether the channel
  has a window or a limit.
