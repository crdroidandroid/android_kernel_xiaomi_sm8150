// SPDX-License-Identifier: GPL-2.0
/*
 * Gadget Function Driver for Android USB accessories
 *
 * Copyright 2011-2024 Google LLC
 *
 */

#include <linux/module.h>
#include <linux/init.h>
#include <linux/poll.h>
#include <linux/delay.h>
#include <linux/wait.h>
#include <linux/err.h>
#include <linux/interrupt.h>
#include <linux/kthread.h>
#include <linux/freezer.h>
#include <linux/atomic.h>
#include <linux/kref.h>
#include <linux/mutex.h>
#include <linux/kernel.h>

#include <linux/types.h>
#include <linux/file.h>
#include <linux/device.h>
#include <linux/miscdevice.h>

#include <linux/hid.h>
#include <linux/hiddev.h>
#include <linux/usb.h>
#include <linux/usb/ch9.h>
#include <linux/usb/android_accessory.h>
#include <uapi/linux/usb/android_accessory.h>

#include <linux/configfs.h>
#include <linux/usb/composite.h>

#define MAX_INST_NAME_LEN 40
#define BULK_BUFFER_SIZE 16384

#define PROTOCOL_VERSION 2

/* String IDs */
#define INTERFACE_STRING_INDEX 0

/* number of tx and rx requests to allocate */
#define TX_REQ_MAX 4
#define RX_REQ_MAX 2

/* Safe upper bound for a HID report descriptor*/
#define MAX_HID_DESC_SIZE 4096

/* Maximum number of concurrent AOA‑HID devices*/
#define MAX_HID_DEVICES 32

struct acc_hid_dev {
	struct list_head list;
	struct hid_device *hid;
	/* monotonic non-zero lookup token */
	unsigned long token;
	/* accessory defined ID */
	int id;
	/* number of active input report callbacks using hid, protected by dev->lock */
	unsigned int busy;
	/* HID report descriptor */
	u8 *report_desc;
	/* length of HID report descriptor */
	int report_desc_len;
	/* number of bytes of report_desc we have received so far */
	int report_desc_offset;
	/* set when moved to dead_hid_list, protected by dev->lock */
	bool dead;
	/* set while acc_hid_init() is in progress, protected by dev->lock */
	bool initializing;
};

struct acc_file {
	struct acc_dev *dev;
	struct list_head list;
	/*
	 * Set to true when USB disconnects or the accessory function unbinds
	 * or tears down while this file is open.
	 */
	bool disconnected;
};

struct acc_dev {
	struct usb_function function;
	struct usb_composite_dev *cdev;
	/* Serializes endpoint enable/disable/reconfig with bulk queue/dequeue */
	spinlock_t ep_lock;
	/* Protects driver state; always acquired after ep_lock when nested */
	spinlock_t lock;
	struct kref kref;

	struct usb_ep *ep_in;
	struct usb_ep *ep_out;

	/*
	 * online indicates state of function_set_alt & function_unbind
	 * set to true when we connect
	 */
	bool online;

	/* list of open files */
	struct list_head open_files;

	/* strings sent by the host */
	char manufacturer[ACC_STRING_SIZE];
	char model[ACC_STRING_SIZE];
	char description[ACC_STRING_SIZE];
	char version[ACC_STRING_SIZE];
	char uri[ACC_STRING_SIZE];
	char serial[ACC_STRING_SIZE];

	/* set to 1 if we have a pending start request */
	int start_requested;

	int audio_mode;

	struct list_head tx_idle;

	wait_queue_head_t read_wq;
	wait_queue_head_t write_wq;
	struct usb_request *rx_req[RX_REQ_MAX];
	bool rx_in_flight;
	bool rx_cached;
	bool rx_req_busy;
	unsigned int rx_epoch;
	unsigned int tx_req_busy;
	unsigned int tx_in_flight;

	/* delayed work for handling ACCESSORY_START */
	struct delayed_work start_work;

	/* work for handling ACCESSORY GET PROTOCOL */
	struct work_struct getprotocol_work;

	/* work for handling ACCESSORY SEND STRING */
	struct work_struct sendstring_work;

	/* worker for registering and unregistering hid devices */
	struct work_struct hid_work;

	/* list of active HID devices */
	struct list_head hid_list;

	/* list of new HID devices to register */
	struct list_head new_hid_list;

	/* list of dead HID devices to unregister */
	struct list_head dead_hid_list;

	/* number of pending entries on dead_hid_list, protected by dev->lock */
	unsigned int dead_hid_count;

	/* woken when a dead HID device finishes active callbacks or init */
	wait_queue_head_t hid_wq;

	/* set under dev->lock when instance teardown begins */
	bool cleanup;

	/* set under dev->lock while embedded usb_function is allocated */
	bool func_allocated;
};

static struct usb_interface_descriptor acc_interface_desc = {
	.bLength                = USB_DT_INTERFACE_SIZE,
	.bDescriptorType        = USB_DT_INTERFACE,
	.bInterfaceNumber       = 0,
	.bNumEndpoints          = 2,
	.bInterfaceClass        = USB_CLASS_VENDOR_SPEC,
	.bInterfaceSubClass     = USB_SUBCLASS_VENDOR_SPEC,
	.bInterfaceProtocol     = 0,
};

static struct usb_endpoint_descriptor acc_superspeedplus_in_desc = {
	.bLength                = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType        = USB_DT_ENDPOINT,
	.bEndpointAddress       = USB_DIR_IN,
	.bmAttributes           = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize         = cpu_to_le16(1024),
};

static struct usb_endpoint_descriptor acc_superspeedplus_out_desc = {
	.bLength                = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType        = USB_DT_ENDPOINT,
	.bEndpointAddress       = USB_DIR_OUT,
	.bmAttributes           = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize         = cpu_to_le16(1024),
};

static struct usb_ss_ep_comp_descriptor acc_superspeedplus_comp_desc = {
	.bLength                = sizeof(acc_superspeedplus_comp_desc),
	.bDescriptorType        = USB_DT_SS_ENDPOINT_COMP,

	/* the following 2 values can be tweaked if necessary */
	.bMaxBurst              = 6,
	/* .bmAttributes =      0, */
};

static struct usb_endpoint_descriptor acc_superspeed_in_desc = {
	.bLength                = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType        = USB_DT_ENDPOINT,
	.bEndpointAddress       = USB_DIR_IN,
	.bmAttributes           = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize         = cpu_to_le16(1024),
};

static struct usb_endpoint_descriptor acc_superspeed_out_desc = {
	.bLength                = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType        = USB_DT_ENDPOINT,
	.bEndpointAddress       = USB_DIR_OUT,
	.bmAttributes           = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize         = cpu_to_le16(1024),
};

static struct usb_ss_ep_comp_descriptor acc_superspeed_comp_desc = {
	.bLength                = sizeof(acc_superspeed_comp_desc),
	.bDescriptorType        = USB_DT_SS_ENDPOINT_COMP,

	/* the following 2 values can be tweaked if necessary */
	.bMaxBurst              = 6,
	/* .bmAttributes =      0, */
};

static struct usb_endpoint_descriptor acc_highspeed_in_desc = {
	.bLength                = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType        = USB_DT_ENDPOINT,
	.bEndpointAddress       = USB_DIR_IN,
	.bmAttributes           = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize         = cpu_to_le16(512),
};

static struct usb_endpoint_descriptor acc_highspeed_out_desc = {
	.bLength                = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType        = USB_DT_ENDPOINT,
	.bEndpointAddress       = USB_DIR_OUT,
	.bmAttributes           = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize         = cpu_to_le16(512),
};

static struct usb_endpoint_descriptor acc_fullspeed_in_desc = {
	.bLength                = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType        = USB_DT_ENDPOINT,
	.bEndpointAddress       = USB_DIR_IN,
	.bmAttributes           = USB_ENDPOINT_XFER_BULK,
};

static struct usb_endpoint_descriptor acc_fullspeed_out_desc = {
	.bLength                = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType        = USB_DT_ENDPOINT,
	.bEndpointAddress       = USB_DIR_OUT,
	.bmAttributes           = USB_ENDPOINT_XFER_BULK,
};

static struct usb_descriptor_header *fs_acc_descs[] = {
	(struct usb_descriptor_header *) &acc_interface_desc,
	(struct usb_descriptor_header *) &acc_fullspeed_in_desc,
	(struct usb_descriptor_header *) &acc_fullspeed_out_desc,
	NULL,
};

static struct usb_descriptor_header *hs_acc_descs[] = {
	(struct usb_descriptor_header *) &acc_interface_desc,
	(struct usb_descriptor_header *) &acc_highspeed_in_desc,
	(struct usb_descriptor_header *) &acc_highspeed_out_desc,
	NULL,
};

