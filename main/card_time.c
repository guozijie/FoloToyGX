// main/card_time.c —— 证件卡纯逻辑实现,见 card_time.h 的模型与时间来源契约。
#include "card_time.h"

#include <stdio.h>
#include <string.h>

// 全局时钟基准(应用内共享;64 位读写在 ESP32 上非原子,校时侧用临界区)。
// 纯逻辑模块保留静态实例,便于 card_app / card_net / 测试共同使用。
static card_clock_t s_clock = { 0, 0 };

#define CARD_SECONDS_PER_DAY 86400

// days 自 1970-01-01 的天数 -> 年/月/日(Howard Hinnant civil_from_days)。
static void civil_from_days(int64_t days, int32_t *year, int32_t *month,
                            int32_t *day) {
    days += 719468; // 移到公元纪元
    int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    int64_t doe = days - era * 146097;                       // [0, 146096]
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365; // [0, 399]
    int64_t y = yoe + era * 400;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);   // [0, 365]
    int64_t mp = (5 * doy + 2) / 153;                        // [0, 11]
    int64_t d = doy - (153 * mp + 2) / 5 + 1;                // [1, 31]
    int64_t m = mp < 10 ? mp + 3 : mp - 9;                   // [1, 12]
    *year = (int32_t)(y + (m <= 2 ? 1 : 0));
    *month = (int32_t)m;
    *day = (int32_t)d;
}

void card_clock_now(int64_t mono_us, int64_t *out_epoch) {
    if (out_epoch == NULL) return;
    int64_t delta_us = mono_us - s_clock.base_mono_us;
    // 单调读数早于基准 => 重启/归零,退回基准快照。
    if (delta_us <= 0) {
        *out_epoch = s_clock.base_epoch_s;
        return;
    }
    *out_epoch = s_clock.base_epoch_s + delta_us / 1000000;
}

void card_clock_set(int64_t epoch_s, int64_t mono_us) {
    s_clock.base_epoch_s = epoch_s;
    s_clock.base_mono_us = mono_us;
}

card_clock_t card_clock_get(void) { return s_clock; }

void card_date_from_epoch(int64_t epoch_s, card_date_t *out) {
    if (out == NULL) return;
    // 地板除:C 的 / 对负数向零截断,需修正到向下取整。
    int64_t days = epoch_s / CARD_SECONDS_PER_DAY;
    int64_t secs = epoch_s % CARD_SECONDS_PER_DAY;
    if (secs < 0) {
        secs += CARD_SECONDS_PER_DAY;
        days -= 1;
    }
    int32_t year = 0, month = 0, day = 0;
    civil_from_days(days, &year, &month, &day);

    // 1970-01-01 是星期四;0=周日约定下 (days + 4) % 7。
    int32_t weekday = (int32_t)((days + 4) % 7);
    if (weekday < 0) weekday += 7;

    out->year = year;
    out->month = month;
    out->day = day;
    out->hour = (int32_t)(secs / 3600);
    out->minute = (int32_t)((secs % 3600) / 60);
    out->second = (int32_t)(secs % 60);
    out->weekday = weekday;
}

const char *card_weekday_full_cn(int32_t weekday) {
    static const char *const names[] = {
        "星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六",
    };
    if (weekday < 0 || weekday > 6) return "?";
    return names[weekday];
}

void card_date_format(const card_date_t *date, char *buf, size_t size) {
    if (buf == NULL || size == 0 || date == NULL) return;
    snprintf(buf, size, "%04d年%02d月%02d日(%s)",
             (int)date->year, (int)date->month, (int)date->day,
             card_weekday_full_cn(date->weekday));
}

void card_time_format(const card_date_t *date, char *buf, size_t size) {
    if (buf == NULL || size == 0 || date == NULL) return;
    snprintf(buf, size, "%02d:%02d", (int)date->hour, (int)date->minute);
}
