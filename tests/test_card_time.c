// tests/test_card_time.c —— card_time 纯逻辑宿主测试。
// 覆盖:epoch 历法换算(含闰年/负值)、星期推算、中文格式化、时钟推进/重启退回快照。
#include "card_time.h"

#include <stdio.h>
#include <string.h>

static int g_failures;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            g_failures++;                                                  \
        }                                                                  \
    } while (0)

static void test_epoch_zero(void) {
    card_date_t d;
    card_date_from_epoch(0, &d); // 1970-01-01 00:00:00 星期四
    CHECK(d.year == 1970 && d.month == 1 && d.day == 1);
    CHECK(d.hour == 0 && d.minute == 0 && d.second == 0);
    CHECK(d.weekday == 4); // 星期四
}

static void test_known_date_2027(void) {
    // 2027-01-01 00:00:00 UTC = 1798761600(用户示例:星期五)
    card_date_t d;
    card_date_from_epoch(1798761600, &d);
    CHECK(d.year == 2027 && d.month == 1 && d.day == 1);
    CHECK(d.weekday == 5);
    char buf[40];
    card_date_format(&d, buf, sizeof(buf));
    CHECK(strcmp(buf, "2027年01月01日(星期五)") == 0);
    card_time_format(&d, buf, sizeof(buf));
    CHECK(strcmp(buf, "00:00") == 0);
}

static void test_leap_year_and_month_rollover(void) {
    // 2024-02-29 12:34:56 UTC:2024 是闰年
    // 2024-01-01 00:00:00 UTC = 1704067200;+59 天 +45296 秒
    card_date_t d;
    card_date_from_epoch(1704067200LL + 59 * 86400 + 12 * 3600 + 34 * 60 + 56, &d);
    CHECK(d.year == 2024 && d.month == 2 && d.day == 29);
    CHECK(d.hour == 12 && d.minute == 34 && d.second == 56);
    // 2024-03-01(29 日后一天)
    card_date_from_epoch(1704067200LL + 60 * 86400, &d);
    CHECK(d.year == 2024 && d.month == 3 && d.day == 1);
}

static void test_negative_epoch_and_weekday_wrap(void) {
    // 1969-12-31 23:59:59 UTC = -1,星期三
    card_date_t d;
    card_date_from_epoch(-1, &d);
    CHECK(d.year == 1969 && d.month == 12 && d.day == 31);
    CHECK(d.hour == 23 && d.minute == 59 && d.second == 59);
    CHECK(d.weekday == 3);
}

static void test_weekday_full_names(void) {
    CHECK(strcmp(card_weekday_full_cn(0), "星期日") == 0);
    CHECK(strcmp(card_weekday_full_cn(1), "星期一") == 0);
    CHECK(strcmp(card_weekday_full_cn(5), "星期五") == 0);
    CHECK(strcmp(card_weekday_full_cn(6), "星期六") == 0);
    CHECK(strcmp(card_weekday_full_cn(-1), "?") == 0);
    CHECK(strcmp(card_weekday_full_cn(7), "?") == 0);
}

static void test_clock_advances_and_reboot_fallback(void) {
    // 基准:epoch=1798761600(2027-01-01) 在 mono=1000us
    card_clock_set(1798761600, 1000);
    int64_t epoch = -1;
    card_clock_now(1000 + 90LL * 60 * 1000 * 1000, &epoch); // 推进 90 分钟
    CHECK(epoch == 1798761600 + 90 * 60);
    // 重启后单调归零:读数远小于基准,退回快照
    card_clock_now(42, &epoch);
    CHECK(epoch == 1798761600);
    card_date_t d;
    card_date_from_epoch(epoch, &d);
    CHECK(d.year == 2027 && d.weekday == 5);
}

int main(void) {
    test_epoch_zero();
    test_known_date_2027();
    test_leap_year_and_month_rollover();
    test_negative_epoch_and_weekday_wrap();
    test_weekday_full_names();
    test_clock_advances_and_reboot_fallback();

    if (g_failures > 0) {
        printf("test_card_time: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_card_time: PASS\n");
    return 0;
}
