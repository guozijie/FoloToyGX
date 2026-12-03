// main/card_app.h —— 证件卡应用入口:页面、按键与生命周期。
// 由 main.c 在启动时载入;维护菜单入口由 main.c 注册。
#pragma once

#include "bsp_button.h"
#include <stdbool.h>

// 创建并载入主页(持 LVGL 锁调用;内部也自行加锁,幂等)。
void card_app_enter(void);

// 删除当前页面与定时器(持 LVGL 锁调用)。
void card_app_exit(void);

// 按键分发(input task 上下文调用;内部自行短暂持锁)。
void card_app_key(bsp_btn_t btn, bsp_btn_ev_t ev);

// 注册"进入硬件维护菜单"的回调(main.c 提供)。主页 OK 长按时请求。
void card_app_set_menu_launcher(void (*launcher)(void));

// 取走并清除"请求进入维护菜单"标志。返回 true 表示 main.c 应切换到菜单。
bool card_app_take_menu_request(void);

// 头像预设数量(card_prov 的网页下拉与设备端共用;序号存 NVS "avatar")。
#define CARD_AVATAR_COUNT 6

// 配网网页已保存个人信息(httpd 线程调用,仅置脏标记,无锁需求)。
// 界面在 1s tick 内重新加载 NVS 文案并刷新对应页面。
void card_app_mark_profile_dirty(void);
