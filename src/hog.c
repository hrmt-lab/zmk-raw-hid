#include <raw_hid/raw_hid.h>
#include <raw_hid/events.h>

#include <zmk/ble.h>

#include <zephyr/bluetooth/gatt.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

enum {
    HIDS_REMOTE_WAKE = BIT(0),
    HIDS_NORMALLY_CONNECTABLE = BIT(1),
};

struct hids_info {
    uint16_t version; /* version number of base USB HID Specification */
    uint8_t code;     /* country HID Device hardware is localized for. */
    uint8_t flags;
} __packed;

struct hids_report {
    uint8_t id;   /* report id */
    uint8_t type; /* report type */
} __packed;

static struct hids_info info = {
    .version = 0x0000,
    .code = 0x00,
    .flags = HIDS_NORMALLY_CONNECTABLE | HIDS_REMOTE_WAKE,
};

enum {
    HIDS_INPUT = 0x01,
    HIDS_OUTPUT = 0x02,
    HIDS_FEATURE = 0x03,
};

static struct hids_report raw_hid_report_output = {
    .id = 0x00,
    .type = HIDS_OUTPUT,
};

static struct hids_report raw_hid_report_input = {
    .id = 0x00,
    .type = HIDS_INPUT,
};

static uint8_t ctrl_point;

/* Last report seen in each direction. HOGP hosts read every Report
 * characteristic while they build the HID device; a characteristic that
 * advertises BT_GATT_CHRC_READ but has a NULL read callback answers
 * ATT_ERROR_READ_NOT_PERMITTED, because bt_gatt_check_perm() rejects any
 * readable attribute whose attr->read is NULL. ZMK's own hog.c backs every
 * report characteristic with a real read callback; match that here. */
static uint8_t last_input_report[CONFIG_RAW_HID_REPORT_SIZE];
static uint8_t last_output_report[CONFIG_RAW_HID_REPORT_SIZE];

static K_SEM_DEFINE(hid_sem, 1, 1);
K_MSGQ_DEFINE(raw_hog_msgq, CONFIG_RAW_HID_REPORT_SIZE, 8, 4);
static uint8_t report[CONFIG_RAW_HID_REPORT_SIZE];
static struct bt_gatt_notify_params notify_params;
static struct k_work raw_hog_send_work;
struct k_work_q raw_hog_work_q;

static void notify_complete_cb(struct bt_conn *conn, void *user_data);

static ssize_t read_hids_info(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                              uint16_t len, uint16_t offset) {
    return bt_gatt_attr_read(conn, attr, buf, len, offset, attr->user_data,
                             sizeof(struct hids_info));
}

static ssize_t read_hids_report_ref(struct bt_conn *conn, const struct bt_gatt_attr *attr,
                                    void *buf, uint16_t len, uint16_t offset) {
    return bt_gatt_attr_read(conn, attr, buf, len, offset, attr->user_data,
                             sizeof(struct hids_report));
}

static ssize_t read_hids_raw_hid_report_map(struct bt_conn *conn, const struct bt_gatt_attr *attr,
                                            void *buf, uint16_t len, uint16_t offset) {
    return bt_gatt_attr_read(conn, attr, buf, len, offset, raw_hid_report_desc,
                             sizeof(raw_hid_report_desc));
}

static ssize_t write_hids_raw_hid_report(struct bt_conn *conn, const struct bt_gatt_attr *attr,
                                         const void *buf, uint16_t len, uint16_t offset,
                                         uint8_t flags) {
    if (offset != 0) {
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
    }

    uint8_t *data = (uint8_t *)buf;
    uint8_t *payload = data;
    uint16_t payload_len = len;

    if (len == CONFIG_RAW_HID_REPORT_SIZE + 1 && data[0] == 0x00 && data[1] == 'H' &&
        data[2] == 'L') {
        payload = data + 1;
        payload_len = CONFIG_RAW_HID_REPORT_SIZE;
    }

    memset(last_output_report, 0, sizeof(last_output_report));
    memcpy(last_output_report, payload, MIN(payload_len, sizeof(last_output_report)));

    LOG_INF("BT - Received Raw HID report of length %i", payload_len);
    LOG_HEXDUMP_DBG(payload, payload_len, "BT - Received Raw HID report");
    raise_raw_hid_received_event(
        (struct raw_hid_received_event){.data = payload, .length = payload_len});

    return len;
}

static ssize_t write_ctrl_point(struct bt_conn *conn, const struct bt_gatt_attr *attr,
                                const void *buf, uint16_t len, uint16_t offset, uint8_t flags) {
    uint8_t *value = attr->user_data;

    if (offset + len > sizeof(ctrl_point)) {
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
    }

    memcpy(value + offset, buf, len);

    return len;
}

static ssize_t read_hids_raw_hid_input_report(struct bt_conn *conn,
                                              const struct bt_gatt_attr *attr, void *buf,
                                              uint16_t len, uint16_t offset) {
    return bt_gatt_attr_read(conn, attr, buf, len, offset, last_input_report,
                             sizeof(last_input_report));
}

static ssize_t read_hids_raw_hid_output_report(struct bt_conn *conn,
                                               const struct bt_gatt_attr *attr, void *buf,
                                               uint16_t len, uint16_t offset) {
    return bt_gatt_attr_read(conn, attr, buf, len, offset, last_output_report,
                             sizeof(last_output_report));
}