static struct usb_descriptor_header *ss_acc_descs[] = {
	(struct usb_descriptor_header *) &acc_interface_desc,
	(struct usb_descriptor_header *) &acc_superspeed_in_desc,
	(struct usb_descriptor_header *) &acc_superspeed_comp_desc,
	(struct usb_descriptor_header *) &acc_superspeed_out_desc,
	(struct usb_descriptor_header *) &acc_superspeed_comp_desc,
	NULL,
};

static struct usb_descriptor_header *ssp_acc_descs[] = {
	(struct usb_descriptor_header *) &acc_interface_desc,
	(struct usb_descriptor_header *) &acc_superspeedplus_in_desc,
	(struct usb_descriptor_header *) &acc_superspeedplus_comp_desc,
	(struct usb_descriptor_header *) &acc_superspeedplus_out_desc,
	(struct usb_descriptor_header *) &acc_superspeedplus_comp_desc,
	NULL,
};

static struct usb_string acc_string_defs[] = {
	[INTERFACE_STRING_INDEX].s = "Android Accessory Interface",
	{  }, /* end of list */
};

static struct usb_gadget_strings acc_string_table = {
	.language		= 0x0409, /* en-US */
	.strings		= acc_string_defs,
};

static struct usb_gadget_strings *acc_strings[] = {
	&acc_string_table,
	NULL,
};

static DEFINE_MUTEX(acc_init_lock);
static DEFINE_SPINLOCK(acc_dev_instance_lock);
static struct acc_dev *acc_dev_instance;
static atomic_long_t acc_next_hid_token = ATOMIC_LONG_INIT(0);

static unsigned long acc_alloc_hid_token(void)
{
	unsigned long token;

	do {
		token = (unsigned long)atomic_long_inc_return(
				&acc_next_hid_token);
	} while (!token);

	return token;
}

struct acc_instance {
	struct usb_function_instance func_inst;
	const char *name;
};

static struct acc_dev *get_acc_dev(void)
{
	struct acc_dev *dev;
	unsigned long flags;

	spin_lock_irqsave(&acc_dev_instance_lock, flags);
	dev = acc_dev_instance;
	if (dev)
		kref_get(&dev->kref);
	spin_unlock_irqrestore(&acc_dev_instance_lock, flags);

	return dev;
}

static void __acc_dev_instance_release(struct kref *kref)
{
	struct acc_dev *dev = container_of(kref, struct acc_dev, kref);

	kfree(dev);
}

static void put_acc_dev(struct acc_dev *dev)
{
	if (dev)
		kref_put(&dev->kref, __acc_dev_instance_release);
}

static void acc_schedule_hid_work_locked(struct acc_dev *dev)
{
	if (!dev->cleanup)
		schedule_work(&dev->hid_work);
}

static inline struct acc_dev *func_to_dev(struct usb_function *f)
{
	return container_of(f, struct acc_dev, function);
}

static struct usb_request *acc_request_new(struct usb_ep *ep, int buffer_size)
{
	struct usb_request *req = usb_ep_alloc_request(ep, GFP_KERNEL);

	if (!req)
		return NULL;

	/* now allocate buffers for the requests */
	req->buf = kmalloc(buffer_size, GFP_KERNEL);
	if (!req->buf) {
		usb_ep_free_request(ep, req);
		return NULL;
	}

	return req;
}

static void acc_request_free(struct usb_request *req, struct usb_ep *ep)
{
	if (req) {
		kfree(req->buf);
		usb_ep_free_request(ep, req);
	}
}

/* add a request to the tail of a list */
static void req_put(struct acc_dev *dev, struct list_head *head,
		struct usb_request *req)
{
	unsigned long flags;

	spin_lock_irqsave(&dev->lock, flags);
	list_add_tail(&req->list, head);
	spin_unlock_irqrestore(&dev->lock, flags);
}

/* remove a request from the head of a list */
static struct usb_request *req_get(struct acc_dev *dev, struct list_head *head)
{
	unsigned long flags;
	struct usb_request *req;

	spin_lock_irqsave(&dev->lock, flags);
	if (list_empty(head)) {
		req = 0;
	} else {
		req = list_first_entry(head, struct usb_request, list);
		list_del(&req->list);
	}
	spin_unlock_irqrestore(&dev->lock, flags);
	return req;
}

static void acc_free_all_requests(struct acc_dev *dev)
{
	struct usb_request *req;
	int i;

	while ((req = req_get(dev, &dev->tx_idle)))
		acc_request_free(req, dev->ep_in);
	for (i = 0; i < RX_REQ_MAX; i++) {
		acc_request_free(dev->rx_req[i], dev->ep_out);
		dev->rx_req[i] = NULL;
	}
}

static void acc_set_disconnected_locked(struct acc_dev *dev)
{
	struct acc_file *af;

	list_for_each_entry(af, &dev->open_files, list)
		WRITE_ONCE(af->disconnected, true);
	WRITE_ONCE(dev->online, false);
	dev->rx_cached = false;
	dev->rx_epoch++;
}

static void acc_complete_in(struct usb_ep *ep, struct usb_request *req)
{
	struct acc_dev *dev = req->context;
	bool shutdown;
	unsigned long flags;

	if (!dev)
		return;

	kref_get(&dev->kref);
	spin_lock_irqsave(&dev->lock, flags);
	shutdown = (req->status == -ESHUTDOWN);
	if (shutdown) {
		WRITE_ONCE(dev->online, false);
		dev->rx_cached = false;
	}
	list_add_tail(&req->list, &dev->tx_idle);
	dev->tx_in_flight--;
	spin_unlock_irqrestore(&dev->lock, flags);

	if (shutdown)
		wake_up(&dev->read_wq);
	wake_up(&dev->write_wq);
	put_acc_dev(dev);
}

static void acc_complete_out(struct usb_ep *ep, struct usb_request *req)
{
	struct acc_dev *dev = req->context;
	bool shutdown;
	unsigned long flags;

	if (!dev)
		return;

	kref_get(&dev->kref);
	spin_lock_irqsave(&dev->lock, flags);
	shutdown = (req->status == -ESHUTDOWN);
	if (shutdown) {
		WRITE_ONCE(dev->online, false);
		dev->rx_cached = false;
	}
	dev->rx_in_flight = false;
	spin_unlock_irqrestore(&dev->lock, flags);

	wake_up(&dev->read_wq);
	if (shutdown)
		wake_up(&dev->write_wq);
	put_acc_dev(dev);
}

static void acc_complete_ep0_default(struct usb_ep *ep, struct usb_request *req)
{
	struct usb_composite_dev *cdev = req->context;

	if (cdev && cdev->req == req)
		cdev->setup_pending = false;
	req->context = NULL;
}

static void acc_complete_ep0_finish(struct usb_ep *ep, struct usb_request *req)
{
	if (ep && ep->driver_data) {
		struct usb_composite_dev *cdev = ep->driver_data;

		if (cdev->req == req)
			cdev->setup_pending = false;
	}
	req->complete = acc_complete_ep0_default;
	req->context = NULL;
}

static void acc_complete_set_string(struct usb_ep *ep, struct usb_request *req)
{
	struct acc_dev *dev;
	char *string_dest = NULL;
	unsigned long raw = (uintptr_t)req->context;
	unsigned int string_index;
	unsigned int length = req->actual;
	unsigned long flags;

	acc_complete_ep0_finish(ep, req);

	if (req->status != 0) {
		pr_err_ratelimited("err %d\n", req->status);
		return;
	}

	if (length > req->length || (req->length && !length))
		return;

	if (!raw || raw - 1 > U16_MAX)
		return;
	string_index = raw - 1;

	dev = get_acc_dev();
	if (!dev)
		return;

	switch (string_index) {
	case ACCESSORY_STRING_MANUFACTURER:
		string_dest = dev->manufacturer;
		break;
	case ACCESSORY_STRING_MODEL:
		string_dest = dev->model;
		break;
	case ACCESSORY_STRING_DESCRIPTION:
		string_dest = dev->description;
		break;
	case ACCESSORY_STRING_VERSION:
		string_dest = dev->version;
		break;
	case ACCESSORY_STRING_URI:
		string_dest = dev->uri;
		break;
	case ACCESSORY_STRING_SERIAL:
		string_dest = dev->serial;
		break;
	}
	if (string_dest) {
		if (length >= ACC_STRING_SIZE)
			length = ACC_STRING_SIZE - 1;

		spin_lock_irqsave(&dev->lock, flags);
		memcpy(string_dest, req->buf, length);
		/* ensure zero termination */
		string_dest[length] = 0;
		if (!dev->cleanup)
			schedule_work(&dev->sendstring_work);
		spin_unlock_irqrestore(&dev->lock, flags);
	} else {
		pr_err_ratelimited("unknown accessory string index %u\n",
				   string_index);
	}

	put_acc_dev(dev);
}

static struct acc_hid_dev *acc_hid_from_token_locked(struct list_head *list,
		unsigned long token)
{
	struct acc_hid_dev *hid;

	if (!token)
		return NULL;

	list_for_each_entry(hid, list, list) {
		if (hid->token == token)
			return hid;
	}
	return NULL;
}

