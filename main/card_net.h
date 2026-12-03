// main/card_net.h —— Wi-Fi STA + SNTP 联网校时服务(常驻后台)。
//
// 职责:
//   - 启动 Wi-Fi STA(NVS 凭据经 WIFI_STORAGE_FLASH 持久化,配网页写入);
//   - 断线自动重连(10s 退避);
//   - 获取 IP 后启动 SNTP(北京时间源,每小时校准一次);
//   - 校准成功 -> card_clock_set + NVS 快照(重启后起步时间)。
// 状态查询供主页图标;配网期间由 card_prov 暂停本服务。
#pragma once

#include <stdbool.h>
#include <stdint.h>

// 启动后台联网任务(在 app_main 中调用,非 LVGL 上下文;幂等)。
void card_net_start(void);

// 从 NVS 恢复上次校时快照(重启后的起步时间;应在首屏渲染前调用)。
void card_net_load_clock_snapshot(void);

// Wi-Fi 是否已拿到 IP(SNTP 可用)。
bool card_net_wifi_connected(void);

// 是否已有存储的 Wi-Fi 凭据(用于"未配网"提示)。
bool card_net_has_credentials(void);

// 配网模式控制:进入 SoftAP 配网前暂停 STA;退出后恢复并立即重连。
void card_net_pause_for_provisioning(void);
void card_net_resume_after_provisioning(void);

// 配网期热点保护:手机接入热点时 STA 主动让路(断开家内 Wi-Fi),
// 热点上无设备时才允许 STA 连接——严格禁止热点因 STA 活动而断开/被踢。
void card_net_mark_wifi_started(void);     // 配网以 APSTA 模式启动射频后调用
void card_net_yield_to_ap(void);           // 手机接入热点时调用
void card_net_try_deferred_connect(void);  // 热点上无设备时尝试延后连接

// 保存配网页提交的 Wi-Fi 凭据(AP 模式下先存 NVS,切回 STA 后再写入驱动)。
void card_net_save_credentials(const char *ssid, const char *password);

// 小程序/网页保存新凭据后,主动触发一次立即重连。
void card_net_request_reconnect(void);

// 当前 Wi-Fi 状态(供配网页显示):0=未连接 1=连接中 2=已连接。
int card_net_state(void);

// 扫描周围 AP 并缓存(仅在热点上无设备时执行,避免跳信道踢手机);
// 配网页通过 /scan 读取缓存,供用户点选 SSID 防止手输错误。
void card_net_request_scan(void);
int card_net_scan_json(char *buf, int size);

// 清空配网页事件日志(进入配网时调用,页面只显示本次会话的事件)
void card_net_log_clear(void);

// 近期事件日志(环形缓冲,供配网页轮询展示进度;JSON 数组片段)。
// 返回写入 buf 的字节数。格式:[\"log1\",\"log2\"]
int card_net_logs_json(char *buf, int size);

// 当前关联的 SSID(未连接时为空串)。
void card_net_current_ssid(char *buf, int size);

// 当前 STA IP 字符串(未获取时为空串)。
void card_net_current_ip(char *buf, int size);

// 供配网模块停止 AP 时同步 Wi-Fi 停止状态(内部标志维护)。
void card_net_mark_wifi_stopped(void);
