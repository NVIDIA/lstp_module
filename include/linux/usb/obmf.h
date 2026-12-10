/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * OBMF-ICP over USB: interface for function drivers
 *
 * The core binds the USB interface, discovers the channels through
 * channel 0 and creates one auxiliary device per channel that has a
 * driver. A function driver binds that device and talks to its channel
 * through the calls below.
 */

#ifndef __LINUX_USB_OBMF_H
#define __LINUX_USB_OBMF_H

#include <linux/auxiliary_bus.h>
#include <linux/bits.h>
#include <linux/build_bug.h>
#include <linux/ratelimit_types.h>
#include <linux/sizes.h>
#include <linux/stddef.h>
#include <linux/types.h>

/* OBMF-ICP 1.0.0, 5.15, Table 65: CHANNEL_TYPE */
#define OBMF_TYPE_CONFIG 0x00
#define OBMF_TYPE_MMIO 0x01
#define OBMF_TYPE_GPIO 0x02
#define OBMF_TYPE_SERIAL 0x03
#define OBMF_TYPE_I2C_CONTROLLER 0x04
#define OBMF_TYPE_I2C_TARGET 0x05
#define OBMF_TYPE_I3C 0x06
#define OBMF_TYPE_IPMI 0x07
#define OBMF_TYPE_SPI 0x08
#define OBMF_TYPE_IO 0x09
#define OBMF_TYPE_MEMDEV 0x0a
#define OBMF_TYPE_TPM 0x0b
#define OBMF_TYPE_RTC 0x0c

/* OBMF-ICP 1.0.0, 5.15, Table 65: DEVICE_ROLE */
#define OBMF_ROLE_PRODUCER 0
#define OBMF_ROLE_CONSUMER 1
#define OBMF_ROLE_SYMMETRIC 2

/* OBMF-ICP 1.0.0, 5.2, Table 4: generic header status codes */
#define OBMF_STATUS_SUCCESS 0x00
#define OBMF_STATUS_INVALID 0x01
#define OBMF_STATUS_TIMEOUT 0x02
#define OBMF_STATUS_BUSY 0x03
#define OBMF_STATUS_PERMANENT_ERROR 0x04
#define OBMF_STATUS_UNKNOWN_CHANNEL 0x05
#define OBMF_STATUS_SIZE_UNSUPPORTED 0x06

/* OBMF-ICP 1.0.0, 5.6, Table 25: I2C controller status codes */
#define OBMF_STATUS_I2C_TIMEOUT 0x40
#define OBMF_STATUS_I2C_ARB_LOST 0x41
#define OBMF_STATUS_I2C_BUS_BUSY 0x42
#define OBMF_STATUS_I2C_NACK 0x43

/* OBMF-ICP 1.0.0, 5.5, Table 21: serial status codes */
#define OBMF_STATUS_SERIAL_LINE_TIMEOUT 0x40

/* OBMF-ICP 1.0.0, 5.4, Table 17: GPIO status codes */
#define OBMF_STATUS_GPIO_INDEX_UNSUPPORTED 0x40
#define OBMF_STATUS_GPIO_IRQ_UNSUPPORTED 0x41
#define OBMF_STATUS_GPIO_INVALID_OPERATION 0x42
/*
 * OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026), Issue 2: "The operation failed for at
 * least one of the requested GPIOs."
 */
#define OBMF_STATUS_GPIO_FAILED 0x43

/* OBMF-ICP 1.0.0, 5.8, Table 34: I3C controller status codes */
#define OBMF_STATUS_I3C_TIMEOUT 0x40
#define OBMF_STATUS_I3C_ARB_LOST 0x41
#define OBMF_STATUS_I3C_BUS_BUSY 0x42
#define OBMF_STATUS_I3C_NACK 0x43
#define OBMF_STATUS_I3C_BUS_FAULT 0x44
#define OBMF_STATUS_I3C_PARITY 0x45
#define OBMF_STATUS_I3C_BAD_CCC_REPLY 0x46

/* OBMF-ICP 1.0.0, 5.11, Table 54: I/O status codes */
#define OBMF_STATUS_IO_OUT_OF_RANGE 0x40
#define OBMF_STATUS_IO_ACCESS_DENIED 0x41

/* OBMF-ICP 1.0.0, 5.12, Table 60: memory device status codes */
#define OBMF_STATUS_MEMDEV_ACCESS_DENIED 0x40
#define OBMF_STATUS_MEMDEV_SIZE_UNSUPPORTED 0x41
#define OBMF_STATUS_MEMDEV_ERASE_MISALIGNED 0x42
#define OBMF_STATUS_MEMDEV_WRITE_PROTECTED 0x43

