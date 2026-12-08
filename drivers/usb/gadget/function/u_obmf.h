/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * u_obmf.h: options and channel state of the OBMF-ICP function
 */

#ifndef U_OBMF_H
#define U_OBMF_H

#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/usb/composite.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

struct auxiliary_device;
struct dentry;
struct device;
struct f_obmf;
struct f_obmf_ch_type;

/* Channel numbers 1 to 16 */
#define F_OBMF_MAX_CHANNELS 16

/* The largest CONFIGURATION_DATA of a channel type */
#define F_OBMF_MAX_CFG_SIZE 16

/**
 * struct f_obmf_ch_stats - what a channel counts
 * @tx_requests: requests the UDC took
 * @rx_answers: answers matched to a request
 * @timeouts: requests the host did not answer in time
 * @rx_late: answers with no request waiting, dropped
 * @status_errors: answers with a status other than success or busy
 * @size_cuts: reads the host refused for their size, sent again smaller
 * @held_reads: reads not sent while the channel was held
 * @rx_refused: host requests refused, as the channel's type serves none
 * @add_errors: auxiliary devices that could not be added; written by the
 *	instance's work alone, under the instance's lock
 * @applies: applies of the configuration in force, taken
 * @apply_rejected: applies of another configuration, refused
 * @resets: CHANNEL_RESET writes
 * @reset_reads: reads a CHANNEL_RESET failed, in flight or not taken yet
 * @unsent_reads: reads not sent, as no IN request was free for them
 *
 * Every member is an unsigned long counter with a debugfs file of its name.
 */
struct f_obmf_ch_stats {
	unsigned long tx_requests;
	unsigned long rx_answers;
	unsigned long timeouts;
	unsigned long rx_late;
	unsigned long status_errors;
	unsigned long size_cuts;
	unsigned long held_reads;
	unsigned long rx_refused;
	unsigned long add_errors;
	unsigned long applies;
	unsigned long apply_rejected;
	unsigned long resets;
	unsigned long reset_reads;
	unsigned long unsent_reads;
};

/**
 * struct f_obmf_stats - what the function counts for every channel
 * @rx_malformed: messages dropped for their length or form
 * @ch0_requests: channel 0 requests answered
 * @tx_errors: IN messages the UDC refused or ended in an error, OUT
 *	requests it refused; not those a disconnect refuses or gives back
 * @tx_cancels: IN messages the UDC gave back cancelled
 * @rx_no_channel: host requests for a channel number the function lacks
 * @rx_requeue: OUT requests the UDC had refused, queued again
 * @rx_requeue_fail: OUT requests the UDC refused again
 * @rx_stale: OUT messages of an interface setting before the current one,
 *	dropped unread
 * @set_alt_errors: interface selections whose endpoints could not be
 *	enabled, which left the interface down
 * @rx_parked: host requests that waited for an IN request for their
 *	answer, as the host had not read the answers before
 *
 * Every member is an unsigned long counter with a debugfs file of its name.
 */
struct f_obmf_stats {
	unsigned long rx_malformed;
	unsigned long ch0_requests;
	unsigned long tx_errors;
	unsigned long tx_cancels;
	unsigned long rx_no_channel;
	unsigned long rx_requeue;
	unsigned long rx_requeue_fail;
	unsigned long rx_stale;
	unsigned long set_alt_errors;
	unsigned long rx_parked;
};

/**
 * struct f_obmf_ch - one channel of a function instance
 * @group: its configfs group, <type>.<number>, which frees it at release
 * @list: in the instance's channels, under its lock
 * @opts: the instance
 * @type: what the channel is
 * @number: CHANNEL_NUMBER
 * @channel_name: CHANNEL_NAME
 * @device_size: DEVICE_SIZE in bytes
 * @erase_size: ERASE_SIZE in bytes
 * @max_read_size: MAX_READ_SIZE in bytes
 * @hdr: where its header lies in the instance's image, while bound
 * @gen: counts the changes of @online, under the instance's read_spinlock;
 *	an auxiliary device keeps the count it was added at and serves no read
 *	once the count has moved
 * @adev: its auxiliary device while it is online, under the instance's lock
 * @adev_gen: @gen when @adev was added, likewise
 * @rd_lock: one request on the wire at a time
 * @queue: readers waiting for an answer or the end of a hold
 * @online: the instance's @active set and the channel enabled
 * @ch_control: CHANNEL_CONTROL's CHANNEL_ENABLE as the host wrote it; in the
 *	Errata 1 (3 Dec 2026) layout until an apply or a reset clears it
 * @ch_status: CHANNEL_STATUS: RESET_DONE and CHANNEL_ERROR_INDICATOR
 * @staged: the host wrote @stage_name or @stage_cfg since the last apply
 * @applied: the host applied a configuration since the interface was reset
 * @rejected: the last apply asked for another configuration than the
 *	gadget's: CONFIGURATION_VALID 0, HEALTH_STATUS 3
 * @stage_name: CHANNEL_NAME as the host wrote it, not applied
 * @stage_cfg: CONFIGURATION_DATA likewise
 * @rd_armed: a request waits for its answer
 * @rd_done: the request's result is in @rd_err
 * @rd_answered: the result is the answer's and not taken yet; CHANNEL_RESET
 *	drops it
 * @rd_reset: a CHANNEL_RESET failed the request
 * @rd_err: 0, or the errno of the request
 * @rd_status: the status of the request's answer, 0 until it comes
 * @held: a request whose reader stopped waiting is still outstanding:
 *	nothing else is sent until its answer comes, the host resets the
 *	channel, the UDC refuses the request or ends its transfer in an
 *	error or a cancel, or the interface is reset or goes down; the
 *	channel going disabled does not end it
 * @held_said: a read refused while held has been logged
 * @enabled: CHANNEL_STATUS[CHANNEL_ENABLED] in the Errata 1 (3 Dec 2026)
 *	layout: the CHANNEL_ENABLE of the last apply taken, cleared by a reset
 * @rd_got: the data size of the request's answer, 0 until it comes
 * @rd_buf: where the answer's data goes
 * @rd_len: the data size asked for
 * @rd_req: the IN request of the channel's last read, until the UDC gives
 *	it back
 * @rd_size: the largest read sent: @max_read_size when the channel goes
 *	online, then halved at each read the host refuses for its size
 * @stats: the counters, in debugfs ch<number>/ while bound
 *
 * The options are the instance's, under its lock and fixed while
 * @opts->refcnt is not 0; @online and everything after it are under the
 * instance's read_spinlock.
 */