static void acc_complete_set_hid_report_desc(struct usb_ep *ep,
		struct usb_request *req)
{
	struct acc_dev *dev;
	struct acc_hid_dev *hid;
	unsigned long token = (uintptr_t)req->context;
	unsigned int length = req->actual;
	unsigned long flags;

	acc_complete_ep0_finish(ep, req);

	if (req->status != 0) {
		pr_err_ratelimited("err %d\n", req->status);
		return;
	}

	if (!length || length > req->length || length > USB_COMP_EP0_BUFSIZ)
		return;

	dev = get_acc_dev();
	if (!dev)
		return;

	spin_lock_irqsave(&dev->lock, flags);
	hid = acc_hid_from_token_locked(&dev->new_hid_list, token);
	if (hid && !hid->initializing && !hid->dead &&
	    length <= hid->report_desc_len - hid->report_desc_offset) {
		memcpy(hid->report_desc + hid->report_desc_offset, req->buf,
		       length);
		hid->report_desc_offset += length;
		if (hid->report_desc_offset == hid->report_desc_len) {
			/*
			 * After we have received the entire report descriptor
			 * we schedule work to initialize the HID device
			 */
			acc_schedule_hid_work_locked(dev);
		}
	}
	spin_unlock_irqrestore(&dev->lock, flags);

	put_acc_dev(dev);
}

static void acc_complete_send_hid_event(struct usb_ep *ep,
		struct usb_request *req)
{
	struct acc_dev *dev;
	struct acc_hid_dev *hid;
	unsigned long token = (uintptr_t)req->context;
	unsigned int length = req->actual;
	unsigned long flags;
	bool wake_hid = false;

	acc_complete_ep0_finish(ep, req);

	if (req->status != 0) {
		pr_err_ratelimited("err %d\n", req->status);
		return;
	}

	if (!length || length > req->length || length > USB_COMP_EP0_BUFSIZ)
		return;

	dev = get_acc_dev();
	if (!dev)
		return;

	spin_lock_irqsave(&dev->lock, flags);
	hid = acc_hid_from_token_locked(&dev->hid_list, token);
	if (hid)
		hid->busy++;
	spin_unlock_irqrestore(&dev->lock, flags);

	if (!hid) {
		put_acc_dev(dev);
		return;
	}

	if (length < USB_COMP_EP0_BUFSIZ)
		memset((u8 *)req->buf + length, 0,
		       USB_COMP_EP0_BUFSIZ - length);

	hid_safe_input_report(hid->hid, HID_INPUT_REPORT, req->buf,
			      USB_COMP_EP0_BUFSIZ, length, 1);

	spin_lock_irqsave(&dev->lock, flags);
	if (--hid->busy == 0 && hid->dead) {
		acc_schedule_hid_work_locked(dev);
		wake_hid = true;
	}
	spin_unlock_irqrestore(&dev->lock, flags);

	if (wake_hid)
		wake_up(&dev->hid_wq);

	put_acc_dev(dev);
}

static int acc_hid_parse(struct hid_device *hid)
{
	struct acc_hid_dev *hdev = hid->driver_data;

	return hid_parse_report(hid, hdev->report_desc, hdev->report_desc_len);
}

// Required by the hid_ll_driver, so do nothing.
static int acc_hid_start(struct hid_device *hid)
{
	return 0;
}

// Required by the hid_ll_driver, so do nothing.
static void acc_hid_stop(struct hid_device *hid)
{
}

// Required by the hid_ll_driver, so do nothing.
static int acc_hid_open(struct hid_device *hid)
{
	return 0;
}

// Required by the hid_ll_driver, so do nothing.
static void acc_hid_close(struct hid_device *hid)
{
}

static int acc_hid_raw_request(struct hid_device *hid, unsigned char reportnum,
	__u8 *buf, size_t len, unsigned char rtype, int reqtype)
{
	return 0;
}

static struct hid_ll_driver acc_hid_ll_driver = {
	.parse = acc_hid_parse,
	.start = acc_hid_start,
	.stop = acc_hid_stop,
	.open = acc_hid_open,
	.close = acc_hid_close,
	.raw_request = acc_hid_raw_request,
	.max_buffer_size = USB_COMP_EP0_BUFSIZ,
};

static struct acc_hid_dev *acc_hid_new(int id, int desc_len)
{
	struct acc_hid_dev *hdev;

	hdev = kzalloc(sizeof(*hdev), GFP_ATOMIC);
	if (!hdev)
		return NULL;
	hdev->report_desc = kzalloc(desc_len, GFP_ATOMIC);
	if (!hdev->report_desc) {
		kfree(hdev);
		return NULL;
	}
	hdev->id = id;
	hdev->report_desc_len = desc_len;

	return hdev;
}

/** acc_hid_get_locked - a helper function to walk a list of hid devices and
 * return a pointer to the acc_hid_dev which matches the id argument which
 * matches the id argument.
 *
 * @list - the list of devices to search through
 * @id - the id of the acc_hid_dev to find
 *
 * The caller of this function must protect the list by locking the
 * acc_dev->lock prior to calling this function.
 *
 * Returns: a pointer to the acc_hid_dev with the specified id or NULL if that
 * id is not found in the list.
 */
static struct acc_hid_dev *acc_hid_get_locked(struct list_head *list, int id)
{
	struct acc_hid_dev *hid;

	list_for_each_entry(hid, list, list) {
		if (hid->id == id)
			return hid;
	}
	return NULL;
}

static void acc_hid_delete(struct acc_hid_dev *hid)
{
	kfree(hid->report_desc);
	kfree(hid);
}

static void acc_mark_hid_dead_locked(struct acc_dev *dev,
				     struct acc_hid_dev *hid)
{
	hid->dead = true;
	list_move(&hid->list, &dev->dead_hid_list);
	dev->dead_hid_count++;
}

static int acc_register_hid(struct acc_dev *dev, int id, int desc_length)
{
	struct acc_hid_dev *hid, *new_hid;
	unsigned long flags;

	/*
	 * Report descriptor length must be > 0 and not exceed the maximum size.
	 * Device ID must be > 0 and within the allowed range.
	 */
	if (desc_length <= 0 || desc_length > MAX_HID_DESC_SIZE ||
			id <= 0 || id > MAX_HID_DEVICES)
		return -EINVAL;

	spin_lock_irqsave(&dev->lock, flags);
	if (dev->cleanup) {
		spin_unlock_irqrestore(&dev->lock, flags);
		return -ENODEV;
	}
	if (dev->dead_hid_count >= MAX_HID_DEVICES) {
		spin_unlock_irqrestore(&dev->lock, flags);
		return -EBUSY;
	}

	new_hid = acc_hid_new(id, desc_length);
	if (!new_hid) {
		spin_unlock_irqrestore(&dev->lock, flags);
		return -ENOMEM;
	}

	/* replace HID if one already exists with this ID */
	hid = acc_hid_get_locked(&dev->hid_list, id);
	if (!hid)
		hid = acc_hid_get_locked(&dev->new_hid_list, id);
	if (hid) {
		acc_mark_hid_dead_locked(dev, hid);
		acc_schedule_hid_work_locked(dev);
	}

	new_hid->token = acc_alloc_hid_token();

	list_add(&new_hid->list, &dev->new_hid_list);
	spin_unlock_irqrestore(&dev->lock, flags);

	return 0;
}

static int acc_unregister_hid(struct acc_dev *dev, int id)
{
	struct acc_hid_dev *hid;
	unsigned long flags;

	spin_lock_irqsave(&dev->lock, flags);
	hid = acc_hid_get_locked(&dev->hid_list, id);
	if (!hid)
		hid = acc_hid_get_locked(&dev->new_hid_list, id);
	if (!hid) {
		spin_unlock_irqrestore(&dev->lock, flags);
		return -EINVAL;
	}

	acc_mark_hid_dead_locked(dev, hid);
	acc_schedule_hid_work_locked(dev);
	spin_unlock_irqrestore(&dev->lock, flags);

	return 0;
}

static int create_bulk_endpoints(struct acc_dev *dev,
				struct usb_endpoint_descriptor *in_desc,
				struct usb_endpoint_descriptor *out_desc)
{
	struct usb_composite_dev *cdev = dev->cdev;
	struct usb_request *req;
	struct usb_ep *ep;
	int i;

	DBG(cdev, "dev: %p\n", dev);

	ep = usb_ep_autoconfig(cdev->gadget, in_desc);
	if (!ep) {
		DBG(cdev, "usb_ep_autoconfig for ep_in failed\n");
		return -ENODEV;
	}
	DBG(cdev, "usb_ep_autoconfig for ep_in got %s\n", ep->name);
	ep->driver_data = dev;		/* claim the endpoint */
	dev->ep_in = ep;