/* OBMF-ICP 1.0.0, 5.15, Table 65: CHANNEL_STATUS */
#define OBMF_CH_STATUS_HEALTH GENMASK(3, 0)
#define OBMF_CH_STATUS_RESET_DONE BIT(4)
#define OBMF_CH_STATUS_CONFIG_VALID BIT(5)
#define OBMF_CH_STATUS_LOCKED BIT(6)
#define OBMF_CH_STATUS_ERROR BIT(7)

/* OBMF-ICP 1.0.0, 5.15, Table 65: CHANNEL_CONTROL */
#define OBMF_CH_CONTROL_ENABLE BIT(0)
#define OBMF_CH_CONTROL_RESET BIT(1)
#define OBMF_CH_CONTROL_APPLY BIT(2)
#define OBMF_CH_CONTROL_LOCK_REQ BIT(3)
#define OBMF_CH_CONTROL_CLEAR_ERROR BIT(4)

/*
 * The register layout of channel 0 and of the channel header, for both
 * ends of the link: OBMF-ICP 1.0.0 Errata 1 (3 Dec 2026), Issue 6 (Table 64)
 * and Issue 7 (Table 65). The fields before CONFIG_STATUS and before
 * CHANNEL_STATUS keep their places (struct obmf_ch0_prefix, struct
 * obmf_ch_prefix); a reserved byte follows each, so that the 2-byte
 * registers start at even offsets, and those from there on move. The
 * version does not tell the layouts apart. A build for the layout before
 * the errata includes <linux/usb/obmf-v100.h> first, which sets each
 * value below to its 1.0.0 one.
 */
/* the reserved byte at 0x27, after NUM_OF_CHANNELS */
#ifndef OBMF_CH0_RESERVED_LEN
#define OBMF_CH0_RESERVED_LEN 1
#endif
#ifndef OBMF_CH0_CONFIG_STATUS
#define OBMF_CH0_CONFIG_STATUS 0x28
#endif
#ifndef OBMF_CH0_CONFIG_STATUS_LEN
#define OBMF_CH0_CONFIG_STATUS_LEN 2
#endif
#ifndef OBMF_CH0_CONFIG_CONTROL
#define OBMF_CH0_CONFIG_CONTROL 0x2a
#endif
#ifndef OBMF_CH0_CONFIG_CONTROL_LEN
#define OBMF_CH0_CONFIG_CONTROL_LEN 2
#endif
#ifndef OBMF_CH0_VENDOR_CONFIG
#define OBMF_CH0_VENDOR_CONFIG 0x2c
#endif
/* CHANNEL_OFFSET of channel N at OBMF_CH0_TABLE + 4 * (N - 1) */
#ifndef OBMF_CH0_TABLE
#define OBMF_CH0_TABLE 0x30
#endif

/* the reserved byte at 0x13, after DEVICE_ROLE */
#ifndef OBMF_CH_PREFIX_RESERVED_LEN
#define OBMF_CH_PREFIX_RESERVED_LEN 1
#endif
#ifndef OBMF_CH_STATUS
#define OBMF_CH_STATUS 0x14
#endif
#ifndef OBMF_CH_STATUS_LEN
#define OBMF_CH_STATUS_LEN 2
#endif
#ifndef OBMF_CH_CONTROL
#define OBMF_CH_CONTROL 0x16
#endif
#ifndef OBMF_CH_CONTROL_LEN
#define OBMF_CH_CONTROL_LEN 2
#endif
#ifndef OBMF_CH_SPECIFIC_STATUS
#define OBMF_CH_SPECIFIC_STATUS 0x18
#endif
#ifndef OBMF_CH_SPECIFIC_CONTROL
#define OBMF_CH_SPECIFIC_CONTROL 0x19
#endif
#ifndef OBMF_CH_MAX_REQUEST
#define OBMF_CH_MAX_REQUEST 0x1a
#endif
#ifndef OBMF_CH_MAX_RESPONSE
#define OBMF_CH_MAX_RESPONSE 0x1c
#endif
#ifndef OBMF_CH_RESERVED
#define OBMF_CH_RESERVED 0x1e
#endif
#ifndef OBMF_CH_RESERVED_LEN
#define OBMF_CH_RESERVED_LEN 2
#endif
#ifndef OBMF_CH_CONFIG_SIZE
#define OBMF_CH_CONFIG_SIZE 0x20
#endif
/* CONFIGURATION_DATA: the header's length */
#ifndef OBMF_CH_HDR_LEN
#define OBMF_CH_HDR_LEN 0x24
#endif