struct f_obmf_ch {
	struct config_group group;
	struct list_head list;
	struct f_obmf_opts *opts;
	const struct f_obmf_ch_type *type;
	u8 number;
	char channel_name[16];
	u32 device_size;
	u32 erase_size;
	u32 max_read_size;
	u32 hdr;
	unsigned int gen;
	struct auxiliary_device *adev;
	unsigned int adev_gen;
	struct mutex rd_lock; /* see above */
	wait_queue_head_t queue;

	bool online;
	u8 ch_control;
	u8 ch_status;
	bool staged;
	bool applied;
	bool rejected;
	u8 stage_name[16];
	u8 stage_cfg[F_OBMF_MAX_CFG_SIZE];
	bool rd_armed;
	bool rd_done;
	bool rd_answered;
	bool rd_reset;
	int rd_err;
	u8 rd_status;
	bool held;
	bool held_said;
	bool enabled;
	size_t rd_got;
	void *rd_buf;
	size_t rd_len;
	struct usb_request *rd_req;
	size_t rd_size;
	struct f_obmf_ch_stats stats;
};

/**
 * struct f_obmf_opts - one function instance
 * @func_inst: the instance
 * @lock: the options, @refcnt, @channels, @bind_count, @parent,
 *	@debugfs, the channels' auxiliary devices
 * @refcnt: functions allocated from this instance; options are fixed
 *	while it is not 0
 * @vendor_id: VENDOR_ID
 * @device_id: DEVICE_ID
 * @obmf_device_name: OBMF_DEVICE_NAME
 * @channels: the channels, in number order
 * @bind_count: configurations the function is bound in; the channels,
 *	their devices and the debugfs directory are the instance's
 * @parent: the gadget's device while bound
 * @debugfs: the debugfs directory while bound
 * @work: adds or deletes the auxiliary devices after a channel's online
 *	state changes
 * @table: the channels by number while bound; read under @lock or, with
 *	@active set, under @read_spinlock
 * @image: the channel 0 registers while bound, as @table; the bytes that
 *	change are written under @read_spinlock
 * @image_len: the size of @image
 * @queue_lock: taken before @read_spinlock: held by set_alt, disable and
 *	unbind across their change of @active and the endpoints' disable and
 *	enable, and by a sender across its IN queue call, so that a message
 *	is queued only on the interface setting it was built for
 * @read_spinlock: everything below and the channels' state
 * @read_queue: an unbind waiting for a sender to leave usb_ep_queue()
 * @active: the function whose interface the host has selected
 * @setting: counts the changes of @active, under both locks
 * @ch0_staged: the host wrote @stage_device_name since the last apply of
 *	channel 0 (the Errata 1 (3 Dec 2026) layout only)
 * @stage_device_name: OBMF_DEVICE_NAME as the host wrote it, not applied
 * @stats: the counters
 */
struct f_obmf_opts {
	struct usb_function_instance func_inst;
	struct mutex lock; /* see above */
	int refcnt;
	u32 vendor_id;
	u32 device_id;
	char obmf_device_name[32];
	struct list_head channels;

	int bind_count;
	struct device *parent;
	struct dentry *debugfs;
	struct work_struct work;
	struct f_obmf_ch *table[F_OBMF_MAX_CHANNELS + 1];
	u8 *image;
	size_t image_len;

	spinlock_t queue_lock; /* see above */
	spinlock_t read_spinlock; /* see above */
	wait_queue_head_t read_queue;
	struct f_obmf *active;
	unsigned int setting;
	bool ch0_staged;
	u8 stage_device_name[32];
	struct f_obmf_stats stats;
};

#endif /* U_OBMF_H */
