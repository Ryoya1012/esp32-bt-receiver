#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/event_groups.h"
#include "esp_system.h"
#include "esp_event.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_gap_ble_api.h"
#include "esp_gap_bt_api.h"
#include "esp_hidh.h"
#include "driver/uart.h"

static const char *TAG = "ESP32_HID_HOST";

#define UART_PORT UART_NUM_0
#define PKT_HEADER 0xAA
#define PKT_TYPE_MOUSE 0x01
#define PKT_TYPE_KEYBOARD 0x02

#define BLE_READY BIT0
#define BLE_DONE BIT1
#define BT_DONE BIT2
#define OPEN_DONE BIT3
#define ROOM BIT4
typedef struct {
    esp_bd_addr_t bda;
    uint8_t addr_type;
} candidate_t;
static QueueHandle_t candidates;
static EventGroupHandle_t events;

// Reconnecting keyboards may omit the HID UUID from their advertisements.
// Refresh between scans, retaining addresses only.
#define MAX_SAVED_PEERS 12
static esp_bd_addr_t saved_peers[MAX_SAVED_PEERS];
static int saved_count;

static void refresh_saved_peers(void) {
    int count = esp_ble_get_bond_device_num();
    if (count < 0) return;
    if (count > MAX_SAVED_PEERS) count = MAX_SAVED_PEERS;
    if (count) {
        esp_ble_bond_dev_t *list = calloc(count, sizeof(*list));
        if (!list) return;
        if (esp_ble_get_bond_device_list(&count, list) != ESP_OK) {
            free(list);
            return;
        }
        for (int i = 0; i < count; i++)
            memcpy(saved_peers[i], list[i].bd_addr, sizeof(esp_bd_addr_t));
        free(list);
    }
    if (saved_count != count) ESP_LOGI(TAG, "Saved BLE peers: %d", count);
    saved_count = count;
}

static bool saved_peer(const uint8_t *addr) {
    for (int i = 0; i < saved_count; i++)
        if (!memcmp(saved_peers[i], addr, sizeof(esp_bd_addr_t))) return true;
    return false;
}

static void send_hid_packet(uint8_t pkt_type, const uint8_t *data, size_t len) {
    if (len > 255) return;
    uint8_t header[3] = {PKT_HEADER, pkt_type, (uint8_t)len};
    uart_write_bytes(UART_PORT, (const char *)header, 3);
    uart_write_bytes(UART_PORT, (const char *)data, len);
}

static void hidh_callback(void *handler_args, esp_event_base_t base, int32_t id, void *event_data) {
    esp_hidh_event_t event = (esp_hidh_event_t)id;
    esp_hidh_event_data_t *param = (esp_hidh_event_data_t *)event_data;

    static unsigned connected;
    switch (event) {
        case ESP_HIDH_OPEN_EVENT: {
            if (param->open.status == ESP_OK) {
                if (++connected >= 2) xEventGroupClearBits(events, ROOM);
                const uint8_t *bda = esp_hidh_dev_bda_get(param->open.dev);
                ESP_LOGI(TAG, "HID Device Connected: %02x:%02x:%02x:%02x:%02x:%02x",
                         bda[0], bda[1], bda[2], bda[3], bda[4], bda[5]);
            } else {
                ESP_LOGE(TAG, "HID Device Open Failed: status=%d", param->open.status);
            }
            xEventGroupSetBits(events, OPEN_DONE);
            break;
        }
        case ESP_HIDH_BATTERY_EVENT: {
            ESP_LOGI(TAG, "Battery level: %d%%", param->battery.level);
            break;
        }
        case ESP_HIDH_INPUT_EVENT: {
            esp_hid_usage_t usage = param->input.usage;
            const uint8_t *data = param->input.data;
            size_t length = param->input.length;

            if (usage == ESP_HID_USAGE_MOUSE) {
                send_hid_packet(PKT_TYPE_MOUSE, data, length);
            } else if (usage == ESP_HID_USAGE_KEYBOARD) {
                send_hid_packet(PKT_TYPE_KEYBOARD, data, length);
            } else if (usage == ESP_HID_USAGE_GENERIC) {
                if (length == 8) {
                    send_hid_packet(PKT_TYPE_KEYBOARD, data, length);
                } else if (length >= 3 && length <= 7) {
                    send_hid_packet(PKT_TYPE_MOUSE, data, length);
                }
            }
            break;
        }
        case ESP_HIDH_CLOSE_EVENT: {
            ESP_LOGI(TAG, "HID Device Disconnected");
            if (connected) connected--;
            if (connected < 2) xEventGroupSetBits(events, ROOM);
            break;
        }
        default:
            break;
    }
}