/*
 * What a payload limit (MAX_REQUEST_PAYLOAD_SIZE, MAX_RESPONSE_PAYLOAD_SIZE)
 * counts beyond the payload: "The 4-byte OBMF-ICP Message header (Table 3)
 * is not included" (Errata 1, Issue 7)
 */
#ifndef OBMF_LIMIT_HDR
#define OBMF_LIMIT_HDR 0
#endif

/* Errata 1 (3 Dec 2026), Issue 6: CONFIG_STATUS */
#define OBMF_CH0_STATUS_LOCK_SUPPORTED BIT(0)
#define OBMF_CH0_STATUS_MANUF_LOCKED BIT(1)
#define OBMF_CH0_STATUS_RUNTIME_SUPPORTED BIT(2)
#define OBMF_CH0_STATUS_MANUF_VALID BIT(3)
#define OBMF_CH0_STATUS_RUNTIME_APPLIED BIT(4)
#define OBMF_CH0_STATUS_CONFIG_VALID BIT(5)
#define OBMF_CH0_STATUS_LOCKED BIT(6)

/* Errata 1 (3 Dec 2026), Issue 6: CONFIG_CONTROL */
#define OBMF_CH0_CONTROL_RUNTIME_DISABLE BIT(0)
#define OBMF_CH0_CONTROL_PERSIST_ON_APPLY BIT(1)
#define OBMF_CH0_CONTROL_APPLY BIT(2)
#define OBMF_CH0_CONTROL_LOCK_REQ BIT(3)
#define OBMF_CH0_CONTROL_LOCK_COMMIT BIT(4)

/* Errata 1, Issue 7: the bits CHANNEL_STATUS and CHANNEL_CONTROL gain */
#define OBMF_CH_STATUS_RUNTIME_SUPPORTED BIT(8)
#define OBMF_CH_STATUS_ENABLED BIT(9)
#define OBMF_CH_CONTROL_RUNTIME_DISABLE BIT(5)

/* Each field ends where the next begins, in either layout */
static_assert(OBMF_CH0_CONFIG_STATUS + OBMF_CH0_CONFIG_STATUS_LEN ==
	      OBMF_CH0_CONFIG_CONTROL);
static_assert(OBMF_CH0_CONFIG_CONTROL + OBMF_CH0_CONFIG_CONTROL_LEN ==
	      OBMF_CH0_VENDOR_CONFIG);
static_assert(OBMF_CH0_VENDOR_CONFIG + 4 == OBMF_CH0_TABLE);
static_assert(OBMF_CH_STATUS + OBMF_CH_STATUS_LEN == OBMF_CH_CONTROL);
static_assert(OBMF_CH_CONTROL + OBMF_CH_CONTROL_LEN == OBMF_CH_SPECIFIC_STATUS);
static_assert(OBMF_CH_SPECIFIC_STATUS + 1 == OBMF_CH_SPECIFIC_CONTROL);
static_assert(OBMF_CH_SPECIFIC_CONTROL + 1 == OBMF_CH_MAX_REQUEST);
static_assert(OBMF_CH_MAX_REQUEST + 2 == OBMF_CH_MAX_RESPONSE);
static_assert(OBMF_CH_MAX_RESPONSE + 2 == OBMF_CH_RESERVED);
static_assert(OBMF_CH_RESERVED + OBMF_CH_RESERVED_LEN == OBMF_CH_CONFIG_SIZE);
static_assert(OBMF_CH_CONFIG_SIZE + 4 == OBMF_CH_HDR_LEN);

/*
 * The message header and the USB interface, for both ends of the link
 */

/* OBMF-ICP 1.0.0, 5.1, Table 3: message header */
struct obmf_hdr {
	u8 channel;
	u8 status;
	__le16 size;
} __packed;
static_assert(sizeof(struct obmf_hdr) == 4);

#define OBMF_HDR_LEN sizeof(struct obmf_hdr)
#define OBMF_HDR_STATUS GENMASK(6, 0)
#define OBMF_HDR_RQRESP BIT(7)

/* OBMF-ICP over USB 1.0, 5.1: the interface's subclass and protocol */
#define OBMF_USB_SUBCLASS 0x09
#define OBMF_USB_PROTOCOL 0x01

/* OBMF-ICP over USB 1.0, 5.2: the functional descriptor */
#define OBMF_USB_FUNCTIONAL 0x01
#define OBMF_USB_VERSION 0x0100