	ep = usb_ep_autoconfig(cdev->gadget, out_desc);
	if (!ep) {
		DBG(cdev, "usb_ep_autoconfig for ep_out failed\n");
		usb_ep_autoconfig_release(dev->ep_in);
		dev->ep_in = NULL;
		return -ENODEV;
	}
	DBG(cdev, "usb_ep_autoconfig for ep_out got %s\n", ep->name);
	ep->driver_data = dev;		/* claim the endpoint */
	dev->ep_out = ep;

	/* now allocate requests for our endpoints */
	for (i = 0; i < TX_REQ_MAX; i++) {
		req = acc_request_new(dev->ep_in, BULK_BUFFER_SIZE);
		if (!req)
			goto fail;
		req->complete = acc_complete_in;
		req->context = dev;
		req_put(dev, &dev->tx_idle, req);
	}
	for (i = 0; i < RX_REQ_MAX; i++) {
		req = acc_request_new(dev->ep_out, BULK_BUFFER_SIZE);
		if (!req)
			goto fail;
		req->complete = acc_complete_out;
		req->context = dev;
		dev->rx_req[i] = req;
	}

	return 0;

fail:
	pr_err("could not allocate requests\n");
	acc_free_all_requests(dev);
	usb_ep_autoconfig_release(dev->ep_in);
	dev->ep_in = NULL;
	usb_ep_autoconfig_release(dev->ep_out);
	dev->ep_out = NULL;

	return -ENOMEM;
}

static void acc_dequeue_rx(struct acc_dev *dev, struct usb_request *req)
{
	spin_lock_irq(&dev->ep_lock);
	spin_lock(&dev->lock);
	if (dev->rx_in_flight && dev->ep_out) {
		spin_unlock(&dev->lock);
		usb_ep_dequeue(dev->ep_out, req);
		spin_unlock_irq(&dev->ep_lock);
	} else {
		spin_unlock(&dev->lock);
		spin_unlock_irq(&dev->ep_lock);
	}

	spin_lock_irq(&dev->lock);
	wait_event_lock_irq(dev->read_wq, !dev->rx_in_flight, dev->lock);
	spin_unlock_irq(&dev->lock);
}

static ssize_t acc_read(struct file *fp, char __user *buf,
	size_t count, loff_t *pos)
{
	struct acc_file *af = fp->private_data;
	struct acc_dev *dev = af->dev;
	struct usb_request *req;
	ssize_t r = count;
	size_t data_length;
	unsigned int xfer, maxp, rx_epoch;
	int ret = 0;

	spin_lock_irq(&dev->lock);
	if (af->disconnected) {
		spin_unlock_irq(&dev->lock);
		pr_debug("disconnected\n");
		return -ENODEV;
	}

	if (!count) {
		spin_unlock_irq(&dev->lock);
		return 0;
	}

	/* we will block until we're online and rx_req is available */
	pr_debug("waiting for online\n");
	ret = wait_event_interruptible_lock_irq(dev->read_wq,
			(dev->online && !dev->rx_req_busy) || af->disconnected,
			dev->lock);
	if (ret < 0) {
		spin_unlock_irq(&dev->lock);
		return ret;
	}
	if (af->disconnected) {
		spin_unlock_irq(&dev->lock);
		return -ENODEV;
	}
	dev->rx_req_busy = true;
	spin_unlock_irq(&dev->lock);

	if (count > BULK_BUFFER_SIZE)
		count = BULK_BUFFER_SIZE;

	if (!dev->rx_req[0]) {
		pr_debug("USB request already handled/freed\n");
		r = -EINVAL;
		goto done;
	}

	spin_lock_irq(&dev->lock);
	if (dev->rx_cached) {
		/* last req cancelled after receiving data; retrieve it */
		dev->rx_cached = false;
		spin_unlock_irq(&dev->lock);
		req = dev->rx_req[0];
		goto copy_data;
	}
	spin_unlock_irq(&dev->lock);

requeue_req:
	/*
	 * Serialize endpoint state check, maxpacket read, and usb_ep_queue()
	 * against endpoint disable/reconfigure under dev->ep_lock.
	 */
	spin_lock_irq(&dev->ep_lock);
	spin_lock(&dev->lock);
	if (!dev->online || af->disconnected || !dev->ep_out) {
		spin_unlock(&dev->lock);
		spin_unlock_irq(&dev->ep_lock);
		r = -EIO;
		goto done;
	}
	maxp = dev->ep_out->maxpacket;
	if (!maxp) {
		spin_unlock(&dev->lock);
		spin_unlock_irq(&dev->ep_lock);
		r = -EIO;
		goto done;
	}
	/*
	 * Round transfer length up to a multiple of maxpacket size so the UDC
	 * accepts full packets, clamped to BULK_BUFFER_SIZE.
	 */
	data_length = min_t(size_t, roundup(count, maxp), BULK_BUFFER_SIZE);
	req = dev->rx_req[0];
	req->length = data_length;
	rx_epoch = dev->rx_epoch;
	dev->rx_in_flight = true;
	spin_unlock(&dev->lock);

	ret = usb_ep_queue(dev->ep_out, req, GFP_ATOMIC);
	spin_unlock_irq(&dev->ep_lock);
	if (ret < 0) {
		spin_lock_irq(&dev->lock);
		dev->rx_in_flight = false;
		spin_unlock_irq(&dev->lock);
		r = -EIO;
		goto done;
	}
	pr_debug("rx %p queue\n", req);

	/* wait for a request to complete */
	spin_lock_irq(&dev->lock);
	ret = wait_event_interruptible_lock_irq(dev->read_wq,
						!dev->rx_in_flight ||
						!dev->online ||
						af->disconnected,
						dev->lock);
	if (ret < 0) {
		r = ret;
		if (dev->rx_in_flight) {
			spin_unlock_irq(&dev->lock);
			acc_dequeue_rx(dev, req);
			spin_lock_irq(&dev->lock);
		}
		if (req->status == 0 && req->actual > 0 &&
		    dev->online && !af->disconnected &&
		    dev->rx_epoch == rx_epoch)
			dev->rx_cached = true;
		spin_unlock_irq(&dev->lock);
		goto done;
	}
	if (dev->rx_in_flight) {
		spin_unlock_irq(&dev->lock);
		acc_dequeue_rx(dev, req);
		r = -EIO;
		goto done;
	}
	spin_unlock_irq(&dev->lock);

copy_data:
	if (READ_ONCE(dev->online) && !READ_ONCE(af->disconnected) &&
	    req->status == 0) {
		/* If we got a 0-len packet, throw it back and try again. */
		if (req->actual == 0) {
			if (signal_pending(current)) {
				r = -ERESTARTSYS;
				goto done;
			}
			cond_resched();
			goto requeue_req;
		}

		pr_debug("rx %p %u\n", req, req->actual);
		xfer = (req->actual < count) ? req->actual : count;
		r = xfer;
		if (copy_to_user(buf, req->buf, xfer))
			r = -EFAULT;
	} else {
		r = -EIO;
	}

done:
	spin_lock_irq(&dev->lock);
	dev->rx_req_busy = false;
	spin_unlock_irq(&dev->lock);
	wake_up(&dev->read_wq);

	pr_debug("returning %zd\n", r);
	return r;
}

static ssize_t acc_write(struct file *fp, const char __user *buf,
	size_t count, loff_t *pos)
{
	struct acc_file *af = fp->private_data;
	struct acc_dev *dev = af->dev;
	struct usb_request *req = NULL;
	ssize_t written = 0;
	unsigned int xfer;
	int err = 0;
	int ret;

	spin_lock_irq(&dev->lock);
	if (!dev->online || af->disconnected) {
		spin_unlock_irq(&dev->lock);
		pr_debug("disconnected or not online\n");
		return -ENODEV;
	}
	if (!count) {
		spin_unlock_irq(&dev->lock);
		return 0;
	}
	dev->tx_req_busy++;
	spin_unlock_irq(&dev->lock);

	while (count > 0) {
		/* get an idle tx request to use */
		req = NULL;
		spin_lock_irq(&dev->lock);
		ret = wait_event_interruptible_lock_irq(dev->write_wq,
			!dev->online || af->disconnected ||
			!list_empty(&dev->tx_idle), dev->lock);
		if (ret < 0) {
			spin_unlock_irq(&dev->lock);
			err = ret;
			break;
		}
		if (!dev->online || af->disconnected) {
			spin_unlock_irq(&dev->lock);
			pr_debug("dev->error\n");
			err = -EIO;
			break;
		}
		req = list_first_entry(&dev->tx_idle, struct usb_request, list);
		list_del(&req->list);
		spin_unlock_irq(&dev->lock);

		xfer = min_t(size_t, count, BULK_BUFFER_SIZE);
		if (copy_from_user(req->buf, buf, xfer)) {
			err = -EFAULT;
			break;
		}

		spin_lock_irq(&dev->ep_lock);
		spin_lock(&dev->lock);
		if (!dev->online || af->disconnected ||
		    !dev->ep_in || !dev->ep_in->maxpacket) {
			spin_unlock(&dev->lock);
			spin_unlock_irq(&dev->ep_lock);
			err = -EIO;
			break;
		}
		/*
		 * Send a ZLP on the final chunk if its length is an exact
		 * multiple of the endpoint maxpacket size.
		 */
		req->zero = (count <= BULK_BUFFER_SIZE) &&
			    ((xfer % dev->ep_in->maxpacket) == 0);
		dev->tx_in_flight++;
		spin_unlock(&dev->lock);

		req->length = xfer;
		ret = usb_ep_queue(dev->ep_in, req, GFP_ATOMIC);
		spin_unlock_irq(&dev->ep_lock);
		if (ret < 0) {
			spin_lock_irq(&dev->lock);
			dev->tx_in_flight--;
			spin_unlock_irq(&dev->lock);
			pr_debug("xfer error %d\n", ret);
			err = -EIO;
			break;
		}

		buf += xfer;
		count -= xfer;
		written += xfer;

		/* zero this so we don't try to free it on error exit */
		req = NULL;
	}

	spin_lock_irq(&dev->lock);
	if (req)
		list_add_tail(&req->list, &dev->tx_idle);
	dev->tx_req_busy--;
	spin_unlock_irq(&dev->lock);
	wake_up(&dev->write_wq);

	pr_debug("returning %zd\n", written ? written : (ssize_t)err);
	return written ? written : err;
}

