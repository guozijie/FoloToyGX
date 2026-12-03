// main/card_time.h —— 证件卡应用的纯逻辑层:墙上时钟模型(历法转换)。
//
// 设计约束(见 AGENTS.md):可测的状态机与计算必须独立于 ESP-IDF/LVGL,
// 便于宿主测试。本模块只依赖标准 C,不包含任何 FreeRTOS/LVGL 头文件。
//
// 时间来源契约(全自动,无人工设置):
//   1. SNTP 网络校时:Wi-Fi 可用时每 60 分钟校准一次(校准入口
//      card_time_sync_epoch,由 card_net 的 SNTP 回调驱动);
//   2. 小程序(BluFi)连接时若已有网络,立即触发一次校准(同样入口);
//   3. NVS 快照:校准成功及运行期间定期写入"最后已知时刻",重启后以
//      当前单调读数重新锚定,时钟从快照起步继续前进,等待下一次网络
//      校准。设备离线期间时间按本地时钟推进,断电期间的流逝无法补偿,
//      以最近一次快照/网络校准为准。
//
// 时钟模型:当前时刻 = 基准 epoch + (当前单调读数 - 基准单调读数)。
// 重启后单调读数小于基准,模型退回基准快照本身。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// ---------------------------------------------------------------------------
// 墙上时钟模型
// ---------------------------------------------------------------------------

// 早于 2025-01-01 的 epoch 视为"未校准/无效"(快照缺失或垃圾值),UI 显示
// 占位、快照侧拒绝保存。应用与联网模块统一使用此阈值。
#define CARD_TIME_MIN_VALID_EPOCH 1735689600LL // 2025-01-01 00:00:00 UTC

typedef struct {
    int64_t base_mono_us; // 基准时刻的单调时钟读数(微秒)
    int64_t base_epoch_s; // 基准时刻的 Unix 时间(秒,UTC)
} card_clock_t;

// 由基准快照与当前单调读数推算当前 Unix 时间(秒)。
// 单调读数早于基准(重启/归零)时,退回基准快照(防御性回退:正常情况下
// 恢复侧 card_net_load_clock_snapshot 已用当前单调读数重新锚定基准,
// 重启后时钟从快照时刻继续前进,不会冻结)。
void card_clock_now(int64_t mono_us, int64_t *out_epoch);

// 更新时钟基准(网络校时入口)。并发说明:模块内是单实例全局基准,
// 约定单写者(校时回调)单读者(UI 周期刷新);极小概率的 64 位撕裂读
// 最坏导致一次错误显示,下一次刷新(1 秒)自动恢复。
void card_clock_set(int64_t epoch_s, int64_t mono_us);

// 读取当前基准快照。
card_clock_t card_clock_get(void);

// ---------------------------------------------------------------------------
// 历法换算(UTC;本地时区由校时侧按需换算,设备按北京时间 +8 处理)
// ---------------------------------------------------------------------------

typedef struct {
    int32_t year;    // 例如 2027
    int32_t month;   // 1..12
    int32_t day;     // 1..31
    int32_t hour;    // 0..23
    int32_t minute;  // 0..59
    int32_t second;  // 0..59
    int32_t weekday; // 0=周日..6=周六
} card_date_t;

// Unix 秒 -> 年月日时分秒 + 星期(Hinnant civil_from_days 算法)。
void card_date_from_epoch(int64_t epoch_s, card_date_t *out);

// 星期中文全名"星期日".."星期六";非法输入返回 "?"。
const char *card_weekday_full_cn(int32_t weekday);

// 格式化日期:"2027年01月01日(星期五)"(buf 至少 40 字节)。
void card_date_format(const card_date_t *date, char *buf, size_t size);

// 格式化时间:"07:05"(buf 至少 6 字节)。
void card_time_format(const card_date_t *date, char *buf, size_t size);