struct obmf_usb_func_desc {
	u8 length;
	u8 descriptor_type;
	u8 descriptor_subtype;
	u8 multimessage_support;
	__le16 max_wr_transfer_size;
	__le16 max_rd_transfer_size;
	__le16 max_wr_interrupt_size;
	__le16 max_rd_interrupt_size;
	__le16 bcd_obmf_version;
} __packed;
static_assert(sizeof(struct obmf_usb_func_desc) == 14);

/*
 * The messages and registers of channel 0 and of the memory device
 * channel, for both ends of the link
 */

/* OBMF-ICP 1.0.0, 5.3, Table 5: payload byte 0, the transaction */
#define OBMF_MMIO_SHORT_READ 0
#define OBMF_MMIO_SHORT_WRITE 1
#define OBMF_MMIO_LONG_READ 2
#define OBMF_MMIO_LONG_WRITE 3
#define OBMF_MMIO_TRANSACTION GENMASK(2, 0)
/* OBMF-ICP 1.0.0, 5.3, Table 5: the transaction and a reserved byte */
#define OBMF_MMIO_HEAD_LEN 2

/* OBMF-ICP 1.0.0, 5.3, Tables 5 and 8: the bytes after the transaction */
struct obmf_mmio_short_read_req {
	u8 reserved;
	__le32 address;
	__le16 read_length;
} __packed;
static_assert(sizeof(struct obmf_mmio_short_read_req) == 7);

/* OBMF-ICP 1.0.0, 5.3, Tables 5 and 10 */
struct obmf_mmio_short_write_req {
	u8 reserved;
	__le32 address;
	u8 data[];
} __packed;
static_assert(sizeof(struct obmf_mmio_short_write_req) == 5);

/* OBMF-ICP 1.0.0, 5.3, Tables 5 and 12 */
struct obmf_mmio_long_read_req {
	u8 reserved;
	__le64 address;
	__le16 read_length;
} __packed;
static_assert(sizeof(struct obmf_mmio_long_read_req) == 11);

/* OBMF-ICP 1.0.0, 5.3, Tables 5 and 14 */
struct obmf_mmio_long_write_req {
	u8 reserved;
	__le64 address;
	u8 data[];
} __packed;
static_assert(sizeof(struct obmf_mmio_long_write_req) == 9);

/* OBMF-ICP 1.0.0, 5.15.1, Table 66: an MMIO channel's specific status */
#define OBMF_MMIO_WINDOW_READY BIT(0)
#define OBMF_MMIO_ACCESS_ERROR BIT(1)
#define OBMF_MMIO_WINDOW_SIZE_ERROR BIT(2)

/* OBMF-ICP 1.0.0, 5.15.2, Table 75: an MMIO channel's configuration */
struct obmf_mmio_cfg {
	__le16 max_mmio_read_size;
	__le16 max_mmio_write_size;
	__le32 mmio_window_base_address;
	__le32 mmio_window_size;
} __packed;
static_assert(sizeof(struct obmf_mmio_cfg) == 12);

/* OBMF-ICP 1.0.0, 5.15, Table 64: up to NUM_OF_CHANNELS, in either layout */
struct obmf_ch0_prefix {
	u8 version_minor_bcd;
	u8 version_major_bcd;
	__le16 vendor_id;
	__le16 device_id;
	u8 device_name[32];
	u8 num_of_channels;
} __packed;
static_assert(sizeof(struct obmf_ch0_prefix) + OBMF_CH0_RESERVED_LEN ==
	      OBMF_CH0_CONFIG_STATUS);

/* OBMF-ICP 1.0.0, 5.15, Table 65: up to DEVICE_ROLE, in either layout */
struct obmf_ch_prefix {
	u8 channel_type;
	u8 channel_number;
	u8 channel_name[16];
	u8 device_role;
} __packed;
static_assert(sizeof(struct obmf_ch_prefix) + OBMF_CH_PREFIX_RESERVED_LEN ==
	      OBMF_CH_STATUS);

/* OBMF-ICP 1.0.0, 5.12.1, Table 61: Command, bits [7:2] reserved */
#define OBMF_MEMDEV_CMD GENMASK(1, 0)
#define OBMF_MEMDEV_READ 0
#define OBMF_MEMDEV_WRITE 1
#define OBMF_MEMDEV_ERASE 2

/* OBMF-ICP 1.0.0, 5.12.1, Table 61: the bytes after the Command */
struct obmf_memdev_req {
	__le32 address;
	__le16 data_size;
	u8 data[];
} __packed;
static_assert(sizeof(struct obmf_memdev_req) == 6);