static long acc_ioctl(struct file *fp, unsigned int code, unsigned long value)
{
	struct acc_file *af = fp->private_data;
	struct acc_dev *dev = af->dev;
	char buf[ACC_STRING_SIZE];
	char *src = NULL;
	unsigned long flags;
	ssize_t len;
	int ret;

	switch (code) {
	case ACCESSORY_GET_STRING_MANUFACTURER:
		src = dev->manufacturer;
		break;
	case ACCESSORY_GET_STRING_MODEL:
		src = dev->model;
		break;
	case ACCESSORY_GET_STRING_DESCRIPTION:
		src = dev->description;
		break;
	case ACCESSORY_GET_STRING_VERSION:
		src = dev->version;
		break;
	case ACCESSORY_GET_STRING_URI:
		src = dev->uri;
		break;
	case ACCESSORY_GET_STRING_SERIAL:
		src = dev->serial;
		break;
	case ACCESSORY_IS_START_REQUESTED:
		spin_lock_irqsave(&dev->lock, flags);
		ret = af->disconnected ? -ENODEV : dev->start_requested;
		spin_unlock_irqrestore(&dev->lock, flags);
		return ret;
	case ACCESSORY_GET_AUDIO_MODE:
		spin_lock_irqsave(&dev->lock, flags);
		ret = af->disconnected ? -ENODEV : dev->audio_mode;
		spin_unlock_irqrestore(&dev->lock, flags);
		return ret;
	}
	if (!src)
		return -ENOTTY;

	spin_lock_irqsave(&dev->lock, flags);
	if (af->disconnected) {
		spin_unlock_irqrestore(&dev->lock, flags);
		return -ENODEV;
	}
	len = strscpy(buf, src, sizeof(buf));
	spin_unlock_irqrestore(&dev->lock, flags);
	if (len < 0)
		len = sizeof(buf) - 1;

	ret = len + 1;
	if (copy_to_user((void __user *)value, buf, ret))
		ret = -EFAULT;
	return ret;
}

static int acc_open(struct inode *ip, struct file *fp)
{
	struct acc_dev *dev = get_acc_dev();
	struct acc_file *af;
	unsigned long flags;

	if (!dev)
		return -ENODEV;

	af = kzalloc(sizeof(*af), GFP_KERNEL);
	if (!af) {
		put_acc_dev(dev);
		return -ENOMEM;
	}

	af->dev = dev;
	af->disconnected = false;

	spin_lock_irqsave(&dev->lock, flags);
	if (dev->cleanup) {
		spin_unlock_irqrestore(&dev->lock, flags);
		kfree(af);
		put_acc_dev(dev);
		return -ENODEV;
	}
	list_add_tail(&af->list, &dev->open_files);
	spin_unlock_irqrestore(&dev->lock, flags);

	fp->private_data = af;
	return 0;
}

static int acc_release(struct inode *ip, struct file *fp)
{
	struct acc_file *af = fp->private_data;
	struct acc_dev *dev;
	unsigned long flags;

	if (!af)
		return -ENOENT;

	dev = af->dev;

	spin_lock_irqsave(&dev->lock, flags);
	list_del(&af->list);
	spin_unlock_irqrestore(&dev->lock, flags);

	fp->private_data = NULL;
	kfree(af);
	put_acc_dev(dev);
	return 0;
}

/* file operations for /dev/usb_accessory */
static const struct file_operations acc_fops = {
	.owner = THIS_MODULE,
	.read = acc_read,
	.write = acc_write,
	.unlocked_ioctl = acc_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.open = acc_open,
	.release = acc_release,
};

static int acc_hid_probe(struct hid_device *hdev,
		const struct hid_device_id *id)
{
	int ret;

	ret = hid_parse(hdev);
	if (ret)
		return ret;
	return hid_hw_start(hdev, HID_CONNECT_DEFAULT);
}

static struct miscdevice acc_device = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "usb_accessory",
	.fops = &acc_fops,
};

static const struct hid_device_id acc_hid_table[] = {
	{ HID_USB_DEVICE(HID_ANY_ID, HID_ANY_ID) },
	{ }
};

static struct hid_driver acc_hid_driver = {
	.name = "USB accessory",
	.id_table = acc_hid_table,
	.probe = acc_hid_probe,
};

static int __acc_function_bind(struct usb_configuration *c,
		struct usb_function *f, bool configfs)
{
	struct usb_composite_dev *cdev = c->cdev;
	struct usb_string *us;
	struct acc_dev *dev = func_to_dev(f);
	unsigned long flags;
	int id;
	int ret;

	if (configfs) {
		us = usb_gstrings_attach(cdev, acc_strings,
				ARRAY_SIZE(acc_string_defs));
		if (IS_ERR(us))
			return PTR_ERR(us);
		ret = us[INTERFACE_STRING_INDEX].id;
		acc_interface_desc.iInterface = ret;
		dev->cdev = c->cdev;
	}
	spin_lock_irqsave(&dev->lock, flags);
	dev->start_requested = 0;
	spin_unlock_irqrestore(&dev->lock, flags);

	/* allocate interface ID(s) */
	id = usb_interface_id(c, f);
	if (id < 0) {
		dev->cdev = NULL;
		return id;
	}
	acc_interface_desc.bInterfaceNumber = id;

	/* allocate endpoints */
	ret = create_bulk_endpoints(dev, &acc_fullspeed_in_desc,
			&acc_fullspeed_out_desc);
	if (ret) {
		dev->cdev = NULL;
		return ret;
	}

	/* support high speed hardware */
	acc_highspeed_in_desc.bEndpointAddress =
		acc_fullspeed_in_desc.bEndpointAddress;
	acc_highspeed_out_desc.bEndpointAddress =
		acc_fullspeed_out_desc.bEndpointAddress;

	/* support super speed hardware */
	acc_superspeed_in_desc.bEndpointAddress =
		acc_fullspeed_in_desc.bEndpointAddress;
	acc_superspeed_out_desc.bEndpointAddress =
		acc_fullspeed_out_desc.bEndpointAddress;

	/* support super speed plus hardware */
	acc_superspeedplus_in_desc.bEndpointAddress =
		acc_fullspeed_in_desc.bEndpointAddress;
	acc_superspeedplus_out_desc.bEndpointAddress =
		acc_fullspeed_out_desc.bEndpointAddress;

	ret = hid_register_driver(&acc_hid_driver);
	if (ret) {
		/* Cleanup requests allocated in create_bulk_endpoints() */
		acc_free_all_requests(dev);
		usb_ep_autoconfig_release(dev->ep_in);
		dev->ep_in = NULL;
		usb_ep_autoconfig_release(dev->ep_out);
		dev->ep_out = NULL;
		dev->cdev = NULL;
		return ret;
	}

	DBG(cdev, "%s speed %s: IN/%s, OUT/%s\n",
			gadget_is_dualspeed(c->cdev->gadget) ? "dual" : "full",
			f->name, dev->ep_in->name, dev->ep_out->name);

	return 0;
}

static int acc_function_bind_configfs(struct usb_configuration *c,
			struct usb_function *f)
{
	return __acc_function_bind(c, f, true);
}

static bool kill_all_hid_devices_locked(struct acc_dev *dev)
{
	struct acc_hid_dev *hid;
	struct list_head *entry, *temp;

	list_for_each_safe(entry, temp, &dev->hid_list) {
		hid = list_entry(entry, struct acc_hid_dev, list);
		acc_mark_hid_dead_locked(dev, hid);
	}
	list_for_each_safe(entry, temp, &dev->new_hid_list) {
		hid = list_entry(entry, struct acc_hid_dev, list);
		acc_mark_hid_dead_locked(dev, hid);
	}

	return !list_empty(&dev->dead_hid_list);
}

