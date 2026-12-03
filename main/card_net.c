// main/card_net.c —— Wi-Fi STA + SNTP 联网校时(见 card_net.h)。
//
// 并发模型:
//   - Wi-Fi/事件回调运行在 esp_event 任务;SNTP 同步回调运行在 lwip 任务。
//   - 回调只做有界操作:改标志、卡时钟基准写入(单写者约定,见 card_time.h)、
//     NVS 快照写入;LVGL 对象一律不碰。
//   - SNTP 同步回调每小时一次,写 NVS 开销可接受。
#include "card_net.h"

#include "card_time.h"
#include "card_prov.h"
#include "demo_radio.h"

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static const char *TAG = "card_net";

#define RECONNECT_BACKOFF_MS (10 * 1000)
#define SNTP_SYNC_INTERVAL_MS (60LL * 60 * 1000) // 每小时校准
#define SNAPSHOT_SAVE_INTERVAL_US (60LL * 1000 * 1000) // 快照:每 60s 落盘一次

// 北京时间源:阿里云公共 NTP,主备双服务器。
static const char *const SNTP_SERVERS[] = { "ntp.aliyun.com", "ntp1.aliyun.com" };

typedef enum {
    NET_STATE_OFF = 0,
    NET_STATE_CONNECTING,
    NET_STATE_CONNECTED,
} net_state_t;

typedef struct {
    bool started;          // card_net_start 已执行
    bool paused;           // 配网模式暂停中
    bool wifi_ready;       // esp_wifi_init 成功
    bool wifi_started;
    bool sntp_started;
    esp_netif_t *sta_netif;
    esp_event_handler_instance_t wifi_handler;
    esp_event_handler_instance_t ip_handler;
    esp_event_handler_instance_t ap_ip_handler;
    esp_timer_handle_t retry_timer;
    esp_timer_handle_t snapshot_timer; // 周期快照:重启后起步时间更接近真实
    volatile net_state_t state;
    volatile bool reconnect_requested;
    char cur_ssid[33];     // 正在/已关联的 SSID
    char cur_ip[16];       // 已获取的 IP
    bool open_fallback_tried; // 210 降级免密重试只做一次,防死循环
    uint8_t conn_fail_count;  // 连续失败计数:每 5 次重试重新应用存储凭据,恢复被降级清掉的密码
    uint8_t last_bssid[6];    // 最近成功关联的节点:同名多 AP 环境下钉住"好节点"
    uint8_t last_chan;
    bool pin_valid;           // BSSID 钉住有效(RAM 缓存,NVS 为持久副本)
    bool disc_logged;      // 断开日志去重(重试风暴只记第一条)
} card_net_t;

static card_net_t s_net;

// ---------------------------------------------------------------------------
// 事件日志环形缓冲:供配网页轮询展示连接进度。
// 事件回调运行在 esp_event 任务(默认栈小),因此这里只存事件码+短文本
// (strlcpy),文本渲染在 /status 的 httpd 任务里做,避免 vsnprintf 溢出。
// ---------------------------------------------------------------------------
#define NET_LOG_MAX 16
typedef enum {
    NET_EVT_CONNECT_START = 1, // str=ssid
    NET_EVT_DISCONNECT,        // num=reason
    NET_EVT_GOT_IP,            // str=ip
    NET_EVT_SNTP_OK,
    NET_EVT_CRED_SAVED,        // str=ssid
    NET_EVT_SECURITY_FALLBACK,
    NET_EVT_RESUME_APSTA,
    NET_EVT_PROV_DONE, // 配网完成,热点已关闭
    NET_EVT_DEFER_CONNECT, // 热点有设备,STA 连接延后(保护热点不断开)
} net_evt_t;

typedef struct {
    uint8_t code;
    int32_t num;
    int64_t mono_us; // 事件发生时的单调时钟,渲染时换算成墙钟时间戳
    char str[40];
} net_log_entry_t;
static net_log_entry_t s_net_logs[NET_LOG_MAX];
static int s_net_log_count;
static int s_net_log_head;

static void net_log_push(uint8_t code, int32_t num, const char *text) {
    net_log_entry_t *e = &s_net_logs[s_net_log_head];
    e->code = code;
    e->num = num;
    e->mono_us = esp_timer_get_time();
    if (text) strlcpy(e->str, text, sizeof(e->str));
    else e->str[0] = '\0';
    s_net_log_head = (s_net_log_head + 1) % NET_LOG_MAX;
    if (s_net_log_count < NET_LOG_MAX) s_net_log_count++;
}