/* OBMF-ICP 1.0.0, 5.15.2, Table 87: CAPABILITIES */
#define OBMF_MEMDEV_CAP_WRITEABLE BIT(0)
#define OBMF_MEMDEV_CAP_NO_ERASE BIT(1)

/* OBMF-ICP 1.0.0, 5.15.2, Table 87 */
struct obmf_memdev_cfg {
	__le32 capabilities;
	__le32 device_size;
	__le16 erase_size;
	__le16 max_read_size;
	__le16 max_write_size;
	__le16 reserved;
} __packed;
static_assert(sizeof(struct obmf_memdev_cfg) == 16);

/* The largest memory device image either end of the link keeps */
#define OBMF_MEMDEV_MAX_SIZE SZ_1M

/**
 * struct f_obmf_memdev - a memory device of the USB gadget function obmf
 * @adev: the auxiliary device "usb_f_obmf.memdev.<id>", <id> a number of
 *	its own, with the attributes "name" and "channel"; it exists while
 *	the host has the channel enabled
 * @name: CHANNEL_NAME, empty for none
 * @size: DEVICE_SIZE in bytes
 * @erase_size: ERASE_SIZE in bytes
 * @capabilities: CAPABILITIES (OBMF-ICP 1.0.0, 5.15.2, Table 87)
 * @max_read_size: MAX_READ_SIZE, the most one read on the wire carries
 *
 * The function reads the memory from the host for the driver bound to
 * @adev, with f_obmf_memdev_read(), from that driver's probe to the end
 * of its remove.
 */
struct f_obmf_memdev {
	struct auxiliary_device adev;
	char name[16];
	u32 size;
	u32 erase_size;
	u32 capabilities;
	u32 max_read_size;
};

int f_obmf_memdev_read(struct f_obmf_memdev *md, u32 offset, void *buf,
		       size_t len);

/* OBMF-ICP 1.0.0, 5.4.1, Table 18: GPIO commands and entries */
#define OBMF_GPIO_GET_VALUES 0
#define OBMF_GPIO_SET_VALUES 1
#define OBMF_GPIO_SET_INTERRUPT_CONFIG 3
#define OBMF_GPIO_INTERRUPT_NOTIFY 4
#define OBMF_GPIO_INTERRUPT_NOTIFY_DATAGRAM 5
#define OBMF_GPIO_INDEX GENMASK(11, 0)
#define OBMF_GPIO_DATA GENMASK(15, 12)

/* OBMF-ICP 1.0.0, 5.4.1, Table 18: the data of Set Interrupt Config */
#define OBMF_GPIO_IRQ_DISABLE 0
#define OBMF_GPIO_IRQ_LEVEL_LOW 1
#define OBMF_GPIO_IRQ_LEVEL_HIGH 2
#define OBMF_GPIO_IRQ_RISING 3
#define OBMF_GPIO_IRQ_FALLING 4
#define OBMF_GPIO_IRQ_BOTH 5

/* OBMF-ICP 1.0.0, 5.15.2, Table 76: GPIO_COUNT, then the entries */
#define OBMF_GPIO_COUNT_LEN 2
#define OBMF_GPIO_LINES 4096

/*
 * OBMF-ICP 1.0.0, 5.15.2, Table 77: the 2-byte fields from 0x27.
 * Errata 1 (3 Dec 2026), Issue 2 puts a reserved byte at 0x27, so that they
 * start at even offsets, and leaves the entry 0x32 bytes long. Only the host
 * reads the entries, so their shape follows the host's layout option alone,
 * which the function drivers see as well; a kernel built with the gadget
 * function and without this driver gets the Errata 1 shape, which it
 * does not use.
 */
#if IS_ENABLED(CONFIG_USB_OBMF_LAYOUT_1_0_0)
#define OBMF_GPIO_ALIGN_LEN 0
#else
#define OBMF_GPIO_ALIGN_LEN 1
#endif

/* OBMF-ICP 1.0.0, 5.15.2, Table 77 after the index */
struct obmf_gpio_line_cfg {
	u8 name[32];
	u8 direction;
	u8 default_output;
	u8 drive;
	u8 persist;
	u8 bias;
#if OBMF_GPIO_ALIGN_LEN
	u8 reserved;
#endif
	__le16 bias_strength;
	__le16 drive_strength;
	__le16 slew_rate;
	__le16 debounce;
} __packed;

