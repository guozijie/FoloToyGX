// main/card_blufi.h —— BluFi 蓝牙配网通道生命周期(由 card_prov 驱动)。
#pragma once

#include "esp_err.h"

// 初始化 NimBLE + BluFi 并开始广播(配网模式启动时调用;幂等)。
esp_err_t card_blufi_start(void);

// 停止广播、卸载 NimBLE 主机(退出配网时调用)。
void card_blufi_stop(void);

// 暂停 BLE:停止广播并断开已有连接(若有)。SoftAP 与 BLE 射频共存
// 冲突会导致手机关联热点失败,故有设备接入热点时由 card_prov 调用。
// 主机未运行时为 no-op。
void card_blufi_suspend(void);

// 恢复广播(热点上的设备全部离开后由 card_prov 调用;主机未运行或
// 处于挂起前状态时为 no-op)。
void card_blufi_resume(void);
