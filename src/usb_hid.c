#include <raw_hid/raw_hid.h>
#include <raw_hid/events.h>

#include <zmk/usb.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

/* Matches the BLE queue depth in hog.c. A single key press can raise several
 * uplinks back to back (for example KEY_PRESS plus HOST_ACTION), and the USB
 * interrupt IN endpoint accepts only one report at a time. */
#define RAW_HID_USB_QUEUE_DEPTH 8
#define RAW_HID_USB_RETRY_DELAY_MS 10
/* Longest we assume a handed-off transfer can take before in_ready_cb runs. */
#define RAW_HID_USB_TX_TIMEOUT_MS 30
/* How long to keep retrying while the USB HID endpoint is unavailable. Uplinks
 * are best-effort, so give up instead of rescheduling this work forever. */
#define RAW_HID_USB_NOT_READY_TIMEOUT_MS 1000

static const struct device *raw_hid_dev;

static K_SEM_DEFINE(hid_sem, 1, 1);
K_MSGQ_DEFINE(raw_usb_msgq, CONFIG_RAW_HID_REPORT_SIZE, RAW_HID_USB_QUEUE_DEPTH, 4);
/* Owned by the send work handler until in_ready_cb reports the transfer done. */
static uint8_t report[CONFIG_RAW_HID_REPORT_SIZE];
static bool report_pending;
static int64_t tx_deadline;
static int64_t not_ready_since;

static void raw_usb_send_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(raw_usb_send_work, raw_usb_send_work_handler);

static void in_ready_cb(const struct device *dev) {
    k_sem_give(&hid_sem);
    k_work_reschedule(&raw_usb_send_work, K_NO_WAIT);
}

#define HID_GET_REPORT_TYPE_MASK 0xff00
#define HID_GET_REPORT_ID_MASK 0x00ff

#define HID_REPORT_TYPE_INPUT 0x100
#define HID_REPORT_TYPE_OUTPUT 0x200
#define HID_REPORT_TYPE_FEATURE 0x300

static int get_report_cb(const struct device *dev, struct usb_setup_packet *setup, int32_t *len,
                         uint8_t **data) {
    return 0;
}

static int set_report_cb(const struct device *dev, struct usb_setup_packet *setup, int32_t *len,
                         uint8_t **data) {
    if ((setup->wValue & HID_GET_REPORT_TYPE_MASK) != HID_REPORT_TYPE_OUTPUT &&
        (setup->wValue & HID_GET_REPORT_TYPE_MASK) != HID_REPORT_TYPE_FEATURE) {
        LOG_ERR("[# raw-hid #] Set: Unsupported report type %d requested",
                (setup->wValue & HID_GET_REPORT_TYPE_MASK) >> 8);
        return -ENOTSUP;
    }

    uint8_t *payload = *data;
    int32_t payload_len = *len;

    if (*len == CONFIG_RAW_HID_REPORT_SIZE + 1 && (*data)[0] == 0x00 &&
        (*data)[1] == 'H' && (*data)[2] == 'L') {
        payload = *data + 1;
        payload_len = CONFIG_RAW_HID_REPORT_SIZE;
    }

    LOG_INF("USB - Received Raw HID report of length %i", payload_len);
    LOG_HEXDUMP_DBG(payload, payload_len, "USB - Received Raw HID report");
    raise_raw_hid_received_event(
        (struct raw_hid_received_event){.data = payload, .length = payload_len});

    return 0;
}

static const struct hid_ops ops = {
    .int_in_ready = in_ready_cb,
    .get_report = get_report_cb,
    .set_report = set_report_cb,
};

static void drop_queued_reports(void) {
    uint8_t discard[CONFIG_RAW_HID_REPORT_SIZE];

    while (k_msgq_get(&raw_usb_msgq, discard, K_NO_WAIT) == 0) {
    }
    report_pending = false;
    not_ready_since = 0;
}