static bool acc_dead_hid_busy_locked(struct acc_dev *dev)
{
	struct acc_hid_dev *hid;

	list_for_each_entry(hid, &dev->dead_hid_list, list) {
		if (hid->busy || hid->initializing)
			return true;
	}
	return false;
}

static void acc_drain_hid_devices(struct acc_dev *dev, bool force_schedule)
{
	spin_lock_irq(&dev->lock);
	if (kill_all_hid_devices_locked(dev) &&
	    (force_schedule || !dev->cleanup))
		schedule_work(&dev->hid_work);
	wait_event_lock_irq(dev->hid_wq, !acc_dead_hid_busy_locked(dev),
			    dev->lock);
	if (!list_empty(&dev->dead_hid_list) &&
	    (force_schedule || !dev->cleanup))
		schedule_work(&dev->hid_work);
	spin_unlock_irq(&dev->lock);

	flush_work(&dev->hid_work);
}

static void acc_hid_unbind(struct acc_dev *dev)
{
	acc_drain_hid_devices(dev, false);
	hid_unregister_driver(&acc_hid_driver);
}

static void acc_function_unbind(struct usb_configuration *c,
		struct usb_function *f)
{
	struct acc_dev *dev = func_to_dev(f);
	unsigned long flags;

	spin_lock_irqsave(&dev->ep_lock, flags);
	spin_lock(&dev->lock);
	acc_set_disconnected_locked(dev);
	spin_unlock(&dev->lock);

	if (dev->ep_in)
		usb_ep_disable(dev->ep_in);
	if (dev->ep_out)
		usb_ep_disable(dev->ep_out);
	spin_unlock_irqrestore(&dev->ep_lock, flags);

	wake_up(&dev->read_wq);		/* unblock reads on closure */
	wake_up(&dev->write_wq);	/* likewise for writes */

	spin_lock_irq(&dev->lock);
	wait_event_lock_irq(dev->read_wq, !dev->rx_req_busy, dev->lock);
	wait_event_lock_irq(dev->write_wq, !dev->tx_req_busy, dev->lock);
	wait_event_lock_irq(dev->read_wq, !dev->rx_in_flight, dev->lock);
	wait_event_lock_irq(dev->write_wq, !dev->tx_in_flight, dev->lock);
	dev->rx_cached = false;
	spin_unlock_irq(&dev->lock);

	acc_free_all_requests(dev);

	spin_lock_irqsave(&dev->ep_lock, flags);
	if (dev->ep_in) {
		usb_ep_autoconfig_release(dev->ep_in);
		dev->ep_in = NULL;
	}
	if (dev->ep_out) {
		usb_ep_autoconfig_release(dev->ep_out);
		dev->ep_out = NULL;
	}
	dev->cdev = NULL;
	spin_unlock_irqrestore(&dev->ep_lock, flags);

	acc_hid_unbind(dev);
}

static void acc_getprotocol_work(struct work_struct *data)
{
	char *envp[2] = { "ACCESSORY=GETPROTOCOL", NULL };

	kobject_uevent_env(&acc_device.this_device->kobj, KOBJ_CHANGE, envp);
}

static void acc_sendstring_work(struct work_struct *data)
{
	char *envp[2] = { "ACCESSORY=SENDSTRING", NULL };

	kobject_uevent_env(&acc_device.this_device->kobj, KOBJ_CHANGE, envp);
}

static void acc_start_work(struct work_struct *data)
{
	char *envp[2] = { "ACCESSORY=START", NULL };

	kobject_uevent_env(&acc_device.this_device->kobj, KOBJ_CHANGE, envp);
}

static int acc_hid_init(struct acc_hid_dev *hdev)
{
	struct hid_device *hid;
	int ret;

	hid = hid_allocate_device();
	if (IS_ERR(hid))
		return PTR_ERR(hid);

	hid->ll_driver = &acc_hid_ll_driver;
	hid->dev.parent = acc_device.this_device;

	hid->bus = BUS_USB;
	hid->vendor = HID_ANY_ID;
	hid->product = HID_ANY_ID;
	hid->driver_data = hdev;
	ret = hid_add_device(hid);
	if (ret) {
		pr_err("can't add hid device: %d\n", ret);
		hid_destroy_device(hid);
		return ret;
	}

	hdev->hid = hid;
	return 0;
}

static void acc_hid_work(struct work_struct *data)
{
	struct acc_dev *dev = container_of(data, struct acc_dev, hid_work);
	struct list_head *entry, *temp;
	struct acc_hid_dev *hid;
	struct list_head dead_list;
	unsigned long flags;
	unsigned int init_count;

	INIT_LIST_HEAD(&dead_list);

	spin_lock_irqsave(&dev->lock, flags);

	/*
	 * Keep initializing HID devices on new_hid_list so concurrent
	 * disconnect, unregister, or duplicate-ID replacement can still find
	 * and mark them dead while dev->lock is dropped for acc_hid_init().
	 * Bound initializations per work invocation so continuous replacement
	 * cannot pin system_wq or starve dead_hid_list reclamation.
	 */
	for (init_count = 0; init_count < MAX_HID_DEVICES; init_count++) {
		int ret;

		if (dev->cleanup)
			break;

		list_for_each_entry(hid, &dev->new_hid_list, list) {
			if (hid->report_desc_offset == hid->report_desc_len &&
			    !hid->initializing && !hid->dead)
				break;
		}
		if (list_entry_is_head(hid, &dev->new_hid_list, list))
			break;

		hid->initializing = true;
		spin_unlock_irqrestore(&dev->lock, flags);

		ret = acc_hid_init(hid);

		spin_lock_irqsave(&dev->lock, flags);
		hid->initializing = false;
		if (ret || hid->dead) {
			bool dead = hid->dead;

			if (dead)
				dev->dead_hid_count--;
			list_del(&hid->list);
			spin_unlock_irqrestore(&dev->lock, flags);
			if (dead)
				wake_up(&dev->hid_wq);
			if (ret)
				pr_err("can't add HID device %p\n", hid);
			else if (hid->hid)
				hid_destroy_device(hid->hid);
			acc_hid_delete(hid);
			spin_lock_irqsave(&dev->lock, flags);
		} else {
			list_move(&hid->list, &dev->hid_list);
		}
	}

	if (!dev->cleanup) {
		list_for_each_entry(hid, &dev->new_hid_list, list) {
			if (hid->report_desc_offset == hid->report_desc_len &&
			    !hid->initializing && !hid->dead) {
				acc_schedule_hid_work_locked(dev);
				break;
			}
		}
	}

	list_for_each_safe(entry, temp, &dev->dead_hid_list) {
		hid = list_entry(entry, struct acc_hid_dev, list);
		if (!hid->busy && !hid->initializing) {
			dev->dead_hid_count--;
			list_move(&hid->list, &dead_list);
		}
	}

	spin_unlock_irqrestore(&dev->lock, flags);

	/* remove dead HID devices */
	list_for_each_safe(entry, temp, &dead_list) {
		hid = list_entry(entry, struct acc_hid_dev, list);
		list_del(&hid->list);
		if (hid->hid)
			hid_destroy_device(hid->hid);
		acc_hid_delete(hid);
	}
}

static int acc_function_set_alt(struct usb_function *f,
		unsigned int intf, unsigned int alt)
{
	struct acc_dev *dev = func_to_dev(f);
	struct usb_composite_dev *cdev = f->config->cdev;
	unsigned long flags;
	int ret;

	DBG(cdev, "intf: %d alt: %d\n", intf, alt);

	spin_lock_irqsave(&dev->ep_lock, flags);
	spin_lock(&dev->lock);
	WRITE_ONCE(dev->online, false);
	dev->rx_cached = false;
	dev->rx_epoch++;
	spin_unlock(&dev->lock);

	if (!dev->ep_in || !dev->ep_out) {
		ret = -ENODEV;
		goto err_unlock;
	}

	usb_ep_disable(dev->ep_in);
	usb_ep_disable(dev->ep_out);

	ret = config_ep_by_speed(cdev->gadget, f, dev->ep_in);
	if (ret)
		goto err_unlock;

	ret = usb_ep_enable(dev->ep_in);
	if (ret)
		goto err_unlock;

	ret = config_ep_by_speed(cdev->gadget, f, dev->ep_out);
	if (ret)
		goto err_disable_in;

	ret = usb_ep_enable(dev->ep_out);
	if (ret)
		goto err_disable_in;

	spin_lock(&dev->lock);
	dev->rx_cached = false;
	WRITE_ONCE(dev->online, true);
	spin_unlock(&dev->lock);
	spin_unlock_irqrestore(&dev->ep_lock, flags);

	/* readers may be blocked waiting for us to go online */
	wake_up(&dev->read_wq);
	return 0;

err_disable_in:
	usb_ep_disable(dev->ep_in);
err_unlock:
	spin_unlock_irqrestore(&dev->ep_lock, flags);
	wake_up(&dev->read_wq);
	wake_up(&dev->write_wq);
	return ret;
}

