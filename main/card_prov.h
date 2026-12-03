// main/card_prov.h —— SoftAP 网页配网(连接 Wi-Fi / 上传收款码)。
//
// 流程(与产品说明一致):
//   1. 进入配网模式:设备发出热点 FoloToy-xxxx(手机仅支持 2.4G 自动匹配);
//   2. 手机连接热点后访问 http://192.168.4.1;
//   3. 网页填写家内 Wi-Fi 名称与密码保存,设备自动连接并校时;
//   4. 网页可上传微信收款码图片(浏览器端居中裁剪+缩放压缩成 120x120
//      RGB565,上传约 28.8KB,设备端存入 NVS)。
#pragma once

#include <stdbool.h>

// 初始化配网 worker 任务(在 app_main 中调用一次;幂等)。
// 配网生命周期(热点/HTTP/BluFi 初始化)调用链深、耗时长,统一在
// 10KB 栈的 worker 任务里执行;按键回调只投递异步请求,不阻塞。
void card_prov_init(void);

// 异步进入配网模式(任意任务可调用;结果经日志与页面刷新体现)。
void card_prov_request_start(void);

// 异步退出配网并恢复 STA 联网(任意任务可调用)。
void card_prov_request_stop_resume(void);

// 进入配网模式(暂停 STA,启动 SoftAP 与 HTTP 服务;幂等)。
// 返回 false 表示启动失败(状态查询 card_prov_state)。
// 供 worker 任务调用;按键回调请使用 card_prov_request_start。
bool card_prov_start(void);

// 退出配网模式:停止 HTTP 与 SoftAP,恢复 STA 联网。
void card_prov_stop(void);

// 当前是否处于配网模式。
bool card_prov_active(void);

// 热点是否已开启。
bool card_prov_ap_running(void);

// 当前连接到热点的设备(Station)数量;热点未开启返回 -1。
int card_prov_sta_count(void);

// 热点名(FoloToy-xxxx,缓冲区至少 20 字节)。
void card_prov_ap_ssid(char *buf, int size);

// 配网状态:0=运行中等待手机 1=已收到 Wi-Fi 配置 2=已收到收款码 3=错误。
int card_prov_state(void);