/* HID Service Declaration */
BT_GATT_SERVICE_DEFINE(
    raw_hog_svc, BT_GATT_PRIMARY_SERVICE(BT_UUID_HIDS),

    BT_GATT_CHARACTERISTIC(BT_UUID_HIDS_INFO, BT_GATT_CHRC_READ, BT_GATT_PERM_READ, read_hids_info,
                           NULL, &info),

    BT_GATT_CHARACTERISTIC(BT_UUID_HIDS_REPORT_MAP, BT_GATT_CHRC_READ, BT_GATT_PERM_READ_ENCRYPT,
                           read_hids_raw_hid_report_map, NULL, NULL),

    // send to host
    BT_GATT_CHARACTERISTIC(BT_UUID_HIDS_REPORT, BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_READ_ENCRYPT, read_hids_raw_hid_input_report, NULL, NULL),
    BT_GATT_CCC(NULL, BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT),
    BT_GATT_DESCRIPTOR(BT_UUID_HIDS_REPORT_REF, BT_GATT_PERM_READ_ENCRYPT, read_hids_report_ref,
                       NULL, &raw_hid_report_input),

    // receive from host
    BT_GATT_CHARACTERISTIC(BT_UUID_HIDS_REPORT,
                           BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE | BT_GATT_CHRC_WRITE_WITHOUT_RESP,
                           BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT,
                           read_hids_raw_hid_output_report, write_hids_raw_hid_report, NULL),
    BT_GATT_DESCRIPTOR(BT_UUID_HIDS_REPORT_REF, BT_GATT_PERM_READ_ENCRYPT, read_hids_report_ref,
                       NULL, &raw_hid_report_output),

    BT_GATT_CHARACTERISTIC(BT_UUID_HIDS_CTRL_POINT, BT_GATT_CHRC_WRITE_WITHOUT_RESP,
                           BT_GATT_PERM_WRITE, NULL, write_ctrl_point, &ctrl_point));

static void raw_hog_send_work_handler(struct k_work *work) {
    ARG_UNUSED(work);

    int err = k_sem_take(&hid_sem, K_NO_WAIT);
    if (err) {
        return;
    }

    err = k_msgq_get(&raw_hog_msgq, report, K_NO_WAIT);
    if (err) {
        k_sem_give(&hid_sem);
        return;
    }

    struct bt_conn *conn = zmk_ble_active_profile_conn();
    if (conn == NULL) {
        LOG_ERR("Not connected to active profile");
        k_sem_give(&hid_sem);
        k_work_submit_to_queue(&raw_hog_work_q, &raw_hog_send_work);
        return;
    }

    memcpy(last_input_report, report, sizeof(last_input_report));

    LOG_INF("BT - Sending Raw HID report type 0x%02x", report[3]);
    LOG_HEXDUMP_DBG(report, CONFIG_RAW_HID_REPORT_SIZE, "BT - Sending Raw HID report");

    notify_params = (struct bt_gatt_notify_params){
        .attr = &raw_hog_svc.attrs[5],
        .data = report,
        .len = sizeof(report),
        .func = notify_complete_cb,
    };

    err = bt_gatt_notify_cb(conn, &notify_params);
    LOG_DBG("BT - Raw HID notify type 0x%02x returned %d", report[3], err);
    if (err == -EPERM) {
        bt_conn_set_security(conn, BT_SECURITY_L2);
        k_sem_give(&hid_sem);
        k_work_submit_to_queue(&raw_hog_work_q, &raw_hog_send_work);
    } else if (err) {
        LOG_ERR("Error notifying %d", err);
        k_sem_give(&hid_sem);
        k_work_submit_to_queue(&raw_hog_work_q, &raw_hog_send_work);
    }

    bt_conn_unref(conn);
}

static void notify_complete_cb(struct bt_conn *conn, void *user_data) {
    k_sem_give(&hid_sem);
    k_work_submit_to_queue(&raw_hog_work_q, &raw_hog_send_work);
}

static void send_report(const uint8_t *data, uint8_t len) {
    uint8_t queued_report[CONFIG_RAW_HID_REPORT_SIZE] = {0};

    memcpy(queued_report, data, MIN(len, sizeof(queued_report)));

    int err = k_msgq_put(&raw_hog_msgq, queued_report, K_NO_WAIT);
    if (err) {
        LOG_WRN("BT - Raw HID notify queue full, dropping type 0x%02x: %d", queued_report[3], err);
        return;
    }

    k_work_submit_to_queue(&raw_hog_work_q, &raw_hog_send_work);
}

static int raw_hid_sent_event_listener(const zmk_event_t *eh) {
    struct raw_hid_sent_event *event = as_raw_hid_sent_event(eh);
    if (event) {
        send_report(event->data, event->length);
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(bt_process_raw_hid_sent_event, raw_hid_sent_event_listener);
ZMK_SUBSCRIPTION(bt_process_raw_hid_sent_event, raw_hid_sent_event);

K_THREAD_STACK_DEFINE(raw_hog_q_stack, CONFIG_ZMK_BLE_THREAD_STACK_SIZE);

static int raw_hog_init(void) {

    static const struct k_work_queue_config queue_config = {.name = "HID Over GATT Send Work"};
    k_work_init(&raw_hog_send_work, raw_hog_send_work_handler);
    k_work_queue_start(&raw_hog_work_q, raw_hog_q_stack, K_THREAD_STACK_SIZEOF(raw_hog_q_stack),
                       CONFIG_ZMK_BLE_THREAD_PRIORITY, &queue_config);

    return 0;
}

SYS_INIT(raw_hog_init, APPLICATION, CONFIG_ZMK_BLE_INIT_PRIORITY);
