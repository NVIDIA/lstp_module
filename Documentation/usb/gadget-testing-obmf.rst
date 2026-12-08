.. SPDX-License-Identifier: GPL-2.0

.. Section 22 of Documentation/usb/gadget-testing.rst, after "21. MIDI2
   function"; a kernel tree takes it there and adds "22. OBMF function"
   to the contents list at the top of that file.

22. OBMF function
=================

The function is provided by usb_f_obmf.ko module. It presents an
OCP OBMF-ICP over USB 1.0 interface with the memory device channels made
in its configfs directory, each produced by the host and consumed by the
device.

Function-specific configfs interface
------------------------------------

The function name to use when creating the function directory is "obmf".
The OBMF function provides these attributes in its function directory:

	================ ==========================================
	obmf_device_name device name reported to the host
	vendor_id	 OBMF-ICP vendor ID (PCI-SIG)
	device_id	 OBMF-ICP device ID
	================ ==========================================

Each channel is a directory memdev.N in the function directory, N its
channel number, 1 to 16, with these attributes:

	================ ==========================================
	channel_name	 name of the channel, by default memdev.N
	device_size	 memory device size in bytes
	erase_size	 erase block size in bytes
	max_read_size	 largest read request in bytes
	================ ==========================================

The function binds with at least one channel, and with no two channels
of one name. A gadget takes one obmf function, which may be linked into
several configurations; a second obmf function fails to bind.

Testing the OBMF function
-------------------------

Load mtd_obmf, and the host's memory device driver, only on a
controlled bench whose boot command line, module options and aliases,
initramfs, mounts and crash-log or UBI configuration you control and
have checked in the form the running kernel takes them; elsewhere
build without them (CONFIG_MTD_OBMF on the device and
CONFIG_USB_OBMF_MEMDEV_HOST on the host unset). On a board that ran an
earlier build, upgrade first, with the host and the device
disconnected: name the kernel release and module root you install to,
delete the earlier copies of both modules there, compressed ones too,
install with that root as INSTALL_MOD_PATH, run depmod for that
release and root after the install, and rebuild that release's
initramfs. Then check each side's running kernel, not its files: where
the kernel or image of a running release was replaced, reboot into the
replacement and check that it is the one running; then check that the
running kernel is that release and that neither driver is registered
(neither mtd_obmf nor obmf_memdev_host in /sys/bus/auxiliary/drivers,
where each is listed from its load, or from boot when built in). A
check that fails or cannot be made holds the connection. Unload one
that is loaded; boot a kernel or image without one that is built in or
does not unload, before either side is connected: a driver left loaded
or built in binds a channel with no load. Each MTD device takes its
channel's name and the lowest MTD device number free, and the kernel
can hand it to a storage consumer as it registers or when that
consumer starts later: by name or number
(mtdparts=, mtdoops.mtddev=, pstore_blk.blkdev=, ubi.mtd=), by block
device number or path, through an option given under a module alias,
or by a mount or block2mtd. Before mtd_obmf loads, check that no
channel name equals an mtd-id of mtdparts= or the text given to
mtdoops.mtddev= or pstore_blk.blkdev= (a number included), nor equals
or contains the name of one of the board's own flash MTD devices; that
a number or path given to these, or to ubi.mtd=, and a name given to
mtdoops.mtddev=, belongs to one of the board's own MTD devices added
before ours and never removed; and, wherever the pstore MTD back end
can run, that the effective pstore_blk.blkdev= (also one from
CONFIG_PSTORE_BLK_BLKDEV) names none of ours, also with no log device
attached: a device that back end matches while it has none attached,
and then cannot use (smaller than twice its kmsg_size, or with an
erase size below it), crashes the kernel when it is removed or the
back end unloads. These checks help; they do not cover every way a
kernel selects a storage device.

Device:

- create the gadget with the obmf function, make a channel and connect
  the gadget to the host::

	$ mkdir functions/obmf.usb0
	$ mkdir functions/obmf.usb0/memdev.1
	$ echo fru > functions/obmf.usb0/memdev.1/channel_name
	$ echo 8192 > functions/obmf.usb0/memdev.1/device_size

