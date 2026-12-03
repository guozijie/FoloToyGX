// main/card_form.h —— 表单编码解析(纯 C,可宿主测试)。
#pragma once

#include <stdbool.h>
#include <stddef.h>

// URL 解码:'%XX' 十六进制转义与 '+'(空格)原地还原。
void card_form_url_decode(char *s);

// 从 "k1=v1&k2=v2" 中取出 key 对应的解码值(非破坏性,body 不被修改)。
// 返回是否找到。out 至少 out_size 字节,值超长时截断。
bool card_form_field(const char *body, const char *key, char *out,
                     int out_size);