// GAP callbacks run on the Bluetooth task. esp_hidh_dev_open waits for
// GATT callbacks on that same task, so only call it from the scan worker.
static void offer_device(const uint8_t *bda, uint8_t addr_type) {
    candidate_t device = {.addr_type = addr_type};
    memcpy(device.bda, bda, sizeof(device.bda));
    xQueueSend(candidates, &device, 0);
}

static bool advertises_hid(const uint8_t *ad, size_t len) {
    while (len > 1 && ad[0] && ad[0] < len) {
        size_t field = ad[0] + 1;
        if (ad[1] == ESP_BLE_AD_TYPE_16SRV_PART || ad[1] == ESP_BLE_AD_TYPE_16SRV_CMPL) {
            for (size_t i = 2; i + 1 < field; i += 2) {
                if (ad[i] == 0x12 && ad[i + 1] == 0x18) return true;
            }
        }
        ad += field;
        len -= field;
    }
    return false;
}

static void ble_gap_cb(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param) {
    switch (event) {
    case ESP_GAP_BLE_SCAN_PARAM_SET_COMPLETE_EVT:
        if (param->scan_param_cmpl.status == ESP_BT_STATUS_SUCCESS)
            xEventGroupSetBits(events, BLE_READY);
        else
            ESP_LOGE(TAG, "BLE scan configuration failed: %d", param->scan_param_cmpl.status);
        break;
    case ESP_GAP_BLE_SCAN_START_COMPLETE_EVT:
        if (param->scan_start_cmpl.status != ESP_BT_STATUS_SUCCESS) {
            ESP_LOGE(TAG, "BLE scan failed: %d", param->scan_start_cmpl.status);
            xEventGroupSetBits(events, BLE_DONE);
        } else {
            ESP_LOGI(TAG, "BLE scan started");
        }
        break;
    case ESP_GAP_BLE_SCAN_RESULT_EVT: {
        const struct ble_scan_result_evt_param *r = &param->scan_rst;
        if (r->search_evt == ESP_GAP_SEARCH_INQ_CMPL_EVT) {
            ESP_LOGI(TAG, "BLE scan complete (%d responses)", r->num_resps);
            xEventGroupSetBits(events, BLE_DONE);
        } else if (r->search_evt == ESP_GAP_SEARCH_INQ_RES_EVT &&
                   (((r->ble_evt_type == ESP_BLE_EVT_CONN_ADV ||
                      r->ble_evt_type == ESP_BLE_EVT_CONN_DIR_ADV) && saved_peer(r->bda)) ||
                    advertises_hid(r->ble_adv, r->adv_data_len) ||
                    advertises_hid(r->ble_adv + r->adv_data_len, r->scan_rsp_len))) {
            offer_device(r->bda, r->ble_addr_type);
        }
        break;
    }
    case ESP_GAP_BLE_AUTH_CMPL_EVT:
        if (!param->ble_security.auth_cmpl.success)
            ESP_LOGW(TAG, "BLE authentication failed: 0x%x", param->ble_security.auth_cmpl.fail_reason);
        break;
    default:
        break;
    }
}

static void bt_gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param) {
    if (event == ESP_BT_GAP_DISC_STATE_CHANGED_EVT) {
        if (param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED) {
            ESP_LOGI(TAG, "Classic scan complete");
            xEventGroupSetBits(events, BT_DONE);
        } else {
            ESP_LOGI(TAG, "Classic scan started");
        }
    } else if (event == ESP_BT_GAP_DISC_RES_EVT) {
        for (int i = 0; i < param->disc_res.num_prop; i++) {
            const esp_bt_gap_dev_prop_t *p = &param->disc_res.prop[i];
            uint32_t cod;
            if (p->type == ESP_BT_GAP_DEV_PROP_COD && p->len == sizeof(cod)) {
                memcpy(&cod, p->val, sizeof(cod));
                if (((cod >> 8) & 0x1f) == 5 && (cod & 0xc0))
                    offer_device(param->disc_res.bda, 0);
                break;
            }
        }
    }
}