- load the MTD driver, mtd_obmf (CONFIG_MTD_OBMF); once the host
  enables a channel, a read-only MTD device named after the channel
  appears under the auxiliary device usb_f_obmf.memdev.I, itself under
  the gadget's device; the auxiliary device's attributes name and
  channel give the channel's name and number. Pick the auxiliary
  device by the gadget's UDC and the channel number, and again after
  each connect or channel switch: a directory picked before one can be
  another channel's, and mtdr and mtdw check the directory given, not
  the channel. Compare the MTD device with the image only through an
  open checked to be that device: when an MTD device goes, one
  registered after it can take its number, so an open of /dev/mtd0 made
  again later can reach another device. mtdr below takes the MTD
  device's directory under the auxiliary device, and only a name mtd and
  digits; it notes the directory's inode number, checks that /dev/mtdN
  is a character device, so that a FIFO or other file there cannot hold
  the open, opens it for reading, and checks that the open file is a
  character device with the device number in the directory's dev file
  and that the directory still has that inode number, before it runs
  the command on that open file. Any failed step stops it with a
  non-zero status. It assumes /dev managed as usual (devtmpfs, no one
  else making nodes there): the check before the open can race with a
  node replaced at that moment. cmp -n compares the first n bytes, the
  size of image.bin, measured and not empty::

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

  Then, with <udc> the gadget's UDC, whose gadget link in sysfs is the
  gadget's device: the first line takes the channel file of each of its
  auxiliary devices with channel 1, and the second goes on only with
  exactly one, takes that file's directory and the one MTD device under
  it, and compares::

	$ U=/sys/class/udc/<udc>/gadget
	$ set -- $(grep -lx 1 $U/usb_f_obmf.memdev.*/channel)
	$ [ $# -eq 1 ] && set -- "${1%/channel}"/mtd/mtd*[0-9] &&
	  [ $# -eq 1 ] && n=$(stat -c %s image.bin) && [ "$n" -gt 0 ] &&
	  mtdr "$1" cmp -n "$n" image.bin -

  It prints nothing and exits 0 only when the image matches: no channel
  1 device or more than one, or no MTD device under it, gives a non-zero
  status, a failed check prints "<path>: not opened as the device
  found", and cmp reports the first difference. Compare the image padded
  to the MTD device's size to check the whole device.

  Do not read it with a tool given the path /dev/mtd0, nor through the
  MTD core's nvmem view (CONFIG_NVMEM),
  /sys/bus/nvmem/devices/mtd0/nvmem, named after the same number.

  Find the MTD device under the auxiliary device, not by its name or
  number alone: with CONFIG_MTD_PARTITIONED_MASTER an MTD device held
  open when the channel goes offline stays listed, under the same name,
  until it is closed, and reads of it fail with ENODEV; the next time
  the channel is online a new one of the same name appears under a new
  auxiliary device, also when the host disables and enables the
  channel at once.

  A read the host has not answered when its 1 s runs out, or when the
  host disables the channel, still awaits its answer: until it comes,
  the host resets the channel, the read turns out not to have reached
  the host, the interface is reset or disabled, or the link goes, reads
  of the channel wait up to 1 s each and fail with EBUSY.

  What a channel reset from the host does depends on the register
  layout the function is built for (CONFIG_USB_F_OBMF_LAYOUT_1_0_0):

  - OBMF-ICP 1.0.0 (Y): the reset drops the Memory Read in flight, which
    is sent again at once, up to 5 times; the reader gets EIO only if
    each try of one Memory Read is dropped too, the bound counting again
    for the next one. The device stays across a reset that keeps the
    channel enabled: a reset is not a new image.
  - OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026) (N): the host enables or
    disables a channel only by applying its configuration, and a reset
    leaves the channel disabled. The reset ends the channel's MTD
    device: a read whose Memory Read is outstanding then, or that sends
    one after, fails with ENODEV (one that has taken its last answer
    still completes), and a new /dev/mtdN appears once the host enables
    the channel again (CHANNEL_ENABLE with APPLY_CONFIGURATION). An
    interface reset does the same.

Host:

- load an OBMF-ICP host driver that produces memory device channels
- write the image to the memory device's MTD device once the driver
  binds, only with mtdw, the checked writer the package's test guide
  defines beside mtdr (TESTING.md, "Memory device host"; in a snapshot,
  BRINGUP.md, "Memory device"), never with a tool given the path: pick
  the function device by the USB interface and the channel number, and
  again after each connect, bind or channel switch (a directory picked
  before one can be another channel's, and mtdr and mtdw check the
  directory given, not the channel); mtdw opens /dev/mtdN for reading
  and checks it, then opens it again for writing through
  /proc/self/fd/4, so that no file is created where the node has gone,
  and checks the write open the same way before writing the whole
  image, padded to the MTD device's size and measured first. Write with
  no other writer, whatever the configuration: the record of the bytes
  written is the device's, not a writer's, and a writer's close syncs
  the whole device, so two writers can mix their images, and either
  one's close commits a full stage whoever wrote it. With
  CONFIG_MTD_PARTITIONED_MASTER the read open keeps the device's number.
  Without it, a write open that reached a device that took the number
  between the opens is refused, but its close still syncs that device,
  which with no other writer commits nothing (only writes fill its
  record of the bytes written): add or remove no MTD device from the
  pick to the end of the write.
  The device's reads are answered busy until the first image is
  written.