/* OBMF-ICP 1.0.0, 5.15.2, Table 77 */
struct obmf_gpio_cfg_entry {
	__le16 index;
	struct obmf_gpio_line_cfg line;
	u8 reserved[3 - OBMF_GPIO_ALIGN_LEN];
} __packed;
static_assert(offsetof(struct obmf_gpio_cfg_entry, line.bias_strength) ==
	      0x27 + OBMF_GPIO_ALIGN_LEN);
static_assert(sizeof(struct obmf_gpio_cfg_entry) == 0x32);

/* OBMF-ICP 1.0.0, 5.15.2, Table 84 */
struct obmf_spi_cfg {
	__le32 supported_flags;
	__le32 flags;
	u8 num_devices;
	u8 reserved[3];
	__le32 rd_max_speed_hz;
	__le32 wr_max_speed_hz;
} __packed;

#define OBMF_DEFAULT_TIMEOUT_MS 1000
#define OBMF_MAX_TIMEOUT_MS 10000

struct obmf_channel;

/**
 * struct obmf_channel_quirks - what the device does on a channel beyond
 *	its configuration, for the function driver to adapt to
 * @gpio_per_get: GPIO lines one Get Values can carry, 0 if none fits
 * @gpio_per_set: GPIO lines one Set Values can carry, 0 if none fits
 * @i2c_dev_retries: the device retries a lost I2C arbitration itself
 */
struct obmf_channel_quirks {
	u16 gpio_per_get;
	u16 gpio_per_set;
	bool i2c_dev_retries;
};

/**
 * struct obmf_channel_info - one discovered channel, read only
 * @number: channel number on the wire, 1 to 255
 * @type: CHANNEL_TYPE
 * @role: DEVICE_ROLE
 * @name: CHANNEL_NAME as a string, empty if the device gave none
 * @max_req: largest request payload the host sends, command byte included
 * @max_resp: largest response payload to the host's requests, echo byte
 *	included
 * @max_answer: largest answer payload the host sends to a device
 *	request, echo byte included: the response limit, cut to what the
 *	host can send unless the device's limits are kept as read
 * @specific_status: CHANNEL_SPECIFIC_STATUS as read at discovery, which
 *	can precede the binding of the function driver by any time; what a
 *	wire protocol without channel registers sets in its place
 * @config: the channel's configuration data
 * @config_len: length of @config
 * @quirks: the device's behaviour on the channel
 */
struct obmf_channel_info {
	u8 number;
	u8 type;
	u8 role;
	u8 specific_status;
	char name[17];
	size_t max_req;
	size_t max_resp;
	size_t max_answer;
	const u8 *config;
	size_t config_len;
	struct obmf_channel_quirks quirks;
};

/**
 * struct obmf_fdev - function device, one per channel with a driver
 * @adev: the auxiliary device
 * @info: the channel, valid while the device exists
 * @ch: core private
 */
struct obmf_fdev {
	struct auxiliary_device adev;
	const struct obmf_channel_info *info;
	struct obmf_channel *ch;
};

#define to_obmf_fdev(_adev) container_of(_adev, struct obmf_fdev, adev)

/**
 * struct obmf_dreq - a request the device sent
 * @cmd: payload byte 0
 * @answer_due: the device waits for a response
 * @data: payload after byte 0
 * @len: length of @data
 */
struct obmf_dreq {
	u8 cmd;
	bool answer_due;
	const u8 *data;
	size_t len;
};

/**
 * struct obmf_fdev_ops - device requests for a published driver
 * @device_request: called in process context, one at a time per channel.
 *	Return 0 when answered (or not due), -EINPROGRESS to keep @dreq and
 *	answer later with obmf_respond() or obmf_dreq_drop(), or an error
 *	for the core to send the default answer. A return of 0 that left
 *	a due answer unsent gets the default answer too, with a warning.
 * @failed: optional; called once in process context after a transport
 *	error stopped the device. It can run while the function device is
 *	being removed, until the action devm_obmf_publish() added has run.
 *	Every request fails from then on; obmf_fdev_errno() gives its errno.
 *	It runs under the lock that delivers @device_request: it may sleep
 *	and call obmf_request(), obmf_respond() and obmf_dreq_drop(), but
 *	must not unbind its device, publish, or wait for a @device_request
 *	call to return.
 * @channel_reset: optional; writes the CHANNEL_RESET of a memory device
 *	channel the device consumes, which the core resets alone after an
 *	answer it could not send: called by that reset in place of the
 *	core's own write, which clears CHANNEL_ENABLE, in process context
 *	with no lock of the core held. It calls obmf_fdev_reset() once,
 *	under the driver's lock that orders its switches of the channel,
 *	with CHANNEL_ENABLE as the driver holds it, and returns its result;
 *	the core then waits for CHANNEL_RESET_DONE. Where
 *	obmf_fdev_reset_keeps_enable() is false, obmf_fdev_reset() waits
 *	for it itself, and a driver that keeps the channel on switches it
 *	on again with obmf_fdev_switch() after a reset whose write was
 *	sent, under the same lock. The reset drops every
 *	request on the channel the device had not had answered; the requests
 *	the driver kept are ended, and obmf_respond() on one sends nothing.
 *	The unbind waits for a call in progress, so the operation must not
 *	unbind its device or wait for a party that does.
 */
