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