int card_net_logs_json(char *buf, int size) {
    if (buf == NULL || size <= 0) return 0;
    int n = 0;
    n += snprintf(buf + n, size - n, "[");
    for (int i = 0; i < s_net_log_count && n < size - 4; i++) {
        int idx = (s_net_log_head - s_net_log_count + i + NET_LOG_MAX) % NET_LOG_MAX;
        const net_log_entry_t *e = &s_net_logs[idx];
        char text[192];
        char ts[24];
        ts[0] = '\0';
        // 事件时间戳:换算墙钟(北京时间),未校准时不加前缀。
        int64_t epoch = 0;
        card_clock_now(e->mono_us, &epoch);
        if (epoch >= CARD_TIME_MIN_VALID_EPOCH) {
            card_date_t d;
            card_date_from_epoch(epoch + 8 * 3600, &d);
            snprintf(ts, sizeof(ts), "%02d-%02d %02d:%02d:%02d ",
                     (int)d.month, (int)d.day, (int)d.hour, (int)d.minute,
                     (int)d.second);
        }
        text[0] = '\0';
        switch (e->code) {
        case NET_EVT_CONNECT_START:
            snprintf(text, sizeof(text), "开始连接 Wi-Fi: %s", e->str);
            break;
        case NET_EVT_DISCONNECT: {
            // 把驱动断开原因翻译成用户能懂的解释(码表见 esp_wifi_types_generic.h)
            const char *why;
            switch (e->num) {
            case 2:  why = "认证超时,信号可能不稳"; break;
            case 8:  why = "被路由器断开(路由器策略或信号问题)"; break;
            case 15: why = "密码握手失败,请检查密码"; break;
            case 200: why = "信号不稳定(信标超时)"; break;
            case 201: why = "没有找到该 Wi-Fi(太远或已关闭)"; break;
            case 202: why = "认证被拒绝,请检查密码"; break;
            case 203: why = "关联被拒绝,路由器可能限制了设备数"; break;
            case 204: why = "密码握手超时,请检查密码"; break;
            case 205: why = "连接失败,路由器拒绝"; break;
            case 210: why = "安全模式不匹配:常见于空密码连加密网络,或同名 Wi-Fi 有多个不同加密节点;请确认密码已填写"; break;
            case 211: why = "安全模式不匹配,请检查密码是否正确"; break;
            default: why = "连接断开"; break;
            }
            snprintf(text, sizeof(text), "连接失败: %s(代码 %d)", why, (int)e->num);
            break;
        }
        case NET_EVT_GOT_IP:
            snprintf(text, sizeof(text), "已连接,IP %s", e->str);
            break;
        case NET_EVT_SNTP_OK:
            snprintf(text, sizeof(text), "时间校准成功");
            break;
        case NET_EVT_CRED_SAVED:
            snprintf(text, sizeof(text), "已收到 Wi-Fi 配置: %s", e->str);
            break;
        case NET_EVT_SECURITY_FALLBACK:
            snprintf(text, sizeof(text), "安全模式不匹配,尝试免密方式连接");
            break;
        case NET_EVT_RESUME_APSTA:
            snprintf(text, sizeof(text), "正在连接 Wi-Fi,热点保持开启");
            break;
        case NET_EVT_PROV_DONE:
            snprintf(text, sizeof(text), "配网完成,热点已关闭,设备保持联网");
            break;
        case NET_EVT_DEFER_CONNECT:
            snprintf(text, sizeof(text), "凭据已保存;手机离开热点后自动连接 Wi-Fi");
            break;
        default:
            break;
        }
        // JSON 安全:替换引号与反斜杠
        for (char *p = text; *p; p++) {
            if (*p == '"' || *p == '\\') *p = '\'';
        }
        n += snprintf(buf + n, size - n, "%s\"%s%s\"", i == 0 ? "" : ",", ts, text);
    }
    n += snprintf(buf + n, size - n, "]");
    return n;
}

void card_net_current_ssid(char *buf, int size) {
    if (buf && size > 0) strlcpy(buf, s_net.cur_ssid, (size_t)size);
}

void card_net_current_ip(char *buf, int size) {
    if (buf && size > 0) strlcpy(buf, s_net.cur_ip, (size_t)size);
}

void card_net_mark_wifi_stopped(void) {
    s_net.wifi_started = false;
    s_net.state = NET_STATE_OFF;
}

bool card_net_wifi_connected(void) { return s_net.state == NET_STATE_CONNECTED; }
int card_net_state(void) { return (int)s_net.state; }

void card_net_log_clear(void) {
    // 进入配网时清空事件缓冲:页面只显示本次配网会话的事件,
    // 避免开机阶段的旧重试日志让用户误以为是自己的操作触发
    s_net_log_count = 0;
    s_net_log_head = 0;
}

bool card_net_has_credentials(void) {
    wifi_config_t cfg = { 0 };
    if (esp_wifi_get_config(WIFI_IF_STA, &cfg) != ESP_OK) return false;
    return cfg.sta.ssid[0] != '\0';
}

