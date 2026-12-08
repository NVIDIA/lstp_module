/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * OBMF-ICP over USB: the register layout before OBMF-ICP 1.0.0 Errata 1
 *
 * Errata 1 (3 Dec 2026) moves the registers of channel 0 from CONFIG_STATUS on
 * and those of each channel header from CHANNEL_STATUS on, and supersedes the
 * layout of OBMF-ICP 1.0.0, 5.15, Tables 64 and 65. A device reports the
 * same version in either layout, so a driver is built for one. A driver
 * built for this one includes this file before <linux/usb/obmf.h>, whose
 * values it replaces; it goes away, with the options that include it,
 * once no device of this layout is in use.
 */

#ifndef __LINUX_USB_OBMF_V100_H
#define __LINUX_USB_OBMF_V100_H

#ifdef __LINUX_USB_OBMF_H
#error "<linux/usb/obmf-v100.h> must come before <linux/usb/obmf.h>"
#endif

/*
 * OBMF-ICP 1.0.0, 5.15, Table 64. It has no reserved byte before
 * CONFIG_STATUS and no CONFIG_CONTROL (its global commit is a bit of
 * CONFIG_STATUS): both 0 bytes long, where the next field begins.
 */
#define OBMF_CH0_RESERVED_LEN 0
#define OBMF_CH0_CONFIG_STATUS 0x27
#define OBMF_CH0_CONFIG_STATUS_LEN 1
#define OBMF_CH0_CONFIG_CONTROL 0x28
#define OBMF_CH0_CONFIG_CONTROL_LEN 0
#define OBMF_CH0_VENDOR_CONFIG 0x28
#define OBMF_CH0_TABLE 0x2c

/*
 * OBMF-ICP 1.0.0, 5.15, Table 65. It has no reserved byte before
 * CHANNEL_STATUS.
 */
#define OBMF_CH_PREFIX_RESERVED_LEN 0
#define OBMF_CH_STATUS 0x13
#define OBMF_CH_STATUS_LEN 1
#define OBMF_CH_CONTROL 0x14
#define OBMF_CH_CONTROL_LEN 1
#define OBMF_CH_SPECIFIC_STATUS 0x15
#define OBMF_CH_SPECIFIC_CONTROL 0x16
#define OBMF_CH_MAX_REQUEST 0x17
#define OBMF_CH_MAX_RESPONSE 0x19
#define OBMF_CH_RESERVED 0x1b
#define OBMF_CH_RESERVED_LEN 1
#define OBMF_CH_CONFIG_SIZE 0x1c
#define OBMF_CH_HDR_LEN 0x20

/*
 * The text does not say whether a payload limit counts the message
 * header: a device of this layout is taken to count it
 */
#define OBMF_LIMIT_HDR OBMF_HDR_LEN

#endif /* __LINUX_USB_OBMF_V100_H */