struct obmf_fdev_ops {
	int (*device_request)(struct obmf_fdev *fdev, struct obmf_dreq *dreq);
	void (*failed)(struct obmf_fdev *fdev);
	int (*channel_reset)(struct obmf_fdev *fdev);
};

int obmf_request(struct obmf_fdev *fdev, u8 cmd, const void *req,
		 size_t req_len, void *resp, size_t resp_cap, size_t *resp_len,
		 unsigned int timeout_ms);
int obmf_request_owed(struct obmf_fdev *fdev, u8 cmd, void *resp,
		      size_t resp_cap, size_t *resp_len,
		      unsigned int timeout_ms);
int obmf_request_status(struct obmf_fdev *fdev, u8 cmd, const void *req,
			size_t req_len, void *resp, size_t resp_cap,
			size_t *resp_len, unsigned int timeout_ms, u8 *status);
int obmf_respond(struct obmf_fdev *fdev, struct obmf_dreq *dreq, u8 status,
		 const void *data, size_t len);
void obmf_dreq_drop(struct obmf_fdev *fdev, struct obmf_dreq *dreq);

int devm_obmf_enable(struct obmf_fdev *fdev);
int devm_obmf_publish(struct obmf_fdev *fdev, const struct obmf_fdev_ops *ops);
int obmf_fdev_switch(struct obmf_fdev *fdev, bool on);
int obmf_fdev_reset(struct obmf_fdev *fdev, bool on, bool *sent);
bool obmf_fdev_reset_keeps_enable(struct obmf_fdev *fdev);
bool obmf_fdev_switched_on(struct obmf_fdev *fdev);
void obmf_fdev_flush(struct obmf_fdev *fdev);

int obmf_ch_status_read(struct obmf_fdev *fdev, u8 *status, u8 *specific);
int obmf_ch_specific_read(struct obmf_fdev *fdev, u8 *status, u8 *control);
int obmf_ch_control_update(struct obmf_fdev *fdev, u8 specific_mask,
			   u8 specific_val);

void obmf_fdev_label(struct obmf_fdev *fdev, char *buf, size_t size);
void obmf_fdev_protocol_error(struct obmf_fdev *fdev);
void obmf_fdev_bad_request(struct obmf_fdev *fdev, size_t len);
int obmf_fdev_errno(struct obmf_fdev *fdev);

/*
 * What the core counts and logs; the names are in obmf-bus.c. A function
 * driver reports only the events from OBMF_EV_FDEV_FIRST on.
 */
enum obmf_event {
	OBMF_EV_FATAL,
	OBMF_EV_IN_STALL,
	OBMF_EV_OUT_STALL,
	OBMF_EV_IN_CLEAR_HALT,
	OBMF_EV_OUT_CLEAR_HALT,
	OBMF_EV_IN_OVERFLOW,
	OBMF_EV_NO_RESPONSE,
	OBMF_EV_DEVICE_ERROR,
	OBMF_EV_BAD_RESPONSE,
	OBMF_EV_RX_SHORT,
	OBMF_EV_RX_OVERSIZE,
	OBMF_EV_RX_TRAILING,
	OBMF_EV_RX_NO_CHANNEL,
	OBMF_EV_BAD_DREQ,
	OBMF_EV_ANSWER_NOT_SENT,
	OBMF_EV_CH_HEALTH,
	OBMF_EV_QUEUE_FULL,
	OBMF_EV_DREQ_TOO_LARGE,
	OBMF_EV_CH_HELD,
	OBMF_EV_CH_RESET,
	OBMF_EV_CH_RESET_FAILED,
	OBMF_EV_MMIO_NO_HEAD,
	OBMF_EV_EARLY_UNANSWERED,
	OBMF_EV_NOTIFY_RESPONSE,
	OBMF_EV_NOTIFY_UNEXPECTED,
	OBMF_EV_FDEV_FIRST,
	OBMF_EV_TX_DROPPED = OBMF_EV_FDEV_FIRST,
	OBMF_EV_GPIO_SET,
	OBMF_EV_GPIO_IRQ,
	OBMF_EV_GPIO_IRQ_UNUSED,
	OBMF_EV_MEMDEV_REFUSED,
	OBMF_EV_MEMDEV_NOT_READY,
	OBMF_EV_SWITCH_FAILED,
	OBMF_EV_MEMDEV_NO_IMAGE,
	OBMF_EV_I2C_SCL_HELD,
	OBMF_EV_I2C_DEVICE_RECOVERS,
	OBMF_EV_I2C_RECOVERED,
	OBMF_EV_I2C_RECOVERY_FAILED,
	OBMF_EV_I2C_RECOVERY_NO_RESULT,
	OBMF_EV_MMIO_DISC_NOT_READY,
	OBMF_EV_MMIO_DISC_SIZE_ERROR,
	OBMF_EV_MMIO_PARTIAL,
	OBMF_EV_MMIO_DEVICE_WRITE,
	OBMF_EV_MMIO_DEVICE_REFUSED,
	OBMF_EV_NR,
};