// ---------------------------------------------------------------------------
// 成功节点钉住:同名多 AP 环境下,每次全信道扫描命中的节点可能不同——
// 安全模式不一致的"坏节点"导致间歇性 210,漏扫导致 201。把最近一次成功
// 关联的 BSSID+信道持久化,后续连接只扫该信道、只认该节点,成功路径确定化。
// ---------------------------------------------------------------------------
#define LAST_AP_KEY "last_ap"
#define LAST_AP_LEN 7 // 6B BSSID + 1B 信道

static void save_last_ap(const uint8_t *bssid, uint8_t chan) {
    memcpy(s_net.last_bssid, bssid, 6);
    s_net.last_chan = chan;
    s_net.pin_valid = true;
    nvs_handle_t h;
    if (nvs_open("passport_card", NVS_READWRITE, &h) != ESP_OK) return;
    uint8_t rec[LAST_AP_LEN];
    memcpy(rec, bssid, 6);
    rec[6] = chan;
    if (nvs_set_blob(h, LAST_AP_KEY, rec, LAST_AP_LEN) != ESP_OK ||
        nvs_commit(h) != ESP_OK) {
        ESP_LOGW(TAG, "成功节点记录写入 NVS 失败(仅影响下次连接速度)");
    }
    nvs_close(h);
}

static bool load_last_ap(uint8_t *rec /* LAST_AP_LEN */) {
    if (s_net.pin_valid) {
        memcpy(rec, s_net.last_bssid, 6);
        rec[6] = s_net.last_chan;
        return true;
    }
    nvs_handle_t h;
    if (nvs_open("passport_card", NVS_READONLY, &h) != ESP_OK) return false;
    size_t len = LAST_AP_LEN;
    bool ok = nvs_get_blob(h, LAST_AP_KEY, rec, &len) == ESP_OK &&
              len == LAST_AP_LEN;
    nvs_close(h);
    if (ok) {
        memcpy(s_net.last_bssid, rec, 6);
        s_net.last_chan = rec[6];
        s_net.pin_valid = true;
    }
    return ok;
}