static void raw_usb_send_work_handler(struct k_work *work) {
    ARG_UNUSED(work);

    if (raw_hid_dev == NULL) {
        /* Built without the USB Raw HID interface (no raw_hid_adapter shield,
         * so CONFIG_USB_HID_DEVICE_COUNT leaves HID_1 undefined). Nothing can
         * be sent over USB; drop whatever was queued rather than dereference
         * a NULL device below. */
        drop_queued_reports();
        return;
    }

    if (k_sem_take(&hid_sem, K_NO_WAIT) != 0) {
        const int64_t remaining = tx_deadline - k_uptime_get();
        if (remaining > 0) {
            /* A transfer is still in flight; in_ready_cb resubmits this work
             * as soon as it completes. Re-arm the timeout as a safety net. */
            k_work_reschedule(&raw_usb_send_work, K_MSEC(remaining));
            return;
        }

        /* The completion callback never arrived, for example because the host
         * stopped polling or the cable was pulled. Recover the semaphore
         * instead of wedging the queue for good. */
        LOG_WRN("USB - Raw HID transfer did not complete in %d ms; recovering",
                RAW_HID_USB_TX_TIMEOUT_MS);
        k_sem_give(&hid_sem);
        k_work_reschedule(&raw_usb_send_work, K_NO_WAIT);
        return;
    }

    if (!report_pending) {
        if (k_msgq_get(&raw_usb_msgq, report, K_NO_WAIT) != 0) {
            k_sem_give(&hid_sem);
            return;
        }
        report_pending = true;
    }

    if (!zmk_usb_is_hid_ready()) {
        const int64_t now = k_uptime_get();

        if (not_ready_since == 0) {
            not_ready_since = now;
        } else if (now - not_ready_since > RAW_HID_USB_NOT_READY_TIMEOUT_MS) {
            /* The cable is out, or the host never configured the interface.
             * Retrying at RAW_HID_USB_RETRY_DELAY_MS forever would keep this
             * work item running on the system workqueue for as long as the
             * device is up. */
            LOG_DBG("USB - HID endpoint unavailable; dropping queued reports");
            drop_queued_reports();
            k_sem_give(&hid_sem);
            return;
        }

        k_sem_give(&hid_sem);
        k_work_reschedule(&raw_usb_send_work, K_MSEC(RAW_HID_USB_RETRY_DELAY_MS));
        return;
    }

    not_ready_since = 0;

    LOG_INF("USB - Sending Raw HID report type 0x%02x", report[3]);
    LOG_HEXDUMP_DBG(report, CONFIG_RAW_HID_REPORT_SIZE, "USB - Sending Raw HID report");

    int err = hid_int_ep_write(raw_hid_dev, report, CONFIG_RAW_HID_REPORT_SIZE, NULL);
    if (err) {
        LOG_ERR("Failed to send report: %i", err);
        k_sem_give(&hid_sem);
        k_work_reschedule(&raw_usb_send_work, K_MSEC(RAW_HID_USB_RETRY_DELAY_MS));
        return;
    }

    /* The USB stack owns report[] until in_ready_cb releases hid_sem. */
    report_pending = false;
    tx_deadline = k_uptime_get() + RAW_HID_USB_TX_TIMEOUT_MS;
    k_work_reschedule(&raw_usb_send_work, K_MSEC(RAW_HID_USB_TX_TIMEOUT_MS));
}

static void send_report(const uint8_t *data, uint8_t len) {
    uint8_t queued_report[CONFIG_RAW_HID_REPORT_SIZE] = {0};

    if (raw_hid_dev == NULL || !zmk_usb_is_hid_ready()) {
        /* Best-effort: a packet the host cannot receive is dropped here rather
         * than filling the queue and driving the retry loop. */
        return;
    }

    memcpy(queued_report, data, MIN(len, sizeof(queued_report)));

    int err = k_msgq_put(&raw_usb_msgq, queued_report, K_NO_WAIT);
    if (err) {
        LOG_WRN("USB - Raw HID send queue full, dropping type 0x%02x: %d", queued_report[3], err);
        return;
    }

    k_work_reschedule(&raw_usb_send_work, K_NO_WAIT);
}

static int raw_hid_sent_event_listener(const zmk_event_t *eh) {
    struct raw_hid_sent_event *event = as_raw_hid_sent_event(eh);
    if (event) {
        send_report(event->data, event->length);
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(usb_process_raw_hid_sent_event, raw_hid_sent_event_listener);
ZMK_SUBSCRIPTION(usb_process_raw_hid_sent_event, raw_hid_sent_event);

static int raw_hid_init(void) {
    raw_hid_dev = device_get_binding(CONFIG_RAW_HID_DEVICE);
    if (raw_hid_dev == NULL) {
        LOG_ERR("Unable to locate HID device");
        return -EINVAL;
    }

    usb_hid_register_device(raw_hid_dev, raw_hid_report_desc, sizeof(raw_hid_report_desc), &ops);

    usb_hid_init(raw_hid_dev);

    return 0;
}

SYS_INIT(raw_hid_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