static void acc_function_disable(struct usb_function *f)
{
	struct acc_dev *dev = func_to_dev(f);
	struct usb_composite_dev *cdev = dev->cdev;
	unsigned long flags;

	spin_lock_irqsave(&dev->ep_lock, flags);
	spin_lock(&dev->lock);
	WRITE_ONCE(dev->online, false);
	dev->rx_cached = false;
	dev->rx_epoch++;
	spin_unlock(&dev->lock);

	if (dev->ep_in)
		usb_ep_disable(dev->ep_in);
	if (dev->ep_out)
		usb_ep_disable(dev->ep_out);
	spin_unlock_irqrestore(&dev->ep_lock, flags);

	/* readers and writers may be blocked */
	wake_up(&dev->read_wq);
	wake_up(&dev->write_wq);

	if (cdev)
		DBG(cdev, "%s disabled\n", dev->function.name);
}

static int acc_init(void)
{
	struct acc_dev *dev;
	int ret;
	unsigned long flags;

	mutex_lock(&acc_init_lock);
	if (acc_dev_instance) {
		mutex_unlock(&acc_init_lock);
		return -EBUSY;
	}
	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev) {
		mutex_unlock(&acc_init_lock);
		return -ENOMEM;
	}

	spin_lock_init(&dev->ep_lock);
	spin_lock_init(&dev->lock);
	init_waitqueue_head(&dev->read_wq);
	init_waitqueue_head(&dev->write_wq);
	init_waitqueue_head(&dev->hid_wq);
	INIT_LIST_HEAD(&dev->open_files);
	INIT_LIST_HEAD(&dev->tx_idle);
	INIT_LIST_HEAD(&dev->hid_list);
	INIT_LIST_HEAD(&dev->new_hid_list);
	INIT_LIST_HEAD(&dev->dead_hid_list);
	INIT_DELAYED_WORK(&dev->start_work, acc_start_work);
	INIT_WORK(&dev->hid_work, acc_hid_work);
	INIT_WORK(&dev->getprotocol_work, acc_getprotocol_work);
	INIT_WORK(&dev->sendstring_work, acc_sendstring_work);

	kref_init(&dev->kref);

	ret = misc_register(&acc_device);
	if (ret) {
		kfree(dev);
		mutex_unlock(&acc_init_lock);
		pr_err("USB accessory gadget driver failed to initialize\n");
		return ret;
	}

	spin_lock_irqsave(&acc_dev_instance_lock, flags);
	acc_dev_instance = dev;
	spin_unlock_irqrestore(&acc_dev_instance_lock, flags);
	mutex_unlock(&acc_init_lock);

	return 0;
}

void android_acc_disconnect(void)
{
	struct acc_dev *dev = get_acc_dev();
	unsigned long flags;

	if (!dev)
		return;

	spin_lock_irqsave(&dev->lock, flags);
	acc_set_disconnected_locked(dev);
	/* unregister all HID devices if USB is disconnected */
	if (kill_all_hid_devices_locked(dev))
		acc_schedule_hid_work_locked(dev);
	spin_unlock_irqrestore(&dev->lock, flags);

	wake_up(&dev->read_wq);
	wake_up(&dev->write_wq);
	put_acc_dev(dev);
}

void android_acc_reset(void)
{
	struct acc_dev *dev = get_acc_dev();
	unsigned long flags;

	if (!dev)
		return;

	spin_lock_irqsave(&dev->lock, flags);
	WRITE_ONCE(dev->online, false);
	dev->rx_cached = false;
	dev->rx_epoch++;
	if (kill_all_hid_devices_locked(dev))
		acc_schedule_hid_work_locked(dev);
	spin_unlock_irqrestore(&dev->lock, flags);

	wake_up(&dev->read_wq);
	wake_up(&dev->write_wq);
	put_acc_dev(dev);
}

static bool acc_hid_lists_empty_locked(struct acc_dev *dev)
{
	return list_empty(&dev->hid_list) &&
	       list_empty(&dev->new_hid_list) &&
	       list_empty(&dev->dead_hid_list);
}

static void acc_cleanup(void)
{
	struct acc_dev *dev;
	unsigned long flags;

	mutex_lock(&acc_init_lock);
	spin_lock_irqsave(&acc_dev_instance_lock, flags);
	dev = acc_dev_instance;
	acc_dev_instance = NULL;
	spin_unlock_irqrestore(&acc_dev_instance_lock, flags);
	if (!dev) {
		mutex_unlock(&acc_init_lock);
		return;
	}

	spin_lock_irqsave(&dev->lock, flags);
	dev->cleanup = true;
	acc_set_disconnected_locked(dev);
	spin_unlock_irqrestore(&dev->lock, flags);

	wake_up(&dev->read_wq);
	wake_up(&dev->write_wq);

	/* Drain any registered or pending HID devices while parent is live */
	for (;;) {
		bool empty;

		acc_drain_hid_devices(dev, true);

		spin_lock_irq(&dev->lock);
		empty = acc_hid_lists_empty_locked(dev);
		spin_unlock_irq(&dev->lock);
		if (empty)
			break;
	}

	cancel_delayed_work_sync(&dev->start_work);
	cancel_work_sync(&dev->getprotocol_work);
	cancel_work_sync(&dev->sendstring_work);
	cancel_work_sync(&dev->hid_work);

	misc_deregister(&acc_device);
	put_acc_dev(dev); /* Pairs with kref_init() in acc_init() */
	mutex_unlock(&acc_init_lock);
}
static struct acc_instance *to_acc_instance(struct config_item *item)
{
	return container_of(to_config_group(item), struct acc_instance,
		func_inst.group);
}

static void acc_attr_release(struct config_item *item)
{
	struct acc_instance *fi_acc = to_acc_instance(item);

	usb_put_function_instance(&fi_acc->func_inst);
}

static struct configfs_item_operations acc_item_ops = {
	.release        = acc_attr_release,
};

static struct config_item_type acc_func_type = {
	.ct_item_ops    = &acc_item_ops,
	.ct_owner       = THIS_MODULE,
};

static struct acc_instance *to_fi_acc(struct usb_function_instance *fi)
{
	return container_of(fi, struct acc_instance, func_inst);
}

static int acc_set_inst_name(struct usb_function_instance *fi,
		const char *name)
{
	struct acc_instance *fi_acc;
	char *ptr;
	int name_len;

	name_len = strlen(name) + 1;
	if (name_len > MAX_INST_NAME_LEN)
		return -ENAMETOOLONG;

	ptr = kstrndup(name, name_len, GFP_KERNEL);
	if (!ptr)
		return -ENOMEM;

	fi_acc = to_fi_acc(fi);
	fi_acc->name = ptr;
	return 0;
}

static void acc_free_inst(struct usb_function_instance *fi)
{
	struct acc_instance *fi_acc;

	fi_acc = to_fi_acc(fi);
	kfree(fi_acc->name);
	acc_cleanup();
	kfree(fi_acc);
}

static struct usb_function_instance *acc_alloc_inst(void)
{
	struct acc_instance *fi_acc;
	int err;

	fi_acc = kzalloc(sizeof(*fi_acc), GFP_KERNEL);
	if (!fi_acc)
		return ERR_PTR(-ENOMEM);
	fi_acc->func_inst.set_inst_name = acc_set_inst_name;
	fi_acc->func_inst.free_func_inst = acc_free_inst;

	err = acc_init();
	if (err) {
		kfree(fi_acc);
		return ERR_PTR(err);
	}

	config_group_init_type_name(&fi_acc->func_inst.group,
					"", &acc_func_type);
	return  &fi_acc->func_inst;
}

static void acc_free(struct usb_function *f)
{
	struct acc_dev *dev = func_to_dev(f);
	unsigned long flags;

	spin_lock_irqsave(&dev->lock, flags);
	dev->func_allocated = false;
	spin_unlock_irqrestore(&dev->lock, flags);

	put_acc_dev(dev);
}

bool __acc_req_match(const struct usb_ctrlrequest *ctrl)
{
	struct acc_dev *dev = get_acc_dev();
	u8 bRequestType = ctrl->bRequestType;
	u8 bRequest = ctrl->bRequest;
	bool ret = false;

	/*
	 * If instance is not created which is the case in power off charging
	 * mode, dev will be NULL. Hence return error if it is the case.
	 */
	if (!dev)
		return false;

	if (bRequestType == (USB_DIR_OUT | USB_TYPE_VENDOR)) {
		switch (bRequest) {
		case ACCESSORY_START:
		case ACCESSORY_SEND_STRING:
		case ACCESSORY_SET_AUDIO_MODE:
		case ACCESSORY_REGISTER_HID:
		case ACCESSORY_UNREGISTER_HID:
		case ACCESSORY_SET_HID_REPORT_DESC:
		case ACCESSORY_SEND_HID_EVENT:
			ret = true;
			break;
		default:
			ret = false;
		}
	} else if ((bRequestType == (USB_DIR_IN | USB_TYPE_VENDOR)) &&
			(bRequest == ACCESSORY_GET_PROTOCOL))
		ret = true;

	put_acc_dev(dev);
	return ret;
}