static void clear_last_ap(void) {
    s_net.pin_valid = false;
    nvs_handle_t h;
    if (nvs_open("passport_card", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_erase_key(h, LAST_AP_KEY);
    nvs_commit(h);
    nvs_close(h);
}

// ---------------------------------------------------------------------------
// 扫描缓存:配网启动时(热点上无设备)扫一次,供配置页点选 SSID
// ---------------------------------------------------------------------------
#define SCAN_CACHE_MAX 20
typedef struct {
    char ssid[33];
    uint8_t auth;
    int8_t rssi;
} scan_cache_t;
static scan_cache_t s_scan_cache[SCAN_CACHE_MAX];
static int s_scan_cache_count;
static volatile bool s_scan_pending;
static esp_timer_handle_t s_scan_retry_timer;
static int s_scan_retries;

static void scan_retry_cb(void *arg) {
    (void)arg;
    card_net_request_scan();
}

void card_net_request_scan(void) {
    if (!s_net.wifi_started || s_scan_pending) return;
    // 硬性规则:热点上有设备时禁止扫描(跳信道会踢手机)
    if (card_prov_active() && card_prov_sta_count() > 0) {
        ESP_LOGD(TAG, "热点有设备,跳过扫描");
        return;
    }
    wifi_scan_config_t cfg = { 0 };
    esp_err_t err = esp_wifi_scan_start(&cfg, false);
    if (err == ESP_OK) {
        s_scan_pending = true;
        s_scan_retries = 0;
        return;
    }
    // STA 正在连接时驱动拒绝扫描("STA is connecting"):3 秒后重试,
    // 最多 3 次——否则配网启动瞬间的扫描会静默失败,页面拿到旧缓存
    if (s_scan_retries >= 3) return;
    s_scan_retries++;
    ESP_LOGW(TAG, "扫描暂不可用(STA 连接中),3s 后重试(%d/3)", s_scan_retries);
    if (!s_scan_retry_timer) {
        const esp_timer_create_args_t args = {
            .callback = scan_retry_cb,
            .name = "scan_retry",
        };
        if (esp_timer_create(&args, &s_scan_retry_timer) != ESP_OK) return;
    }
    esp_timer_start_once(s_scan_retry_timer, 3LL * 1000 * 1000);
}

static void scan_cache_fill(const wifi_ap_record_t *records, uint16_t count) {
    s_scan_cache_count = 0;
    for (uint16_t i = 0; i < count && s_scan_cache_count < SCAN_CACHE_MAX; i++) {
        const char *ssid = (const char *)records[i].ssid;
        if (ssid[0] == '\0') continue; // 隐藏 SSID 不列出
        // 去重:记录按信号排序,保留最强节点
        bool dup = false;
        for (int j = 0; j < s_scan_cache_count; j++) {
            if (strcmp(s_scan_cache[j].ssid, ssid) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        scan_cache_t *e = &s_scan_cache[s_scan_cache_count++];
        strlcpy(e->ssid, ssid, sizeof(e->ssid));
        e->auth = (uint8_t)records[i].authmode;
        e->rssi = records[i].rssi;
    }
    ESP_LOGI(TAG, "扫描缓存:%d 个可见网络", s_scan_cache_count);
}

int card_net_scan_json(char *buf, int size) {    if (buf == NULL || size <= 0) return 0;
    int n = 0;
    n += snprintf(buf + n, size - n, "[");
    for (int i = 0; i < s_scan_cache_count && n < size - 4; i++) {
        // JSON 转义 ssid 中的引号与反斜杠
        char esc[33 * 2];
        const char *src = s_scan_cache[i].ssid;
        int m = 0;
        for (const char *p = src; *p && m < (int)sizeof(esc) - 2; p++) {
            if (*p == '"' || *p == '\\') esc[m++] = '\\';
            esc[m++] = *p;
        }
        esc[m] = '\0';
        n += snprintf(buf + n, size - n,
                      "%s{\"ssid\":\"%s\",\"auth\":%d,\"rssi\":%d}",
                      i ? "," : "", esc, (int)s_scan_cache[i].auth,
                      (int)s_scan_cache[i].rssi);
    }
    n += snprintf(buf + n, size - n, "]");
    return n;
}

// ---------------------------------------------------------------------------
// NVS 时间快照:记录"最后已知时刻",重启后作为起步时间继续前进
// ---------------------------------------------------------------------------
static void save_clock_snapshot(int64_t epoch_s) {
    nvs_handle_t h;
    if (nvs_open("passport_card", NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "NVS 打开失败,时间快照未保存");
        return;
    }
    // 只存 epoch。单调时钟重启即归零,存它没有意义——旧实现曾把上次
    // 开机的单调读数一并存下并在恢复时当基准,导致重启后
    // card_clock_now 长期命中 delta<=0 分支,时钟冻结在快照时刻。
    nvs_set_i64(h, "clk_epoch", epoch_s);
    if (nvs_commit(h) != ESP_OK) {
        ESP_LOGE(TAG, "NVS 提交失败,时间快照未保存");
    }
    nvs_close(h);
}

// 启动时从快照恢复时钟基准:以"当前单调读数"重新锚定,时钟从快照
// 时刻继续前进。断电期间的流逝无法补偿,由下一次 SNTP 校准修正。
void card_net_load_clock_snapshot(void) {
    nvs_handle_t h;
    if (nvs_open("passport_card", NVS_READONLY, &h) != ESP_OK) return;
    int64_t epoch = 0;
    bool ok = nvs_get_i64(h, "clk_epoch", &epoch) == ESP_OK;
    nvs_close(h);
    if (ok && epoch >= CARD_TIME_MIN_VALID_EPOCH) {
        card_clock_set(epoch, esp_timer_get_time());
        ESP_LOGI(TAG, "时间快照已恢复(当前单调基准锚定): %lld", (long long)epoch);
    }
}

// 周期快照:每 60s 把当前推算时刻落盘,重启后起步时间最多偏差 1 分钟
// (只在已校准后写入;esp_timer 任务上下文,NVS 写入有界,符合并发模型)。
static void snapshot_timer_cb(void *arg) {
    (void)arg;
    int64_t epoch = 0;
    card_clock_now(esp_timer_get_time(), &epoch);
    if (epoch >= CARD_TIME_MIN_VALID_EPOCH) save_clock_snapshot(epoch);
}

// ---------------------------------------------------------------------------
// SNTP
// ---------------------------------------------------------------------------
static void sntp_sync_cb(struct timeval *tv) {
    int64_t epoch = (int64_t)tv->tv_sec;
    // 北京时间 UTC+8:显示用换算在 UI 侧做,这里统一存 UTC。
    card_clock_set(epoch, esp_timer_get_time());
    save_clock_snapshot(epoch);
    net_log_push(NET_EVT_SNTP_OK, 0, NULL);
    ESP_LOGI(TAG, "SNTP 校准成功: %lld", (long long)epoch);
    // 不自动退出配网:热点开关由用户在网页/设备屏上手动控制。
}

static void sntp_start(void) {
    if (s_net.sntp_started) return;
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    for (size_t i = 0; i < sizeof(SNTP_SERVERS) / sizeof(SNTP_SERVERS[0]); i++) {
        esp_sntp_setservername((int)i, SNTP_SERVERS[i]);
    }
    esp_sntp_set_time_sync_notification_cb(sntp_sync_cb);
    esp_sntp_set_sync_interval(SNTP_SYNC_INTERVAL_MS);
    esp_sntp_init();
    s_net.sntp_started = true;
    ESP_LOGI(TAG, "SNTP 已启动,校准周期 60 分钟");
}

static void sntp_stop(void) {
    if (!s_net.sntp_started) return;
    esp_sntp_stop();
    s_net.sntp_started = false;
}

// ---------------------------------------------------------------------------
// Wi-Fi 事件
// ---------------------------------------------------------------------------
static void apply_stored_credentials(void); // 前置声明:重试自恢复用,定义在凭据段

static void retry_timer_cb(void *arg) {
    (void)arg;
    // 配网模式下禁用自动重试:每次 STA 连接尝试都会导致射频跳信道,
    // 把手机从热点上踢下去,页面无法轮询。配网页点"保存并连接"手动重试。
    if (card_prov_active()) return;
    if (s_net.state != NET_STATE_OFF && !s_net.paused && s_net.wifi_started) {
        // 钉住节点连续 3 次失败:该节点可能迁移/下线,解锁重新全网扫描
        if (s_net.pin_valid && s_net.conn_fail_count >= 3) {
            ESP_LOGW(TAG, "钉住节点连续失败,解锁恢复全网扫描");
            clear_last_ap();
            apply_stored_credentials();
        } else if (s_net.conn_fail_count > 0 && s_net.conn_fail_count % 5 == 0) {
            // 自恢复:免密降级(210)清空了驱动里的密码后,若网络实际需要
            // 密码,免密重试永远不会成功。每连续失败 5 次,重新应用 NVS 存储
            // 的完整凭据(恢复密码与扫描配置),再继续重连。
            ESP_LOGI(TAG, "连续失败 %u 次,重新应用存储凭据后重连",
                     (unsigned)s_net.conn_fail_count);
            apply_stored_credentials();
        }
        esp_wifi_connect();
    }
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    (void)base;
    if (id == WIFI_EVENT_STA_START) {
        // 配网期且手机在热点上:延后 STA 连接(STA 连接会跳信道踢掉手机)
        if (card_prov_active() && card_prov_sta_count() > 0) {
            s_net.state = NET_STATE_CONNECTING;
            net_log_push(NET_EVT_DEFER_CONNECT, 0, NULL);
            ESP_LOGI(TAG, "热点有设备接入,延后 STA 连接");
            return;
        }
        // 启动即自动连接(凭据在 FLASH 存储里,由配网页写入)
        s_net.state = NET_STATE_CONNECTING;
        s_net.disc_logged = false; // 新一轮连接,重置断开日志去重
        wifi_config_t cfg = { 0 };
        if (esp_wifi_get_config(WIFI_IF_STA, &cfg) == ESP_OK && cfg.sta.ssid[0]) {
            strlcpy(s_net.cur_ssid, (const char *)cfg.sta.ssid, sizeof(s_net.cur_ssid));
            net_log_push(NET_EVT_CONNECT_START, 0, s_net.cur_ssid);
        }
        esp_wifi_connect();
    } else if (id == WIFI_EVENT_STA_CONNECTED) {
        // 成功关联:记录节点(同名多 AP 环境下钉住"好节点",见 save_last_ap)
        wifi_event_sta_connected_t *evt = data;
        save_last_ap(evt->bssid, evt->channel);
        ESP_LOGI(TAG, "已关联目标节点 ch=%u,记录供后续连接钉住",
                 evt->channel);
    } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *event = data;
        ESP_LOGW(TAG, "Wi-Fi 断开, reason=%u", event->reason);
        s_net.cur_ip[0] = '\0';
        s_net.conn_fail_count++;

        // reason 210 = 未找到安全模式兼容的 AP:常见于"免密访客网络但用户
        // 输入了密码"。自动降级为免密方式重连一次,避免死循环。
        if (event->reason == WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY &&
            !s_net.open_fallback_tried) {
            wifi_config_t cfg = { 0 };
            if (esp_wifi_get_config(WIFI_IF_STA, &cfg) == ESP_OK &&
                cfg.sta.password[0] != '\0') {
                s_net.open_fallback_tried = true;
                ESP_LOGW(TAG, "210 免密降级:清除密码以开放方式重试一次");
                net_log_push(NET_EVT_SECURITY_FALLBACK, 0, NULL);
                memset(cfg.sta.password, 0, sizeof(cfg.sta.password));
                cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
                esp_wifi_set_config(WIFI_IF_STA, &cfg);
                esp_wifi_connect();
                return;
            }
        }

        // 日志去重:同一轮重试风暴只记第一条,避免配网页刷屏。
        if (!s_net.disc_logged) {
            s_net.disc_logged = true;
            net_log_push(NET_EVT_DISCONNECT, event->reason, NULL);
        }
        s_net.state = NET_STATE_OFF;
        // 配网模式下不自动重试,也不做诊断扫描:每次射频跳信道都会把手机
        // 从热点上踢下去,页面无法轮询。页面点"保存并连接"手动发起重试。
        if (card_prov_active()) return;
        s_net.state = NET_STATE_CONNECTING;
        // 诊断:扫描周围 AP 并记录真实安全模式(定位 201/210 类问题)。
        wifi_scan_config_t scan_cfg = { 0 };
        esp_wifi_scan_start(&scan_cfg, false); // 异步,结果在 SCAN_DONE 打印
        if (!s_net.retry_timer) {
            const esp_timer_create_args_t args = {
                .callback = retry_timer_cb,
                .name = "net_retry",
            };
            esp_timer_create(&args, &s_net.retry_timer);
        }
        esp_timer_stop(s_net.retry_timer);
        esp_timer_start_once(s_net.retry_timer, RECONNECT_BACKOFF_MS * 1000);
    } else if (id == WIFI_EVENT_SCAN_DONE) {
        // 打印扫描结果:SSID/信号/安全模式,用于诊断配网目标 AP
        uint16_t count = 0;
        esp_wifi_scan_get_ap_num(&count);
        if (count == 0) {
            s_scan_pending = false;
            return;
        }
        uint16_t total = count;
        if (count > 20) count = 20;
        wifi_ap_record_t records[20] = { 0 };
        if (esp_wifi_scan_get_ap_records(&count, records) != ESP_OK) {
            s_scan_pending = false;
            return;
        }
        s_scan_pending = false;
        scan_cache_fill(records, count);
        for (int i = 0; i < count; i++) {
            ESP_LOGI(TAG, "AP[%d] %.24s rssi=%d auth=%d", i,
                     (const char *)records[i].ssid, records[i].rssi,
                     (int)records[i].authmode);
        }
        // 目标 SSID 诊断:可见却连不上 = 安全模式不兼容(210);不可见 =
        // 环境波动/漏扫(201),配合加长驻留的全信道连接扫描改善。
        bool found = false;
        for (int i = 0; i < count; i++) {
            if (s_net.cur_ssid[0] != '\0' &&
                strcmp((const char *)records[i].ssid, s_net.cur_ssid) == 0) {
                // 信道/成对加密/组加密用于识别同名多 AP 与安全模式差异
                ESP_LOGI(TAG,
                         "目标详情: ch=%d rssi=%d auth=%d "
                         "pairwise=%d group=%d bssid=%02x%02x%02x%02x%02x%02x",
                         (int)records[i].primary, records[i].rssi,
                         (int)records[i].authmode,
                         (int)records[i].pairwise_cipher,
                         (int)records[i].group_cipher,
                         records[i].bssid[0], records[i].bssid[1],
                         records[i].bssid[2], records[i].bssid[3],
                         records[i].bssid[4], records[i].bssid[5]);
                found = true;
            }
        }
        ESP_LOGI(TAG, "目标 %.32s %s(可见 AP 共 %u 个,已列前 %u)",
                 s_net.cur_ssid, found ? "在扫描结果中" : "不在扫描结果中",
                 (unsigned)total, (unsigned)count);
    }
}

static void ip_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    (void)base;
    if (id == IP_EVENT_AP_STAIPASSIGNED) {
        // 配网客户端(DHCP 服务器)分到 IP:诊断"连上热点但打不开网页"
        ip_event_ap_staipassigned_t *evt = (ip_event_ap_staipassigned_t *)data;
        ESP_LOGI(TAG, "配网客户端已获取 IP " IPSTR, IP2STR(&evt->ip));
        return;
    }
    if (id != IP_EVENT_STA_GOT_IP) return;
    ip_event_got_ip_t *event = data;
    snprintf(s_net.cur_ip, sizeof(s_net.cur_ip), IPSTR, IP2STR(&event->ip_info.ip));
    s_net.state = NET_STATE_CONNECTED;
    s_net.disc_logged = false;
    s_net.open_fallback_tried = false; // 连接成功,免密降级标记复位(下次断开可再用)
    s_net.conn_fail_count = 0;
    net_log_push(NET_EVT_GOT_IP, 0, s_net.cur_ip);
    ESP_LOGI(TAG, "Wi-Fi 已连接,启动 SNTP 校时");
    sntp_start();
    if (s_net.retry_timer) esp_timer_stop(s_net.retry_timer);
}

// ---------------------------------------------------------------------------
// Wi-Fi 凭据:配网期间 AP 模式下不能写 STA 配置,先存 NVS,
// 切回 STA 模式后再写入驱动(见 card_net_resume_after_provisioning)。
// ---------------------------------------------------------------------------
static void apply_stored_credentials(void) {
    nvs_handle_t h;
    if (nvs_open("passport_card", NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGW(TAG, "NVS 打开失败,无存储凭据可应用");
        return;
    }
    char ssid[33] = { 0 }, pwd[65] = { 0 };
    size_t len_s = sizeof(ssid), len_p = sizeof(pwd);
    bool ok = nvs_get_str(h, "wifi_ssid", ssid, &len_s) == ESP_OK &&
              nvs_get_str(h, "wifi_pwd", pwd, &len_p) == ESP_OK &&
              ssid[0] != '\0';
    nvs_close(h);
    if (!ok) return;

    wifi_config_t cfg = { 0 };
    strlcpy((char *)cfg.sta.ssid, ssid, sizeof(cfg.sta.ssid));
    strlcpy((char *)cfg.sta.password, pwd, sizeof(cfg.sta.password));
    // 阈值固定为 OPEN:authmode 阈值只是"最低安全要求"过滤器,真正用的
    // 安全模式由 AP 与密码在握手时决定。曾用 WPA_WPA2_PSK 阈值在 AP 广播
    // auth=4(WPA/WPA2 混合)的情况下仍触发 reason=210(NO_AP_FOUND_W_
    // COMPATIBLE_SECURITY),全信道扫描也无效;OPEN 阈值对 SSID 匹配的
    // 任何 AP 都放行,210 彻底消失。密码错误会以 reason 15/204(握手失败)
    // 呈现,信号同样明确。PMF capable 以兼容 WPA3 混合模式 AP。
    cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    cfg.sta.pmf_cfg.capable = true;
    cfg.sta.pmf_cfg.required = false;
    // 全信道扫描 + 按信号排序:同名多 AP 环境下,fast scan 会抓到第一个
    // 匹配 BSSID——若其安全模式与阈值不兼容即报 210 并反复失败。全信道
    // 扫描先收集全部候选再选最强,配合 PMF capable 覆盖 WPA3 混合。
    cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    // 钉住最近成功节点:有记录时只扫该信道、只认该 BSSID,连接快且不会
    // 命中同名"坏节点"。连续失败 3 次自动解锁(见 retry_timer_cb)。
    uint8_t pin[LAST_AP_LEN];
    if (load_last_ap(pin)) {
        memcpy(cfg.sta.bssid, pin, 6);
        cfg.sta.bssid_set = true;
        cfg.sta.channel = pin[6];
        ESP_LOGI(TAG, "已钉住成功节点 %02x:%02x:%02x:%02x:%02x:%02x ch=%u",
                 pin[0], pin[1], pin[2], pin[3], pin[4], pin[5], pin[6]);
    }
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    ESP_LOGI(TAG, "已应用存储的 Wi-Fi 凭据: %.32s (%s) 密码长度=%u 阈值=OPEN 全信道扫描",
             ssid, err == ESP_OK ? "OK" : esp_err_to_name(err),
             (unsigned)strlen(pwd));
}

void card_net_save_credentials(const char *ssid, const char *password) {
    nvs_handle_t h;
    if (nvs_open("passport_card", NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "NVS 打开失败,凭据未保存");
        return;
    }
    nvs_set_str(h, "wifi_ssid", ssid);
    nvs_set_str(h, "wifi_pwd", password ? password : "");
    if (nvs_commit(h) != ESP_OK) {
        ESP_LOGE(TAG, "NVS 提交失败,凭据未保存");
    }
    nvs_close(h);
    // SSID 变更 = 旧的成功节点钉住全部失效(钉的是节点,不是网络名),
    // 不清除会导致新 SSID 在旧节点所在信道上找不到,持续 210/201
    clear_last_ap();
    s_net.open_fallback_tried = false; // 新凭据,重置降级标记
    net_log_push(NET_EVT_CRED_SAVED, 0, ssid);
    ESP_LOGI(TAG, "Wi-Fi 凭据已存入 NVS: %.32s", ssid);
}

// ---------------------------------------------------------------------------
// 启动 / 暂停 / 恢复
// ---------------------------------------------------------------------------
static esp_err_t wifi_sta_start(void) {
    esp_err_t err = demo_radio_nvs_prepare();
    if (err != ESP_OK) return err;
    err = demo_radio_network_prepare();
    if (err != ESP_OK) return err;

    if (!s_net.sta_netif) {
        s_net.sta_netif = esp_netif_create_default_wifi_sta();
        if (!s_net.sta_netif) return ESP_ERR_NO_MEM;
    }
    if (!s_net.wifi_ready) {
        wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
        err = esp_wifi_init(&config);
        if (err != ESP_OK) return err;
        s_net.wifi_ready = true;
        esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                            wifi_event, NULL,
                                            &s_net.wifi_handler);
        esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                            ip_event, NULL,
                                            &s_net.ip_handler);
        esp_event_handler_instance_register(IP_EVENT, IP_EVENT_AP_STAIPASSIGNED,
                                            ip_event, NULL,
                                            &s_net.ap_ip_handler);
    }
    // 每次都确保处于"已停止 + STA 模式 + 凭据最新"再启动,
    // 修复配网退出后 wifi_started 标志残留导致设备静默离线的问题。
    if (s_net.wifi_started) {
        esp_wifi_stop();
        s_net.wifi_started = false;
    }
    err = esp_wifi_set_storage(WIFI_STORAGE_FLASH);
    if (err == ESP_OK) err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) apply_stored_credentials(); // 此时已是 STA 模式
    if (err == ESP_OK) err = esp_wifi_start();
    if (err == ESP_OK) s_net.wifi_started = true;
    return err;
}

