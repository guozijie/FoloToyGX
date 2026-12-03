// tests/test_card_form.c —— card_form 纯逻辑宿主测试。
// 覆盖:多字段解析、字段顺序无关、URL 解码、空密码、截断、缺 key、
// 破坏性回归(连续解析第二个字段仍可用——旧实现的 bug 场景)。
#include "card_form.h"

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

static void test_basic_two_fields(void) {
    char ssid[33] = { 0 }, pwd[65] = { 0 };
    const char *body = "ssid=ZLAP_Guest&pwd=Zlongame1234";
    CHECK(card_form_field(body, "ssid", ssid, sizeof(ssid)));
    CHECK(strcmp(ssid, "ZLAP_Guest") == 0);
    // 回归用例:旧实现解析 ssid 时毁掉 '&',此调用会失败
    CHECK(card_form_field(body, "pwd", pwd, sizeof(pwd)));
    CHECK(strcmp(pwd, "Zlongame1234") == 0);
}

static void test_field_order_independent(void) {
    char v[65] = { 0 };
    const char *body = "pwd=first&ssid=second";
    CHECK(card_form_field(body, "pwd", v, sizeof(v)));
    CHECK(strcmp(v, "first") == 0);
    CHECK(card_form_field(body, "ssid", v, sizeof(v)));
    CHECK(strcmp(v, "second") == 0);
}

static void test_url_decode(void) {
    char v[65] = { 0 };
    CHECK(card_form_field("ssid=My%20Wi%2BFi&pwd=ab%23cd",
                          "ssid", v, sizeof(v)));
    CHECK(strcmp(v, "My Wi+Fi") == 0); // %20 还原空格,+ 保留在 % 转义外
    CHECK(card_form_field("ssid=My%20Wi%2BFi&pwd=ab%23cd",
                          "pwd", v, sizeof(v)));
    CHECK(strcmp(v, "ab#cd") == 0);
    CHECK(card_form_field("pwd=a+b", "pwd", v, sizeof(v)));
    CHECK(strcmp(v, "a b") == 0); // '+' 解码为空格
}

static void test_empty_value(void) {
    char v[65] = { 0 };
    CHECK(card_form_field("ssid=ZLAP&pwd=", "pwd", v, sizeof(v)));
    CHECK(v[0] == '\0');
}

static void test_missing_key_and_truncation(void) {
    char v[65] = { 0 };
    CHECK(!card_form_field("ssid=ZLAP", "pwd", v, sizeof(v)));
    // 值超长截断到缓冲区大小
    CHECK(card_form_field("pwd=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                          "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                          "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
                          "pwd", v, sizeof(v)));
    CHECK(strlen(v) == 64);
}

static void test_body_not_mutated(void) {
    char body[] = "ssid=ZLAP_Guest&pwd=Zlongame1234";
    char v[65] = { 0 };
    CHECK(card_form_field(body, "ssid", v, sizeof(v)));
    CHECK(card_form_field(body, "pwd", v, sizeof(v)));
    // body 未被破坏(旧实现会把 '&' 改成 '\0')
    CHECK(strstr(body, "&") == body + 15);
}

int main(void) {
    test_basic_two_fields();
    test_field_order_independent();
    test_url_decode();
    test_empty_value();
    test_missing_key_and_truncation();
    test_body_not_mutated();

    if (g_failures > 0) {
        printf("test_card_form: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_card_form: PASS\n");
    return 0;
}
