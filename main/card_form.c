// main/card_form.c —— 表单编码解析(纯 C,独立于 ESP-IDF/LVGL,可宿主测试)。
// 配网页 POST 体为 "k1=v1&k2=v2" URL 编码格式。
//
// 历史教训:旧实现用破坏性分词(把 '&' 覆写为 '\0'),解析首个字段后
// 毁掉后续分隔符,导致 pwd 永远解析为空、页面保存的密码从未生效
// (真机日志实锤:body 含 pwd=12 位,解析后 0 位)。本实现严格非破坏性。
#include "card_form.h"

#include <string.h>

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

void card_form_url_decode(char *s) {
    char *out = s;
    while (*s) {
        if (*s == '%' && hex_val(s[1]) >= 0 && hex_val(s[2]) >= 0) {
            *out++ = (char)(hex_val(s[1]) * 16 + hex_val(s[2]));
            s += 3;
        } else if (*s == '+') {
            *out++ = ' ';
            s++;
        } else {
            *out++ = *s++;
        }
    }
    *out = '\0';
}

bool card_form_field(const char *body, const char *key, char *out,
                     int out_size) {
    if (body == NULL || key == NULL || out == NULL || out_size <= 0) {
        return false;
    }
    size_t klen = strlen(key);
    const char *p = body;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t tok_len = amp ? (size_t)(amp - p) : strlen(p);
        if (tok_len > klen && p[klen] == '=' &&
            strncmp(p, key, klen) == 0) {
            size_t vlen = tok_len - klen - 1;
            if (vlen >= (size_t)out_size) vlen = out_size - 1;
            memcpy(out, p + klen + 1, vlen);
            out[vlen] = '\0';
            card_form_url_decode(out);
            return true;
        }
        if (!amp) break;
        p = amp + 1;
    }
    return false;
}