void card_net_start(void) {
    if (s_net.started) return;
    s_net.started = true;
    s_net.state = NET_STATE_CONNECTING;
    ESP_LOGI(TAG, "card_net 启动,恢复快照并连接");

    card_net_load_clock_snapshot();

    if (!s_net.snapshot_timer) {
        const esp_timer_create_args_t snap_args = {
            .callback = snapshot_timer_cb,
            .name = "clock_snap",
        };
        if (esp_timer_create(&snap_args, &s_net.snapshot_timer) == ESP_OK) {
            esp_timer_start_periodic(s_net.snapshot_timer, SNAPSHOT_SAVE_INTERVAL_US);
        } else {
            ESP_LOGW(TAG, "周期快照定时器创建失败(仅影响重启后的起步时间精度)");
        }
    }

    esp_err_t err = wifi_sta_start();
    if (err != ESP_OK) {
        s_net.state = NET_STATE_OFF;
        ESP_LOGE(TAG, "Wi-Fi 启动失败: %s(联网校时不可用,应用其余功能不受影响)",
                 esp_err_to_name(err));
    }
}

void card_net_mark_wifi_started(void) {
    s_net.wifi_started = true;
}

void card_net_yield_to_ap(void) {
    // 手机接入热点:STA 让路。APSTA 模式下 softAP 跟随 STA 信道,STA 保持
    // 连接会改变热点信道/占空比,直接影响手机体验(用户硬性要求:热点
    // 不得因任何 STA 活动断开或降级)。
    if (s_net.state == NET_STATE_CONNECTED || s_net.state == NET_STATE_CONNECTING) {
        ESP_LOGI(TAG, "热点有设备接入,STA 主动让路(断开家内 Wi-Fi)");
        net_log_push(NET_EVT_DEFER_CONNECT, 0, NULL);
        esp_wifi_disconnect();
        s_net.state = NET_STATE_OFF;
    }
}

