// main/card_blufi.c —— BluFi 蓝牙配网通道(基于官方 demo/blufi-provisioning 移植)。
//
// 用途:配合「ESP Config」等 EspBlufi 系微信小程序,通过 BLE 下发 Wi-Fi 凭据。
// 与 SoftAP 网页配网(card_prov)并存,配网模式下同时可用。
//
// 与 demo 的差异:
//   - 无独立演示页面/生命周期,由 card_prov_start/stop 驱动;
//   - 收到 SSID/密码后只存 NVS(card_net_save_credentials),AP 模式下
//     不直接写 STA 配置(模式不符会报错);
//   - 小程序请求连接时:退出配网(card_prov_stop)并恢复 STA 联网,
//     随后向小程序回报连接状态。
// 安全协商使用 demo_blufi_security 的 DHM+AES+MD5 实现(已随移植)。
#include "card_blufi_security.h"
#include "card_net.h"
#include "card_prov.h"

#include "esp_blufi.h"
#include "esp_blufi_api.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include <string.h>

static const char *TAG = "card_blufi";

// ESP Config 微信小程序默认只显示以 "BLUFI" 开头的设备。
static const char *DEVICE_NAME = "BLUFI_FoloPassport";

typedef struct {
    bool host_initialized;
    bool host_running;
    bool gatt_initialized;
    bool btc_initialized;
    bool profile_initialized;
    bool ble_connected;
    bool suspended; // SoftAP 有设备时暂停广播(共存策略),此时断连事件不重启广播
    SemaphoreHandle_t host_stopped;
    char ssid[33];
    char password[65];
} card_blufi_t;

static card_blufi_t s_bf;

// ---------------------------------------------------------------------------
// 对小程序的状态回报(用 card_net 的全局联网状态)
// ---------------------------------------------------------------------------
static void send_wifi_report(esp_blufi_sta_conn_state_t state) {
    esp_blufi_extra_info_t info = { 0 };
    esp_blufi_send_wifi_conn_report(WIFI_MODE_STA, state, 0, &info);
}

// ---------------------------------------------------------------------------
// NimBLE 主机任务(与 demo 相同的启动/停止契约)
// ---------------------------------------------------------------------------
static void blufi_sync(void) {
    int rc = esp_blufi_profile_init();
    if (rc == 0) {
        s_bf.profile_initialized = true;
    } else {
        ESP_LOGE(TAG, "blufi profile init failed: %d", rc);
    }
}

static void blufi_reset(int reason) {
    ESP_LOGE(TAG, "NimBLE reset: %d", reason);
}

static void host_task(void *arg) {
    (void)arg;
    nimble_port_run();
    if (s_bf.host_stopped) xSemaphoreGive(s_bf.host_stopped);
    nimble_port_freertos_deinit();
}

// ---------------------------------------------------------------------------
// BluFi 事件
// ---------------------------------------------------------------------------
static void blufi_event(esp_blufi_cb_event_t event, esp_blufi_cb_param_t *param) {
    switch (event) {
    case ESP_BLUFI_EVENT_INIT_FINISH:
        // BT 栈开机常驻(card_blufi_start 在 app_main 调用):广播只在实际
        // 进入配网时开启,平时静默,避免 BLE 射频活动干扰 STA 联网。
        if (card_prov_active()) {
            esp_blufi_adv_start_with_name(DEVICE_NAME);
            ESP_LOGI(TAG, "BluFi 广播已启动: %s", DEVICE_NAME);
        } else {
            ESP_LOGI(TAG, "BluFi 栈就绪(静默待命,进入配网后开始广播)");
        }
        break;
    case ESP_BLUFI_EVENT_BLE_CONNECT:
        s_bf.ble_connected = true;
        esp_blufi_adv_stop();
        if (demo_blufi_security_init() != 0) {
            ESP_LOGE(TAG, "blufi security init failed");
        }
        break;
    case ESP_BLUFI_EVENT_BLE_DISCONNECT:
        s_bf.ble_connected = false;
        demo_blufi_security_deinit();
        // 挂起期间(热点有设备)不重启广播,由 card_blufi_resume 恢复。
        if (!s_bf.suspended) esp_blufi_adv_start_with_name(DEVICE_NAME);
        break;
    case ESP_BLUFI_EVENT_RECV_STA_SSID:
        if (param->sta_ssid.ssid_len < sizeof(s_bf.ssid)) {
            memset(s_bf.ssid, 0, sizeof(s_bf.ssid));
            memcpy(s_bf.ssid, param->sta_ssid.ssid, param->sta_ssid.ssid_len);
        } else {
            esp_blufi_send_error_info(ESP_BLUFI_DATA_FORMAT_ERROR);
        }
        break;
    case ESP_BLUFI_EVENT_RECV_STA_PASSWD:
        if (param->sta_passwd.passwd_len < sizeof(s_bf.password)) {
            memset(s_bf.password, 0, sizeof(s_bf.password));
            memcpy(s_bf.password, param->sta_passwd.passwd,
                   param->sta_passwd.passwd_len);
        } else {
            esp_blufi_send_error_info(ESP_BLUFI_DATA_FORMAT_ERROR);
        }
        break;
    case ESP_BLUFI_EVENT_REQ_CONNECT_TO_AP:
        // 小程序请求连接:存凭据并退出配网,切回 STA 联网。
        if (s_bf.ssid[0] != '\0') {
            card_net_save_credentials(s_bf.ssid, s_bf.password);
            card_prov_stop();
            card_net_resume_after_provisioning();
        } else {
            esp_blufi_send_error_info(ESP_BLUFI_WIFI_SCAN_FAIL);
        }
        break;
    case ESP_BLUFI_EVENT_GET_WIFI_STATUS:
        if (card_net_wifi_connected()) send_wifi_report(ESP_BLUFI_STA_CONN_SUCCESS);
        else if (card_net_state() == 1) send_wifi_report(ESP_BLUFI_STA_CONNECTING);
        else send_wifi_report(ESP_BLUFI_STA_CONN_FAIL);
        break;
    case ESP_BLUFI_EVENT_RECV_SLAVE_DISCONNECT_BLE:
        esp_blufi_disconnect();
        break;
    case ESP_BLUFI_EVENT_REPORT_ERROR:
        esp_blufi_send_error_info(param->report_error.state);
        break;
    default:
        // SET_WIFI_OPMODE / BSSID 等:配网期间模式由本固件管理,忽略。
        break;
    }
}