static void scan_task(void *arg) {
    bool ble = false;
    for (;;) {
        xEventGroupWaitBits(events, ROOM, pdFALSE, pdTRUE, portMAX_DELAY);
        ble = !ble;
        if (ble && !(xEventGroupGetBits(events) & BLE_READY)) ble = false;
        EventBits_t done = ble ? BLE_DONE : BT_DONE;
        xEventGroupClearBits(events, done);
        xQueueReset(candidates);
        if (ble) refresh_saved_peers();
        esp_err_t err = ble ? esp_ble_gap_start_scanning(5)
                            : esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 4, 0);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Scan request failed: %s", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        if (!(xEventGroupWaitBits(events, done, pdTRUE, pdTRUE, pdMS_TO_TICKS(15000)) & done)) {
            ESP_LOGW(TAG, "Scan timed out");
            if (ble) esp_ble_gap_stop_scanning();
            else esp_bt_gap_cancel_discovery();
            continue;
        }
        candidate_t device;
        if (xQueueReceive(candidates, &device, 0) != pdTRUE ||
            !(xEventGroupGetBits(events) & ROOM)) continue;
        ESP_LOGI(TAG, "Found %s HID, connecting...", ble ? "BLE" : "Classic");
        xEventGroupClearBits(events, OPEN_DONE);
        if (!esp_hidh_dev_open(device.bda, ble ? ESP_HID_TRANSPORT_BLE : ESP_HID_TRANSPORT_BT,
                               device.addr_type)) {
            ESP_LOGW(TAG, "HID connection request failed");
        } else if (!(xEventGroupWaitBits(events, OPEN_DONE, pdTRUE, pdTRUE, pdMS_TO_TICKS(30000)) & OPEN_DONE)) {
            ESP_LOGW(TAG, "HID open event timed out");
        }
    }
}

void app_main(void) {
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // Initialize UART 0 (115200 baud) for streaming HID packets to PC
    const uart_config_t uart_config = {
        .baud_rate = 115200,
        .data_bits = UART_DATA_8_BITS,
        .parity    = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    uart_driver_install(UART_PORT, 2048, 0, 0, NULL, 0);
    uart_param_config(UART_PORT, &uart_config);

    ESP_LOGI(TAG, "Initializing Bluetooth...");
    events = xEventGroupCreate();
    candidates = xQueueCreate(1, sizeof(candidate_t));
    ESP_ERROR_CHECK(events && candidates ? ESP_OK : ESP_ERR_NO_MEM);
    xEventGroupSetBits(events, ROOM);

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&bt_cfg));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_BTDM));

    ESP_ERROR_CHECK(esp_bluedroid_init());
    ESP_ERROR_CHECK(esp_bluedroid_enable());

    // Register GAP callbacks
    ESP_ERROR_CHECK(esp_ble_gap_register_callback(ble_gap_cb));
    ESP_ERROR_CHECK(esp_bt_gap_register_callback(bt_gap_cb));

    // Security & Pairing parameters
    esp_ble_auth_req_t auth_req = ESP_LE_AUTH_BOND;
    esp_ble_io_cap_t iocap = ESP_IO_CAP_NONE;
    uint8_t key_size = 16;
    uint8_t init_key = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
    uint8_t rsp_key = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
    esp_ble_gap_set_security_param(ESP_BLE_SM_AUTHEN_REQ_MODE, &auth_req, sizeof(auth_req));
    esp_ble_gap_set_security_param(ESP_BLE_SM_IOCAP_MODE, &iocap, sizeof(iocap));
    esp_ble_gap_set_security_param(ESP_BLE_SM_MAX_KEY_SIZE, &key_size, sizeof(key_size));
    esp_ble_gap_set_security_param(ESP_BLE_SM_SET_INIT_KEY, &init_key, sizeof(init_key));
    esp_ble_gap_set_security_param(ESP_BLE_SM_SET_RSP_KEY, &rsp_key, sizeof(rsp_key));

    // Initialize HID Host
    ESP_LOGI(TAG, "Initializing HID Host...");
    ESP_ERROR_CHECK(esp_ble_gattc_register_callback(esp_hidh_gattc_event_handler));
    esp_hidh_config_t hidh_config = {
        .callback = hidh_callback,
        .event_stack_size = 4096,
        .callback_arg = NULL,
    };
    ESP_ERROR_CHECK(esp_hidh_init(&hidh_config));

    ESP_LOGI(TAG, "Starting Bluetooth Scan for Logicool HID devices...");
    // Scan BLE
    static esp_ble_scan_params_t ble_scan_params = {
        .scan_type              = BLE_SCAN_TYPE_ACTIVE,
        .own_addr_type          = BLE_ADDR_TYPE_PUBLIC,
        .scan_filter_policy     = BLE_SCAN_FILTER_ALLOW_ALL,
        .scan_interval          = 0x50,
        .scan_window            = 0x30,
        .scan_duplicate         = BLE_SCAN_DUPLICATE_ENABLE
    };
    ESP_ERROR_CHECK(esp_ble_gap_set_scan_params(&ble_scan_params));
    xEventGroupWaitBits(events, BLE_READY, pdFALSE, pdTRUE, pdMS_TO_TICKS(3000));
    ESP_ERROR_CHECK(xTaskCreate(scan_task, "hid_scan", 6144, NULL, 3, NULL) == pdPASS
                    ? ESP_OK : ESP_ERR_NO_MEM);
}