void card_net_try_deferred_connect(void) {
    // 热点上无设备时的延后连接入口(手机离开热点/关闭页面后触发)
    if (!s_net.started || s_net.paused || !s_net.wifi_started) return;
    if (s_net.state == NET_STATE_CONNECTED || s_net.state == NET_STATE_CONNECTING) return;
    if (card_prov_active() && card_prov_sta_count() > 0) return;
    ESP_LOGI(TAG, "热点上无设备,发起延后的 STA 连接");
    s_net.state = NET_STATE_CONNECTING;
    esp_wifi_connect();
}

void card_net_pause_for_provisioning(void) {
    s_net.paused = true;
    sntp_stop();
    if (s_net.retry_timer) esp_timer_stop(s_net.retry_timer);
    if (s_net.wifi_started) {
        esp_wifi_disconnect();
        esp_wifi_stop();
        s_net.wifi_started = false; // 停止后清除标志,恢复时才会真正重启
        s_net.state = NET_STATE_OFF;
    }
}

void card_net_resume_after_provisioning(void) {
    if (!s_net.started) return;
    if (!s_net.paused && !card_prov_active()) {
        // 重复的恢复请求(如配网退出后页面又发了一次关闭):配网早已结束、
        // STA 已在正常联网,忽略之。否则会重启射频把已连接的 STA 踢下线。
        ESP_LOGD(TAG, "配网已结束,忽略重复恢复请求");
        return;
    }
    s_net.paused = false;
    s_net.state = NET_STATE_CONNECTING;

    if (card_prov_active()) {
        // 配网仍在进行(热点必须保持,严格禁止自动断开):射频已在 APSTA
        // 模式运行,这里只应用新凭据,不触碰热点。STA 连接延后到热点上
        // 无设备时进行(由 card_net_try_deferred_connect 触发)。
        net_log_push(NET_EVT_RESUME_APSTA, 0, NULL);
        apply_stored_credentials();
        if (card_prov_sta_count() > 0) {
            net_log_push(NET_EVT_DEFER_CONNECT, 0, NULL);
            ESP_LOGI(TAG, "热点有设备接入,STA 连接延后");
        } else {
            esp_wifi_connect();
        }
        return;
    }

    if (wifi_sta_start() != ESP_OK) {
        s_net.state = NET_STATE_OFF;
        return;
    }
    // 退出配网后恢复纯 STA:记录"配网完成",下次打开配置页可见。
    net_log_push(NET_EVT_PROV_DONE, 0, NULL);
}

void card_net_request_reconnect(void) {
    s_net.reconnect_requested = true;
    if (!s_net.paused && s_net.wifi_started) {
        s_net.state = NET_STATE_CONNECTING;
        esp_wifi_connect();
    }
}