static esp_blufi_callbacks_t s_blufi_callbacks = {
    .event_cb = blufi_event,
    .negotiate_data_handler = demo_blufi_negotiate,
    .encrypt_func = demo_blufi_encrypt,
    .decrypt_func = demo_blufi_decrypt,
    .checksum_func = demo_blufi_checksum,
};

// ---------------------------------------------------------------------------
// 生命周期:BT 栈(NimBLE + BluFi)在开机时初始化并常驻,因为 BT 控制器
// 需要一次性申请 ~60KB 大块连续堆,只有开机时堆最宽裕;AP/HTTP 起来之后
// 再初始化必然失败(真机实测 hci inits failed / esp_blufi_btc_init assert)。
// 配网期间仅控制广播(card_blufi_suspend/resume),退出配网不卸载栈。
// ---------------------------------------------------------------------------
esp_err_t card_blufi_start(void) {
    if (s_bf.host_running || s_bf.host_initialized) return ESP_OK;
    memset(&s_bf, 0, sizeof(s_bf));

    esp_err_t err = esp_blufi_register_callbacks(&s_blufi_callbacks);
    if (err != ESP_OK) return err;
    if (nimble_port_init() != ESP_OK) {
        // nimble_port_init 内部先建 NPL 事件队列再做控制器初始化;控制器
        // 失败(如堆不足)时 NPL 半初始化状态仍在,必须 deinit 释放,
        // 否则下次重试 eventq_init 触发 assert(npl_os_freertos.c:304)。
        nimble_port_deinit();
        return ESP_FAIL;
    }
    s_bf.host_initialized = true;
    s_bf.host_stopped = xSemaphoreCreateBinary();
    if (!s_bf.host_stopped) return ESP_ERR_NO_MEM;
    ble_hs_cfg.reset_cb = blufi_reset;
    ble_hs_cfg.sync_cb = blufi_sync;
    ble_hs_cfg.gatts_register_cb = esp_blufi_gatt_svr_register_cb;
    int rc = esp_blufi_gatt_svr_init();
    if (rc != 0) return ESP_FAIL;
    s_bf.gatt_initialized = true;
    rc = ble_svc_gap_device_name_set(DEVICE_NAME);
    if (rc != 0) return ESP_FAIL;
    esp_blufi_btc_init();
    s_bf.btc_initialized = true;
    err = esp_nimble_enable(host_task);
    if (err == ESP_OK) s_bf.host_running = true;
    return err;
}

void card_blufi_stop(void) {
    s_bf.ble_connected = false;
    demo_blufi_security_deinit();
    if (s_bf.host_initialized) {
        if (s_bf.profile_initialized) esp_blufi_adv_stop();
        if (s_bf.gatt_initialized) {
            esp_blufi_gatt_svr_deinit();
            s_bf.gatt_initialized = false;
        }
        bool host_stopped = !s_bf.host_running;
        if (s_bf.host_running) {
            int rc = nimble_port_stop();
            if (rc == 0) {
                xSemaphoreTake(s_bf.host_stopped, portMAX_DELAY);
                host_stopped = true;
            } else {
                ESP_LOGE(TAG, "nimble_port_stop failed: %d", rc);
            }
        }
        if (host_stopped) nimble_port_deinit();
        s_bf.host_running = false;
        if (s_bf.profile_initialized) {
            esp_blufi_profile_deinit();
            s_bf.profile_initialized = false;
        }
        if (s_bf.btc_initialized) {
            esp_blufi_btc_deinit();
            s_bf.btc_initialized = false;
        }
        s_bf.host_initialized = false;
    }
    if (s_bf.host_stopped) {
        vSemaphoreDelete(s_bf.host_stopped);
        s_bf.host_stopped = NULL;
    }
}

void card_blufi_suspend(void) {
    if (!s_bf.host_running || s_bf.suspended) return; // 幂等:重复挂起直接跳过
    s_bf.suspended = true;
    if (s_bf.profile_initialized) esp_blufi_adv_stop();
    if (s_bf.ble_connected) {
        // 真正断开小程序连接;断连事件里因 suspended 标志不会重启广播。
        esp_blufi_disconnect();
        s_bf.ble_connected = false;
    }
    ESP_LOGI(TAG, "BLE 已挂起(SoftAP 有设备接入,避免射频冲突)");
}

void card_blufi_resume(void) {
    if (!s_bf.host_running) return;
    // 不要求此前处于挂起态:开机常驻后从未广播过(suspended=false)时,
    // 进入配网也由此开启广播。
    s_bf.suspended = false;
    if (s_bf.profile_initialized) esp_blufi_adv_start_with_name(DEVICE_NAME);
    ESP_LOGI(TAG, "BLE 广播已开启(进入配网)");
}