static bool acc_req_match(struct usb_function *f,
		const struct usb_ctrlrequest *ctrl, bool config)
{
	return __acc_req_match(ctrl);
}

bool android_acc_req_match_composite(struct usb_composite_dev *cdev,
		const struct usb_ctrlrequest *ctrl)
{
	return __acc_req_match(ctrl);
}

static int __acc_setup(struct usb_composite_dev *cdev,
		const struct usb_ctrlrequest *ctrl)
{
	struct acc_dev *dev = get_acc_dev();
	void (*orig_complete)(struct usb_ep *ep, struct usb_request *req);
	void *orig_context;
	int value = -EOPNOTSUPP;
	struct acc_hid_dev *hid;
	int offset;
	u8 bRequestType = ctrl->bRequestType;
	u8 bRequest = ctrl->bRequest;
	u16 wIndex = le16_to_cpu(ctrl->wIndex);
	u16 wValue = le16_to_cpu(ctrl->wValue);
	u16 wLength = le16_to_cpu(ctrl->wLength);
	unsigned long flags;

	/*
	 * If instance is not created which is the case in power off charging
	 * mode, dev will be NULL. Hence return error if it is the case.
	 */
	if (!dev)
		return -ENODEV;

	orig_complete = cdev->req->complete;
	orig_context = cdev->req->context;

	if (bRequestType == (USB_DIR_OUT | USB_TYPE_VENDOR)) {
		if (bRequest == ACCESSORY_START) {
			spin_lock_irqsave(&dev->lock, flags);
			dev->start_requested = 1;
			if (!dev->cleanup)
				schedule_delayed_work(&dev->start_work,
						      msecs_to_jiffies(10));
			spin_unlock_irqrestore(&dev->lock, flags);
			value = 0;
		} else if (bRequest == ACCESSORY_SEND_STRING) {
			cdev->req->context = (void *)(uintptr_t)(wIndex + 1);
			cdev->req->complete = acc_complete_set_string;
			value = wLength;
		} else if (bRequest == ACCESSORY_SET_AUDIO_MODE &&
				wIndex == 0 && wLength == 0) {
			spin_lock_irqsave(&dev->lock, flags);
			dev->audio_mode = wValue;
			spin_unlock_irqrestore(&dev->lock, flags);
			value = 0;
		} else if (bRequest == ACCESSORY_REGISTER_HID) {
			value = acc_register_hid(dev, wValue, wIndex);
		} else if (bRequest == ACCESSORY_UNREGISTER_HID) {
			value = acc_unregister_hid(dev, wValue);
		} else if (bRequest == ACCESSORY_SET_HID_REPORT_DESC) {
			if (!wLength) {
				value = -EINVAL;
				goto err;
			}
			offset = wIndex;
			spin_lock_irqsave(&dev->lock, flags);
			hid = acc_hid_get_locked(&dev->new_hid_list, wValue);
			if (!hid || hid->initializing || hid->dead ||
			    offset != hid->report_desc_offset ||
			    offset + wLength > hid->report_desc_len) {
				spin_unlock_irqrestore(&dev->lock, flags);
				value = -EINVAL;
				goto err;
			}
			cdev->req->context = (void *)(uintptr_t)hid->token;
			cdev->req->complete = acc_complete_set_hid_report_desc;
			spin_unlock_irqrestore(&dev->lock, flags);
			value = wLength;
		} else if (bRequest == ACCESSORY_SEND_HID_EVENT) {
			if (!wLength) {
				value = -EINVAL;
				goto err;
			}
			spin_lock_irqsave(&dev->lock, flags);
			hid = acc_hid_get_locked(&dev->hid_list, wValue);
			if (!hid || hid->dead) {
				spin_unlock_irqrestore(&dev->lock, flags);
				value = -EINVAL;
				goto err;
			}
			cdev->req->context = (void *)(uintptr_t)hid->token;
			cdev->req->complete = acc_complete_send_hid_event;
			spin_unlock_irqrestore(&dev->lock, flags);
			value = wLength;
		}
	} else if (bRequestType == (USB_DIR_IN | USB_TYPE_VENDOR)) {
		if (bRequest == ACCESSORY_GET_PROTOCOL) {
			*(__le16 *)cdev->req->buf =
				cpu_to_le16(PROTOCOL_VERSION);
			value = min_t(int, wLength, sizeof(u16));
			spin_lock_irqsave(&dev->lock, flags);
			/* clear strings left over from a previous session */
			memset(dev->manufacturer, 0,
					sizeof(dev->manufacturer));
			memset(dev->model, 0, sizeof(dev->model));
			memset(dev->description, 0, sizeof(dev->description));
			memset(dev->version, 0, sizeof(dev->version));
			memset(dev->uri, 0, sizeof(dev->uri));
			memset(dev->serial, 0, sizeof(dev->serial));
			dev->start_requested = 0;
			dev->audio_mode = 0;
			if (!dev->cleanup)
				schedule_work(&dev->getprotocol_work);
			spin_unlock_irqrestore(&dev->lock, flags);
		}
	}

	if (value >= 0) {
		cdev->req->zero = 0;
		cdev->req->length = value;
		cdev->setup_pending = true;
		value = usb_ep_queue(cdev->gadget->ep0, cdev->req, GFP_ATOMIC);
		if (value < 0) {
			cdev->setup_pending = false;
			cdev->req->length = 0;
			ERROR(cdev, "setup response queue error\n");
		}
	}

err:
	if (value < 0) {
		cdev->req->complete = orig_complete;
		cdev->req->context = orig_context;
	}
	if (value == -EOPNOTSUPP)
		DBG(cdev,
		"unknown class-specific ctrl req %02x.%02x v%04x i%04x l%u\n",
			ctrl->bRequestType, ctrl->bRequest,
			wValue, wIndex, wLength);
	put_acc_dev(dev);
	return value;
}

int android_acc_setup_composite(struct usb_composite_dev *cdev,
			      const struct usb_ctrlrequest *ctrl)
{
	u16 w_length = le16_to_cpu(ctrl->wLength);

	if (w_length > USB_COMP_EP0_BUFSIZ) {
		if (ctrl->bRequestType & USB_DIR_IN) {
			/*
			 * Cast away the const, we are going to overwrite on
			 * purpose.
			 */
			__le16 *temp = (__le16 *)&ctrl->wLength;

			*temp = cpu_to_le16(USB_COMP_EP0_BUFSIZ);
			w_length = USB_COMP_EP0_BUFSIZ;
		} else {
			return -EINVAL;
		}
	}
	return __acc_setup(cdev, ctrl);
}

static int acc_setup(struct usb_function *f,
			const struct usb_ctrlrequest *ctrl)
{
	if (f->config != NULL && f->config->cdev != NULL)
		return __acc_setup(f->config->cdev, ctrl);
	else
		return -ENODEV;
}

static struct usb_function *acc_alloc(struct usb_function_instance *fi)
{
	struct acc_dev *dev = get_acc_dev();
	unsigned long flags;

	if (!dev)
		return ERR_PTR(-ENODEV);

	spin_lock_irqsave(&dev->lock, flags);
	if (dev->cleanup) {
		spin_unlock_irqrestore(&dev->lock, flags);
		put_acc_dev(dev);
		return ERR_PTR(-ENODEV);
	}
	if (dev->func_allocated) {
		spin_unlock_irqrestore(&dev->lock, flags);
		put_acc_dev(dev);
		return ERR_PTR(-EBUSY);
	}
	dev->func_allocated = true;
	spin_unlock_irqrestore(&dev->lock, flags);

	memset(&dev->function, 0, sizeof(dev->function));
	dev->function.name = "accessory";
	dev->function.strings = acc_strings;
	dev->function.fs_descriptors = fs_acc_descs;
	dev->function.hs_descriptors = hs_acc_descs;
	dev->function.ss_descriptors = ss_acc_descs;
	dev->function.ssp_descriptors = ssp_acc_descs;
	dev->function.bind = acc_function_bind_configfs;
	dev->function.unbind = acc_function_unbind;
	dev->function.set_alt = acc_function_set_alt;
	dev->function.disable = acc_function_disable;
	dev->function.free_func = acc_free;
	dev->function.req_match = acc_req_match;
	dev->function.setup = acc_setup;

	return &dev->function;
}
DECLARE_USB_FUNCTION_INIT(accessory, acc_alloc_inst, acc_alloc);
MODULE_LICENSE("GPL");
