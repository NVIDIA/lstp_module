# udev: GPIO consumers after the GPIO channel is created again

`60-lstp-gpio-consumers.rules` and its helper `lstp-gpio-consumers`
work around a kernel limitation described in the top-level
[README.md](../README.md#known-limitations): when the gpiochip of an LSTP
GPIO channel is removed and added again, the device tree consumers of its
lines (`gpio-leds`, `gpio-keys`, reset or enable lines of other devices)
are not probed again.

The gpiochip is created again whenever the LSTP device resets or
enumerates again on USB, the LSTP interface is unbound and bound, or the
driver is reloaded. Without the rule, LEDs described in the device tree on
an LSTP GPIO channel stop working after such an event until the next
reboot.

## What the rule does

When a gpiochip of an LSTP interface is added, the helper reads the
chip's device tree node and finds every device whose node, or a child
node of it that is not a device itself, names a line of that chip in a
`gpios`, `gpio`, `*-gpios` or `*-gpio` property. Then:

- an unbound device is probed;
- a bound device is unbound and probed again, so that it requests its
  lines from the new chip. This happens only for a new chip of a node
  seen before since boot: the first chip of each node after boot, and
  another add event for a chip already seen (the coldplug at boot, or
  `udevadm trigger`), change nothing that is bound, so a normal boot is
  not affected.

Devices below the same USB device as the chip are left alone: they are
created again together with the chip. Each action is logged to the
kernel log with the prefix `lstp-gpio-consumers:`.

A consumer that is probed again starts from its device tree state: an
LED comes back with its `default-state` (off if none is given), not with
the brightness userspace last set. Software that drives such an LED
should set it again after the event.

The rule needs a device tree; consumers described by ACPI or software
nodes are not handled. The helper is a POSIX shell script and uses only
`od`, `tr`, `fold`, `find`, `awk`, `sed`, `sort`, `ls`, `readlink`,
`mkdir`, `mktemp` and `rm` (busybox provides all of them).

## Install

The helper goes in udev's program directory (`pkg-config
--variable=udevdir udev`, usually `/usr/lib/udev` or `/lib/udev`), the
rule in a rules directory:

```
install -m 0755 lstp-gpio-consumers "$(pkg-config --variable=udevdir udev)"/
install -m 0644 60-lstp-gpio-consumers.rules /etc/udev/rules.d/
udevadm control --reload
```

When installing on a running system, also replay the add events of the
LSTP gpiochips that are already there:

```
for i in /sys/bus/usb/drivers/lstp/*:*; do
    [ -e "$i" ] || continue
    udevadm trigger --action=add --settle --subsystem-match=gpio \
        --sysname-match='gpiochip*' --parent-match="$i"
done
```

The helper then knows these chips: it leaves their bound consumers as
they are and probes the unbound ones, and the next time a chip is
created again its consumers are bound again. Without this step, the
first time a chip that was there before the install is created again,
its bound consumers (`gpio-leds`, `gpio-keys`) stay on the removed chip;
only the second time are they bound again. Running the step again does
nothing more than probe consumers that are not bound. It is not needed
after a reboot: the coldplug at boot replays the same events. If an
LSTP device was enumerated again between boot and the install, its
bound consumers may already be on a removed chip; the step leaves them
there until the chip is created again. To bind them again at once,
reboot, or unbind and bind them by hand.

In an image build, install the two files to the same places in the
image.

## Check

With an LED of an LSTP GPIO channel described in the device tree (here
`my_led`):

```
# The LED is bound and holds its line:
ls -l /sys/class/leds/my_led
echo 1 > /sys/class/leds/my_led/brightness

# Create the gpiochip again: unbind and bind the LSTP interface.
for i in /sys/bus/usb/drivers/lstp/*:*; do
    i=${i##*/}
    echo "$i" > /sys/bus/usb/drivers/lstp/unbind
    echo "$i" > /sys/bus/usb/drivers/lstp/bind
done
udevadm settle

# The helper bound the LED again, and it works:
dmesg | grep lstp-gpio-consumers
echo 0 > /sys/class/leds/my_led/brightness
```

`gpioinfo` (libgpiod) on the new chip shows the LED's line as used again.
Without the rule, the line stays unused and brightness writes have no
effect.