void __obmf_fdev_report(struct obmf_fdev *fdev, enum obmf_event ev, long a,
			long b, struct ratelimit_state *rs, const char *func);
void obmf_fdev_count(struct obmf_fdev *fdev, enum obmf_event ev);

/*
 * Counts @ev, then logs it on @fdev: at most DEFAULT_RATELIMIT_BURST
 * lines per DEFAULT_RATELIMIT_INTERVAL from this call site, for all
 * devices. @a and @b are the event's values. Any context.
 */
#define obmf_fdev_report(fdev, ev, a, b)                                       \
	do {                                                                   \
		static DEFINE_RATELIMIT_STATE(_rs, DEFAULT_RATELIMIT_INTERVAL, \
					      DEFAULT_RATELIMIT_BURST);        \
									       \
		__obmf_fdev_report(fdev, ev, a, b, &_rs, __func__);            \
	} while (0)

#if IS_ENABLED(CONFIG_OBMF_KUNIT_TEST)
struct tty_struct;

void obmf_tty_kunit_counts(struct tty_struct *tty, unsigned long *dropped,
			   unsigned long *stalls);
struct mtd_info;
struct kunit;

struct mtd_info *obmf_memdev_host_kunit_mtd(struct obmf_fdev *fdev);
size_t obmf_memdev_host_kunit_served(struct obmf_fdev *fdev, void *buf,
				     size_t len);
bool obmf_memdev_host_kunit_committing(struct obmf_fdev *fdev);
void obmf_memdev_host_kunit_flush(struct obmf_fdev *fdev);
bool obmf_memdev_host_kunit_restore_pending(struct obmf_fdev *fdev);
void obmf_memdev_host_kunit_register_fails(struct kunit *test);
void obmf_memdev_host_kunit_image_wait(struct kunit *test);

struct file;
struct obmf_mmio_file;

struct obmf_mmio_file *obmf_mmio_kunit_open(struct obmf_fdev *fdev);
void obmf_mmio_kunit_close(struct obmf_mmio_file *mf);
ssize_t obmf_mmio_kunit_rw(struct obmf_mmio_file *mf, bool write, void *buf,
			   size_t len, loff_t *pos);
int obmf_mmio_kunit_flush(struct obmf_mmio_file *mf);
bool obmf_mmio_kunit_window(struct obmf_fdev *fdev, u32 *base, u32 *size,
			    size_t *read_chunk, size_t *write_chunk,
			    umode_t *mode);
bool obmf_mmio_kunit_long_chunks(struct obmf_fdev *fdev, size_t *read_chunk,
				 size_t *write_chunk);
void obmf_mmio_kunit_stop_after(struct kunit *test, int n);
void obmf_mmio_kunit_alloc_fails(struct kunit *test);
void obmf_mmio_kunit_register_fails(struct kunit *test);
void obmf_mmio_kunit_publish_fails(struct kunit *test);
struct obmf_mmio_file *obmf_mmio_kunit_early_file(void);
struct device *obmf_mmio_kunit_dev(struct obmf_fdev *fdev);
struct file *obmf_mmio_kunit_file(struct obmf_fdev *fdev);
void obmf_mmio_kunit_fput(struct file *file);
void obmf_mmio_kunit_on_gone(struct kunit *test, void (*fn)(void *arg),
			     void *arg);
#endif

#endif /* __LINUX_USB_OBMF_H */
